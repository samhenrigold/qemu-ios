/*
 * it_install STREAM BUNDLE: gives an installed app its own files back, Documents and Library/Preferences, as the stream's
 * NAME.app. They take the place of those it has once all of them are there. An app of the
 * system gets what it keeps of the user's, and only where there is none.
 * it_install STREAM: installs an app the host sends, while the device runs. The agent (../it-agent) spawns it as root; it goes
 * on by itself, so the agent stays free and its 60 s limit does not count, and reads the app's files from the host's
 * stream (QC_AG_STREAM_READ) straight into a directory of its own: nothing is unpacked or stored twice in the guest.
 * Then installd registers that directory, as it does a .ipa. The outcome is the agent-result "stream STATUS".
 *
 * The stream, whose content is untrusted and is checked here before anything is written:
 *   % PART\n                               any number of times: how much of the app the host has, 0 to 100
 *   TOTAL NAME.app\n                       TOTAL: the sum of the files' sizes
 *   SIZE x|- NAME.app/PATH\n<SIZE bytes>    for each file; x: executable
 *   .\n
 */
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../armv6-toolchain/qemu-call.h"

extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
#include "install-progress.h"
#include "install-stream.h"

static unsigned long long token;

static long long qc(unsigned call, void *buffer, unsigned offset, unsigned length)
{
    qemu_call_t q;
    memset(&q, 0, sizeof(q));
    q.call_number = call;
    q.ag.token = token;
    q.ag.buffer = (unsigned)buffer;
    q.ag.offset = offset;
    q.ag.length = length;
    qemu_call_trap(&q);
    return q.retval;
}

/* The agent's session (../it-agent/README.md, "Who may call"): root's file. */
static int read_token(void)
{
    struct stat st;
    int fd = open("/var/run/com.qemu.it-agent.token", O_RDONLY | O_NOFOLLOW);
    int ok = fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid && !(st.st_mode & 077) &&
             read(fd, &token, sizeof(token)) == sizeof(token);
    if (fd >= 0) close(fd);
    return ok;
}

static void *(*dict_get)(void *, void *), *error_key;
static unsigned char (*string_get)(void *, char *, long, unsigned);
static char error_text[128];

static void installd_said(void *facts, void *unused)
{
    void *error = facts ? dict_get(facts, error_key) : 0;
    if (error) string_get(error, error_text, sizeof(error_text), UTF8);
}

static int register_app(const char *path)
{
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
    void *mi = dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", 2);
    void *(*string)(void *, const char *, unsigned) = cf ? dlsym(cf, "CFStringCreateWithCString") : 0;
    void *(*dictionary)(void *, void **, void **, long, void *, void *) = cf ? dlsym(cf, "CFDictionaryCreate") : 0;
    int (*install)(void *, void *, void *, void *) = mi ? dlsym(mi, "MobileInstallationInstall") : 0;
    dict_get = cf ? dlsym(cf, "CFDictionaryGetValue") : 0;
    string_get = cf ? dlsym(cf, "CFStringGetCString") : 0;
    if (!string || !dictionary || !install || !dict_get || !string_get) return -ENOSYS;
    error_key = string(0, "Error", UTF8);
    void *key = string(0, "PackageType", UTF8), *value = string(0, "Developer", UTF8);
    void *options = dictionary(0, &key, &value, 1, dlsym(cf, "kCFTypeDictionaryKeyCallBacks"),
                               dlsym(cf, "kCFTypeDictionaryValueCallBacks"));
    return install(string(0, path, UTF8), options, installd_said, 0);
}

/* SpringBoard has the alarms and read its settings long ago: the ones in the old settings at FROM are added as Clock does it
 * (MobileTimer 3.1.3, -[AlarmView updateAlarm]), where there are none yet. */
static int give_alarms(const char *from)
{
    enum { MOST = 100, SINT32 = 3 };
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
    void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", 2);
    void *(*string)(void *, const char *, unsigned) = cf ? dlsym(cf, "CFStringCreateWithCString") : 0;
    void *(*data)(void *, const void *, long) = cf ? dlsym(cf, "CFDataCreate") : 0;
    void *(*parse)(void *, void *, unsigned long, void **) = cf ? dlsym(cf, "CFPropertyListCreateFromXMLData") : 0;
    unsigned long (*type)(void *) = cf ? dlsym(cf, "CFGetTypeID") : 0;
    unsigned long (*dictionary)(void) = cf ? dlsym(cf, "CFDictionaryGetTypeID") : 0, (*array)(void) = cf ? dlsym(cf, "CFArrayGetTypeID") : 0;
    unsigned long (*number)(void) = cf ? dlsym(cf, "CFNumberGetTypeID") : 0, (*boolean)(void) = cf ? dlsym(cf, "CFBooleanGetTypeID") : 0;
    unsigned long (*text)(void) = cf ? dlsym(cf, "CFStringGetTypeID") : 0;
    long (*count)(void *) = cf ? dlsym(cf, "CFArrayGetCount") : 0;
    void *(*item)(void *, long) = cf ? dlsym(cf, "CFArrayGetValueAtIndex") : 0;
    unsigned char (*number_get)(void *, long, void *) = cf ? dlsym(cf, "CFNumberGetValue") : 0, (*boolean_get)(void *) = cf ? dlsym(cf, "CFBooleanGetValue") : 0;
    unsigned (*port)(void) = sbs ? dlsym(sbs, "SBSSpringBoardServerPort") : 0;
    int (*alarms)(unsigned, unsigned *) = sbs ? dlsym(sbs, "SBGetAlarmCount") : 0;
    int (*add)(unsigned, unsigned, unsigned, int, int, unsigned, int, const char *, const char *, unsigned *) = sbs ? dlsym(sbs, "SBAddAlarm") : 0;
    static const char *const keys[] = { "hour", "minute", "active", "setting", "allows snooze" };
    static unsigned char file[1 << 20];
    char path[PATH_MAX];
    unsigned there = 0, index;
    dict_get = cf ? dlsym(cf, "CFDictionaryGetValue") : 0;
    string_get = cf ? dlsym(cf, "CFStringGetCString") : 0;
    if (!string || !data || !parse || !type || !dictionary || !array || !number || !boolean || !text || !count || !item || !number_get || !boolean_get ||
        !dict_get || !string_get) return -ENOSYS;
    snprintf(path, sizeof(path), "%s/com.apple.springboard.plist", from);
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    ssize_t size = fd < 0 ? -1 : read(fd, file, sizeof(file));
    if (size < 0) return -errno;
    void *settings = parse(0, data(0, file, size), 0, 0);
    void *list = settings && type(settings) == dictionary() ? dict_get(settings, string(0, "AlarmList", UTF8)) : 0;
    long n = list && type(list) == array() ? count(list) : 0;
    if (!n) return 0;
    if (!port || !alarms || !add) return -ENOSYS;   /* 4.x: Clock has them itself */
    if (n > MOST) return -E2BIG;
    int status = alarms(port(), &there);
    if (status) return -EIO;
    if (there) return -EEXIST;
    for (long i = 0; i < n; i++) {
        void *alarm = item(list, i);
        int value[sizeof(keys) / sizeof(*keys)] = { 0 };
        char sound[1024] = "", title[1024] = "";
        if (type(alarm) != dictionary()) return -EINVAL;
        for (unsigned k = 0; k < sizeof(keys) / sizeof(*keys); k++) {
            void *v = dict_get(alarm, string(0, keys[k], UTF8));
            if (v && type(v) == number()) number_get(v, SINT32, &value[k]);
            else if (v && type(v) == boolean()) value[k] = boolean_get(v);
        }
        void *s = dict_get(alarm, string(0, "sound path", UTF8)), *t = dict_get(alarm, string(0, "title", UTF8));
        if (s && type(s) == text()) string_get(s, sound, sizeof(sound), UTF8);
        if (t && type(t) == text()) string_get(t, title, sizeof(title), UTF8);
        if (value[0] < 0 || value[0] > 23 || value[1] < 0 || value[1] > 59) return -EINVAL;
        if (add(port(), value[0], value[1], !!value[2], !!value[3], value[3], !!value[4], sound, title, &index)) return -EIO;
    }
    return 0;
}

static int give_back(const char *from, const char *bundle)
{
    if (!strcmp(bundle, "com.apple.springboard")) return give_alarms(from);
    static const char *const own[][3] = {
        { "com.apple.mobilenotes", "Notes", "." },
        { "com.apple.mobilesafari", "com.apple.mobilesafari.plist", "Preferences" },  /* which of its own bookmarks were deleted */
        { "com.apple.mobilesafari", "Bookmarks.plist", "Safari" },
        { "com.apple.mobiletimer", "com.apple.mobiletimer.plist", "Preferences" },
        { "com.apple.weather", "com.apple.weather.plist", "Preferences" },
    };
    int known = 0;
    for (unsigned i = 0; i < sizeof(own) / sizeof(*own); i++) {
        if (strcmp(bundle, own[i][0])) continue;
        int status = give_new(from, own[i][1], "/private/var/mobile/Library", own[i][2]);
        if (status && status != -ENOENT) return status;
        known = 1;
    }
    if (known) return 0;
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
    void *mi = dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", 2);
    void *(*string)(void *, const char *, unsigned) = cf ? dlsym(cf, "CFStringCreateWithCString") : 0;
    void *(*lookup)(void *) = mi ? dlsym(mi, "MobileInstallationLookup") : 0;
    char container[PATH_MAX];
    dict_get = cf ? dlsym(cf, "CFDictionaryGetValue") : 0;
    string_get = cf ? dlsym(cf, "CFStringGetCString") : 0;
    if (!string || !lookup || !dict_get || !string_get) return -ENOSYS;
    void *apps = lookup(0), *app = apps ? dict_get(apps, string(0, bundle, UTF8)) : 0;
    void *path = app ? dict_get(app, string(0, "Container", UTF8)) : 0;
    if (!path || !string_get(path, container, sizeof(container), UTF8) || container[0] != '/') return -ENOENT;
    return give_files(from, container);
}

static unsigned now_ms(void)
{
    struct timeval t;
    gettimeofday(&t, 0);
    return t.tv_sec * 1000u + t.tv_usec / 1000;
}

int main(int argc, char **argv)
{
    static char stage[] = "/private/var/tmp/it-install.XXXXXX";
    char app[NAME_MAX + 1], path[PATH_MAX], said[256];
    int status;

    if (argc < 4) {     /* once more, out of the agent's process group and pipe; not a fork, for CoreFoundation */
        if (argc < 2) _exit(1);
        char *again[] = { argv[0], argv[1], argc > 2 ? argv[2] : "", "", 0 }, *environment[] = { 0 };
        posix_spawnattr_t apart;
        posix_spawn_file_actions_t closed;
        posix_spawnattr_init(&apart);
        posix_spawnattr_setflags(&apart, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&apart, 0);
        posix_spawn_file_actions_init(&closed);
        for (int fd = 0; fd < 3; fd++) posix_spawn_file_actions_addopen(&closed, fd, "/dev/null", O_RDWR, 0);
        _exit(posix_spawn(0, argv[0], &closed, &apart, again, environment));
    }
    if (!read_token()) _exit(1);
    setpriority(PRIO_PROCESS, 0, PRIO_MAX);   /* whoever plays meanwhile goes first */
    st_id = strtoul(argv[1], 0, 10);
    unsigned start = now_ms(), received = start;
    progress_begin(st_id);
    if (!mkdtemp(stage) || chdir(stage)) {
        status = -errno;
    } else {
        /* installd, which runs as mobile, moves the app away: the files are mobile's, and written with no more rights */
        chown(stage, 501, 501);
        setegid(501);
        seteuid(501);
        status = receive_app(app, sizeof(app));
        seteuid(0);
        setegid(0);
        received = now_ms();
        if (!status) {
            snprintf(path, sizeof(path), "%s/%s", stage, app);
            status = argv[2][0] ? give_back(path, argv[2]) : register_app(path);
        }
        chdir("/");
        remove_tree(stage);
    }
    progress_end();
    int n = snprintf(said, sizeof(said), "receive_ms=%u register_ms=%u %s", received - start, now_ms() - received, error_text);
    if (status != -ECONNRESET) qc(QC_AG_STREAM_DONE, said, status, n);   /* else the host may be on its next app */
    _exit(0);
}

__attribute__((naked, used)) void _start(void)
{
    __asm__ volatile("ldr r0, [sp]\n\t"
                     "add r1, sp, #4\n\t"
                     "bic sp, sp, #7\n\t"
                     "bl _main");
}
