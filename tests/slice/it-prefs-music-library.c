/* it_prefs asks itdbprepserver for the music library only where Music would quit over making it: 3.1 to 3.1.3 on
 * the iPod touch 2G, with no library yet. Else Music's first launch exits by itself (LightTouchMac issue 141).
 *
 * SLICE contrib/it-prefs/it_prefs.c define ITSYNC|MUSIC_LIBRARY
 * SLICE contrib/it-prefs/it_prefs.c fn music_library
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
static int has_library, has_itsync, has_run, asked, waited, closed, pooled;
static const char *build_;
static int fake_open(const char *path, int flags, ...)
{
    assert(!strcmp(path, "/var/mobile/Media/iTunes_Control/iTunes/iTunes Library.itlp/Library.itdb") && !flags);
    return has_library ? 7 : -1;
}
static int fake_close(int fd) { closed++; return assert(fd == 7), 0; }
static int fake_sysctl(const char *name, void *out, unsigned long *n, void *new, unsigned long len)
{
    assert(!strcmp(name, "kern.osversion") && *n > strlen(build_));
    strcpy(out, build_);
    return 0;
}
static int run(const void *info, int wait) { asked++; waited = wait; assert(!info && pooled); return 1; }
static void *cls(const char *name) { return (void *)name; }
static void *msg(void *c, void *s, ...) { pooled = !strcmp(c, "NSAutoreleasePool") && !strcmp(s, "new"); return c; }
static void *fake_dlopen(const char *path, int mode)
{
    return strstr(path, "/ITSync.framework/") && !has_itsync ? NULL : (void *)path;
}
static void *fake_dlsym(void *image, const char *name)
{
    if (!strcmp(name, "ITDBPrepServerPostProcessRun")) return has_run ? (void *)run : NULL;
    return !strcmp(name, "objc_msgSend") ? (void *)msg : (void *)cls;
}
static void say(const char *a, const char *b, const char *c) { printf("%s%s%s\n", a, b, c); }
#define open fake_open
#define close fake_close
#define sysctlbyname fake_sysctl
#define dlopen fake_dlopen
#define dlsym fake_dlsym
#include "slice.h"

static int asks(const char *build, int library, int itsync, int function)
{
    build_ = build, has_library = library, has_itsync = itsync, has_run = function;
    asked = waited = closed = pooled = 0;
    music_library();
    assert(waited == asked && closed == library);
    return asked;
}

int main(void)
{
    assert(asks("7E18", 0, 1, 1) == 1);    /* 3.1.3, never synced */
    assert(asks("7C97d", 0, 1, 1) == 1);   /* 3.1's first beta */
    assert(asks("7E18", 1, 1, 1) == 0);    /* its next boots, or music imported */
    assert(asks("7E18", 0, 0, 0) == 0);
    assert(asks("7E18", 0, 1, 0) == 0);
    assert(asks("7A341", 0, 1, 1) == 0);   /* 3.0 and 4.2.1: Music stays open */
    assert(asks("8C148", 0, 1, 1) == 0);
    assert(asks("5H11a", 0, 1, 1) == 0);   /* 2.2.1 */
    puts("PASS: the music library is asked for on 3.1 to 3.1.3 alone, once");
}
