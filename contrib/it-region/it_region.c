/*
 * it_region ZONE OFFSET LOCALE 24H: the time zone, region formats and clock format of a host with no USB to the guest,
 * through the guest's own lockdownd, which applies them live as it does for iTunes. The Mac app's twin over USB is
 * LightTouchServices' lockdown-tz. The language stays: SpringBoard reads it only when it starts.
 *
 * OFFSET is the host's from UTC now, in seconds. Where the firmware lacks ZONE, or its rules for it are out of date, the
 * guest gets the Etc/GMT zone of that offset. Prints the zone; exits 0 only with the guest on OFFSET.
 * shortcut: no zone for an offset that is not whole hours, write a zoneinfo file if a visitor there reports it
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef const void *Ref;
#define UTF8 0x08000100
#define ZONES "/usr/share/zoneinfo/"

static Ref (*string)(Ref, const char *, unsigned);
static unsigned char (*equal)(Ref, Ref);
static Ref (*copy_value)(Ref, Ref, Ref);
static int (*set_value)(Ref, Ref, Ref, Ref);
static Ref lockdown;

/* Nothing for main to return to. */
__attribute__((naked)) void _start(void)
{
    __asm__ volatile("ldr r0, [sp]\n\tadd r1, sp, #4\n\tb _main");
}

static int set(const char *domain, const char *key, Ref value)
{
    Ref d = domain ? string(0, domain, UTF8) : 0, k = string(0, key, UTF8), held = copy_value(lockdown, d, k);
    if (!held || equal(held, value)) return 0;
    set_value(lockdown, d, k, value);
    return 1;
}

static long offset_in(const char *zone)
{
    time_t now = time(0);
    setenv("TZ", zone, 1);
    tzset();
    return localtime(&now)->tm_gmtoff;
}

static int zone_in_effect(const char *zone)
{
    char target[512];
    long n = readlink("/var/db/timezone/localtime", target, sizeof(target) - 1);
    if (n < 0) return 0;
    target[n] = 0;
    long tail = n - (long)strlen(zone);
    return tail > 0 && target[tail - 1] == '/' && !strcmp(target + tail, zone);
}

int main(int argc, char **argv)
{
    if (argc != 5) _exit(2);
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW);
    void *ld = dlopen("/usr/lib/liblockdown.dylib", RTLD_NOW);
    if (!cf || !ld) _exit(3);
    Ref (*connect)(void) = dlsym(ld, "lockdown_connect");
    Ref *yes = dlsym(cf, "kCFBooleanTrue"), *no = dlsym(cf, "kCFBooleanFalse");
    string = dlsym(cf, "CFStringCreateWithCString");
    equal = dlsym(cf, "CFEqual");
    copy_value = dlsym(ld, "lockdown_copy_value");
    set_value = dlsym(ld, "lockdown_set_value");
    if (!connect || !yes || !no || !string || !equal || !copy_value || !set_value) _exit(3);
    if (!(lockdown = connect())) _exit(4);

    char zone[128], path[sizeof(ZONES) + sizeof(zone)];
    long offset = atol(argv[2]);
    snprintf(zone, sizeof(zone), "%s", argv[1]);
    snprintf(path, sizeof(path), ZONES "%s", zone);
    if (strstr(zone, "..") || access(path, R_OK) || offset_in(zone) != offset) {
        if (offset % 3600) _exit(5);
        snprintf(zone, sizeof(zone), "Etc/GMT%+ld", -offset / 3600);
    }
    set(0, "TimeZone", string(0, zone, UTF8));
    for (int i = 0; i < 40 && !zone_in_effect(zone); i++) usleep(100000);
    set("com.apple.international", "Locale", string(0, argv[3], UTF8));
    /* Written even when it is the same: SpringBoard redraws the lock screen's clock for it (lockdown-tz.c, refresh_clocks). */
    set_value(lockdown, 0, string(0, "Uses24HourClock", UTF8), atoi(argv[4]) ? *yes : *no);
    printf("%s\n", zone);
    fflush(stdout);
    _exit(!zone_in_effect(zone));
}
