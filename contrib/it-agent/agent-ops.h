/* Included by it_agent.c after the clipboard bridge and cp15 ABI. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/stat.h>


#define AG_REQUEST_MAX (256 * 1024)
#define AG_RESPONSE_MAX (1024 * 1024)
static char ag_request[AG_REQUEST_MAX + 1];
static unsigned char ag_response[AG_RESPONSE_MAX];
static unsigned ag_response_len;
static pid_t ag_child;
static int ag_output = -1;
static unsigned ag_ticks;
static int ag_child_status;
static int ag_reaped;

static void agent_cancel(void)
{
    if (ag_child) {
        kill(-ag_child, SIGKILL);
        if (!ag_reaped) waitpid(ag_child, 0, 0);
    }
    if (ag_output >= 0) close(ag_output);
    ag_child = 0;
    ag_output = -1;
    ag_response_len = 0;
}

static void agent_done(int status)
{
    unsigned off = 0;
    do {
        unsigned n = ag_response_len - off;
        if (n > 1024) n = 1024;
        if (qc(0x163, ag_response + off, off, n) != n) {
            agent_token = 0;
            return;
        }
        off += n;
    } while (off < ag_response_len);
    if (qc(0x164, 0, (uint32_t)status, 0) < 0) agent_token = 0;
    ag_response_len = 0;
}

static int write_all(int fd, const void *bytes, unsigned len)
{
    const char *p = bytes;
    while (len) {
        long n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; len -= n;
    }
    return 0;
}

/* Start argv[0] (an absolute path) with body as stdin. No shell is involved. */
static int agent_start(char *const argv[], const char *body, unsigned len)
{
    char tmp[] = "/tmp/it-agent-stdin.XXXXXX";
    int input = mkstemp(tmp), fds[2], error;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (input < 0) return errno;
    unlink(tmp);
    if (write_all(input, body, len) || lseek(input, 0, SEEK_SET) < 0 || pipe(fds)) {
        error = errno; close(input); return error;
    }
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, input, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 2);
    posix_spawn_file_actions_addclose(&actions, input);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawn_file_actions_addclose(&actions, fds[1]);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    char *environment[] = { "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin",
                            "HOME=/var/root", "LANG=C", "LC_ALL=C", 0 };
    error = posix_spawn(&ag_child, argv[0], &actions, &attr, argv, environment);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(input); close(fds[1]);
    if (error) { close(fds[0]); ag_child = 0; return error; }
    ag_output = fds[0];
    ag_ticks = 0; ag_reaped = 0; ag_child_status = 0;
    return 0;
}

static int agent_exec(char *command, const char *body, unsigned len)
{
    char *argv[] = { "/bin/sh", "-c", command, 0 };
    return agent_start(argv, body, len);
}

/* `spawn`: body is argv as NUL-terminated strings (argv[0] absolute), stdin is
 * /dev/null. Needs no /bin/sh, so it runs on a stock rootfs. */
static int agent_spawn(char *body, unsigned len)
{
    enum { MAXARGS = 64 };
    char *argv[MAXARGS + 1];
    unsigned n = 0, off = 0;
    if (!len || body[len - 1] || body[0] != '/') return EINVAL;
    while (off < len) {
        if (n == MAXARGS) return E2BIG;
        argv[n++] = body + off;
        off += strlen(body + off) + 1;
    }
    argv[n] = 0;
    return agent_start(argv, "", 0);
}

static void agent_child_tick(void)
{
    unsigned char buffer[4096];
    int eof = 0, error = 0;
    /* Bound work per tick so clipboard and the lease keep moving. */
    for (unsigned i = 0; i < 16; i++) {
        long n = read(ag_output, buffer, sizeof(buffer));
        if (!n) { eof = 1; break; }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN) error = errno;
            break;
        }
        if (n > AG_RESPONSE_MAX - ag_response_len) { error = EFBIG; break; }
        memcpy(ag_response + ag_response_len, buffer, n);
        ag_response_len += n;
    }
    if (!ag_reaped) {
        pid_t pid = waitpid(ag_child, &ag_child_status, WNOHANG);
        if (pid == ag_child) ag_reaped = 1;
        else if (pid < 0 && errno != EINTR) error = errno;
    }
    if (++ag_ticks >= 240) error = ETIMEDOUT;
    if (error || (eof && ag_reaped)) {
        int status = error ? -error : WIFEXITED(ag_child_status) ?
            WEXITSTATUS(ag_child_status) : 128 + WTERMSIG(ag_child_status);
        /* Also reap descendants that kept the output pipe open. */
        kill(-ag_child, SIGKILL);
        if (!ag_reaped) waitpid(ag_child, 0, 0);
        close(ag_output); ag_output = -1; ag_child = 0;
        agent_done(status);
    }
}

#include "agent-sbs.h"
#include "agent-report.h"

/* `cadebug MASK VALUE`: Core Animation's debug colors, as Instruments' Core Animation checkboxes set them: the render
 * server's flags become (flags & ~MASK) | (VALUE & MASK) (QuartzCore's CARenderServerSetDebugFlags; port 0 looks up
 * com.apple.CARenderServer, in SpringBoard to 5.x and backboardd from 6.0; no sender check). The bits, the CA_COLOR_*
 * environment variables' on 3.1.3 to 7.1.2: 0x1 flash updated regions, 0x2 copied images, 0x4 blended layers,
 * 0x4000 misaligned images, 0x20000 offscreen-rendered. Replies with the flags now, "0x...". v4 */
static int agent_cadebug(const char *args)
{
    char *end;
    errno = 0;
    unsigned long mask = strtoul(args, &end, 0);
    if (errno || end == args || *end != ' ') return -EINVAL;
    const char *rest = end + 1;
    unsigned long value = strtoul(rest, &end, 0);
    if (errno || end == rest || *end) return -EINVAL;
    static void *qc;
    if (!qc) qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", 2);
    void (*set)(unsigned, unsigned, unsigned) = qc ? dlsym(qc, "CARenderServerSetDebugFlags") : 0;
    unsigned (*get)(unsigned) = qc ? dlsym(qc, "CARenderServerGetDebugFlags") : 0;
    if (!set || !get) return -ENOSYS;
    set(0, (unsigned)mask, (unsigned)value);
    ag_response_len = snprintf((char *)ag_response, 32, "0x%x\n", get(0));
    return 0;
}

/* `statusbar` with the body UIKit's status bar override data, laid out for the running firmware by the host:
 * +[UIStatusBarServer postStatusBarOverrideData:] (4.2 to 7.1.2), what Apple's internal Status Bar Overrides pane did.
 * SpringBoard takes it only from a process entitled com.apple.UIKit.status-bar-override-allow
 * (it_agent-entitlements.xml). A post replaces the whole set; all zeros clears it. v4 */
static int agent_statusbar(const char *body, unsigned len)
{
    static unsigned data[4096 / sizeof(unsigned)];   /* aligned, as UIKit's struct is */
    if (!len || len > sizeof(data)) return -EINVAL;
    void *objc = dlopen("/usr/lib/libobjc.A.dylib", 2);
    dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", 2);
    void *(*cls)(const char *) = objc ? dlsym(objc, "objc_getClass") : 0;
    void *(*sel)(const char *) = objc ? dlsym(objc, "sel_registerName") : 0;
    void *(*msg)(void *, void *, ...) = objc ? dlsym(objc, "objc_msgSend") : 0;
    void *server = cls ? cls("UIStatusBarServer") : 0, *pools = cls ? cls("NSAutoreleasePool") : 0;
    if (!sel || !msg || !server || !pools) return -ENOSYS;
    memset(data, 0, sizeof(data));
    memcpy(data, body, len);
    void *pool = msg(msg(pools, sel("alloc")), sel("init"));
    msg(server, sel("postStatusBarOverrideData:"), data);
    msg(pool, sel("drain"));
    return 0;
}

/* `statusbarget override|data SIZE`: SIZE bytes of what SpringBoard's status bar server holds, asked as the post is
 * (4.2 to 7.1.2): +[UIStatusBarServer getStatusBarOverrideData], the overrides last posted (all zeros once SpringBoard
 * restarts), or getStatusBarData, the data it publishes to the status bars with the overrides merged in. The host
 * knows the firmware's sizes. v5 */
static int agent_statusbarget(const char *args)
{
    const char *which = !strncmp(args, "override ", 9) ? "getStatusBarOverrideData"
                      : !strncmp(args, "data ", 5) ? "getStatusBarData" : 0;
    if (!which) return -EINVAL;
    char *end;
    const char *n = strchr(args, ' ') + 1;
    errno = 0;
    unsigned long size = strtoul(n, &end, 10);
    if (errno || end == n || *end || !size || size > 4096) return -EINVAL;
    void *objc = dlopen("/usr/lib/libobjc.A.dylib", 2);
    dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", 2);
    void *(*cls)(const char *) = objc ? dlsym(objc, "objc_getClass") : 0;
    void *(*sel)(const char *) = objc ? dlsym(objc, "sel_registerName") : 0;
    void *(*msg)(void *, void *, ...) = objc ? dlsym(objc, "objc_msgSend") : 0;
    void *server = cls ? cls("UIStatusBarServer") : 0, *pools = cls ? cls("NSAutoreleasePool") : 0;
    if (!sel || !msg || !server || !pools) return -ENOSYS;
    void *pool = msg(msg(pools, sel("alloc")), sel("init"));
    const void *data = msg(server, sel(which));
    if (data) memcpy(ag_response, data, size);
    msg(pool, sel("drain"));
    if (!data) return -ENODATA;
    ag_response_len = size;
    return 0;
}

/* `preference DOMAIN KEY`, the body a property list: an array holding the key's new value, or an empty one to remove
 * it. Mobile's own domain, through cfprefsd, which from 8.0 holds every domain and writes its file whole, so a change
 * to the file under it is lost or never seen. Replies "1" when that changed the value, "0" when it was so already.
 * -ENOSYS before 8.0, which runs no cfprefsd: there the host writes the file. v8 */
static int agent_preference(const char *args, const char *body, unsigned body_len)
{
    char domain[256];
    const char *key = strchr(args, ' ');
    if (!key || key == args || !key[1] || key - args >= sizeof(domain)) return -EINVAL;
    memcpy(domain, args, key - args);
    domain[key++ - args] = 0;
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
    /* 8.0's is 1140.1, 7.1's 847. Positive doubles compare as their bits do. */
    const long long *version = cf ? dlsym(cf, "kCFCoreFoundationVersionNumber") : 0;
    if (!version || *version < 0x4091D00000000000LL) return -ENOSYS;
    void *(*string)(void *, const char *, unsigned) = dlsym(cf, "CFStringCreateWithCString");
    void *(*data)(void *, const void *, long) = dlsym(cf, "CFDataCreate");
    void *(*plist)(void *, void *, unsigned long, void **) = dlsym(cf, "CFPropertyListCreateFromXMLData");
    long (*count)(void *) = dlsym(cf, "CFArrayGetCount");
    void *(*at)(void *, long) = dlsym(cf, "CFArrayGetValueAtIndex");
    void *(*get)(void *, void *, void *, void *) = dlsym(cf, "CFPreferencesCopyValue");
    void (*set)(void *, void *, void *, void *, void *) = dlsym(cf, "CFPreferencesSetValue");
    unsigned char (*sync)(void *, void *, void *) = dlsym(cf, "CFPreferencesSynchronize");
    unsigned char (*equal)(void *, void *) = dlsym(cf, "CFEqual");
    void (*release)(void *) = dlsym(cf, "CFRelease");
    void **host = dlsym(cf, "kCFPreferencesAnyHost");
    if (!string || !data || !plist || !count || !at || !get || !set || !sync || !equal || !release || !host) return -ENOSYS;
    void *bytes = data(0, body, body_len), *array = bytes ? plist(0, bytes, 0, 0) : 0;
    if (bytes) release(bytes);
    if (!array) return -EINVAL;
    void *value = count(array) ? at(array, 0) : 0;
    void *app = string(0, domain, 0x08000100), *name = string(0, key, 0x08000100), *user = string(0, "mobile", 0x08000100);
    void *old = get(name, app, user, *host);
    int changed = old ? !value || !equal(old, value) : value != 0, status = 0;
    if (changed) {
        set(name, value, app, user, *host);
        if (!sync(app, user, *host)) status = -EIO;
    }
    if (old) release(old);
    release(user);
    release(name);
    release(app);
    release(array);
    ag_response[0] = '0' + changed;
    ag_response_len = 1;
    return status;
}

#define AG_HELLO "it_agent v8\nops ping exec spawn signal preference sync put putpart get getrange chown unlink settime " \
    "launch frontmost lockstatus orientation dlicon halt type backspace uidump cadebug statusbar statusbarget\n"

static void agent_dispatch(unsigned size)
{
    char *nl = memchr(ag_request, '\n', size);
    if (!nl) { agent_done(-EINVAL); return; }
    *nl = 0;
    char *op = strchr(ag_request, ' ');
    if (!op) { agent_done(-EINVAL); return; }
    op++;
    char *args = strchr(op, ' ');
    if (args) *args++ = 0;
    else args = op + strlen(op);
    const char *body = nl + 1;
    unsigned body_len = size - (body - ag_request);
    int status = 0;
    if (!strcmp(op, "ping")) {
        /* Line 1 is the version; line 2 lists the ops (v1 agents send line 1 only). */
        ag_response_len = strlen(AG_HELLO);
        memcpy(ag_response, AG_HELLO, ag_response_len);
    } else if (!strcmp(op, "exec")) {
        status = agent_exec(args, body, body_len);
        if (!status) return;
        status = -status;
    } else if (!strcmp(op, "spawn")) {
        status = agent_spawn((char *)body, body_len);
        if (!status) return;
        status = -status;
    } else if (!strcmp(op, "signal")) {
        /* `number name`: kill(2) the process with that command name. 9.x and 10.x ship no launchctl to stop a job
         * with; launchd brings a daemon back as after any other end. v8 */
        char *name;
        long number = strtol(args, &name, 10);
        int pid = number > 0 && *name == ' ' ? process_id(name + 1) : 0;
        if (number <= 0 || *name != ' ') status = -EINVAL;
        else if (!pid) status = -ESRCH;
        else if (kill(pid, number)) status = -errno;
    } else if (!strcmp(op, "preference")) {
        status = agent_preference(args, body, body_len);
    } else if (!strcmp(op, "sync")) {
        sync();
    } else if (!strcmp(op, "type") || !strcmp(op, "backspace") || !strcmp(op, "uidump")) {
        if (body_len > 65536) status = -EFBIG;
        else status = agent_sbs(op, args);
        if (!status) return; /* The target process commits the result. */
    } else if (!strcmp(op, "launch") || !strcmp(op, "frontmost") || !strcmp(op, "lockstatus") || !strcmp(op, "orientation")) {
        status = agent_sbs(op, args);
    } else if (!strcmp(op, "cadebug")) {
        status = agent_cadebug(args);
    } else if (!strcmp(op, "statusbar")) {
        status = agent_statusbar(body, body_len);
    } else if (!strcmp(op, "statusbarget")) {
        status = agent_statusbarget(args);
    } else if (!strcmp(op, "halt")) {
        extern int reboot2(int, const char *);
        if (reboot2(8, 0)) status = -errno;
    } else if (!strcmp(op, "chown")) {
        char *end;
        errno = 0;
        long uid = strtol(args, &end, 10), gid = -1;
        if (!errno && end != args && *end == ' ') {
            char *path = end + 1;
            gid = strtol(path, &end, 10);
            if (errno || end == path || *end != ' ' || !end[1] || uid < 0 || gid < 0) status = -EINVAL;
            else if (lchown(end + 1, uid, gid)) status = -errno;
        } else status = -EINVAL;
    } else if (!strcmp(op, "unlink")) {
        if (!*args) status = -EINVAL;
        else if (unlink(args)) status = -errno;
    } else if (!strcmp(op, "dlicon")) {
        status = agent_sbs(op, args);
    } else if (!strcmp(op, "settime")) {
        char *end;
        errno = 0;
        long epoch = strtol(args, &end, 10);
        struct timeval tv = { epoch, 0 };
        if (errno || !*args || *end || epoch <= 0) status = -EINVAL;
        else if (settimeofday(&tv, 0)) status = -errno;
    } else if (!strcmp(op, "get") || !strcmp(op, "getrange")) {
        long long offset = 0;
        unsigned limit = AG_RESPONSE_MAX;
        int ranged = !strcmp(op, "getrange");
        if (ranged) {
            char *end;
            errno = 0;
            offset = strtoll(args, &end, 10);
            if (errno || end == args || *end != ' ' || offset < 0) {
                agent_done(-EINVAL); return;
            }
            args = end + 1;
            errno = 0;
            unsigned long requested = strtoul(args, &end, 10);
            if (errno || end == args || *end != ' ' || !end[1] ||
                requested > AG_RESPONSE_MAX) {
                agent_done(-EINVAL); return;
            }
            limit = requested;
            args = end + 1;
        }
        int fd = open(args, O_RDONLY | O_NOFOLLOW);
        struct stat st;
        if (fd < 0) status = -errno;
        else {
            if (fstat(fd, &st)) status = -errno;
            else if (!S_ISREG(st.st_mode) || st.st_size < 0) status = -EINVAL;
            else if (!ranged && st.st_size > AG_RESPONSE_MAX) status = -EFBIG;
            else if (offset < st.st_size) {
                if (st.st_size - offset < limit) limit = st.st_size - offset;
                if (lseek(fd, offset, SEEK_SET) < 0) status = -errno;
                while (!status && ag_response_len < limit) {
                    long n = read(fd, ag_response + ag_response_len, limit - ag_response_len);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) { status = n < 0 ? -errno : -EIO; break; }
                    ag_response_len += n;
                }
            }
            close(fd);
        }
    } else if (!strcmp(op, "put")) {
        char *mode = strrchr(args, ' '), *end;
        if (!mode) status = -EINVAL;
        else {
            *mode++ = 0;
            long permissions = strtol(mode, &end, 8);
            char tmp[4096];
            if (!*args || !*mode || *end || permissions < 0 || permissions > 0777 ||
                snprintf(tmp, sizeof(tmp), "%s.it-agent.XXXXXX", args) >= sizeof(tmp)) status = -EINVAL;
            else {
                int fd = mkstemp(tmp);
                if (fd < 0) status = -errno;
                else {
                    if (write_all(fd, body, body_len) || fchmod(fd, permissions) || fsync(fd)) status = -errno;
                    if (close(fd) && !status) status = -errno;
                    if (!status && rename(tmp, args)) status = -errno;
                    if (status) unlink(tmp);
                }
            }
        }
    } else if (!strcmp(op, "putpart")) {
        /* `offset final mode path`: a put too big for one request, in order.
         * Chunks append to path.it-agent-part (offset 0 starts it, any other
         * offset must equal its size); the final one fchmods, fsyncs and renames
         * it over path. Any failure discards the part: resend from 0. v3 */
        char *end, *path = 0, tmp[4096];
        long long offset;
        long final = -1, permissions = -1;
        errno = 0;
        offset = strtoll(args, &end, 10);
        if (!errno && end != args && *end == ' ' && offset >= 0) {
            char *p = end + 1;
            final = strtol(p, &end, 10);
            if (end != p && *end == ' ') {
                p = end + 1;
                permissions = strtol(p, &end, 8);
                if (end != p && *end == ' ' && end[1]) path = end + 1;
            }
        }
        if (!path || errno || (final != 0 && final != 1) || permissions < 0 || permissions > 0777 ||
            snprintf(tmp, sizeof(tmp), "%s.it-agent-part", path) >= sizeof(tmp)) status = -EINVAL;
        else {
            int fd = open(tmp, O_WRONLY | O_NOFOLLOW | (offset ? 0 : O_CREAT | O_TRUNC), 0600);
            struct stat st;
            if (fd < 0) status = -errno;
            else {
                if (fstat(fd, &st)) status = -errno;
                else if (!S_ISREG(st.st_mode) || st.st_size != offset) status = -EINVAL;
                else if (lseek(fd, offset, SEEK_SET) < 0 || write_all(fd, body, body_len) ||
                         (final && (fchmod(fd, permissions) || fsync(fd)))) status = -errno;
                if (close(fd) && !status) status = -errno;
                if (!status && final && rename(tmp, path)) status = -errno;
                if (status) unlink(tmp);
            }
        }
    } else status = -ENOSYS;
    agent_done(status);
}

static void agent_tick(void)
{
    static unsigned tick;
    static unsigned long long kept;   /* the boot's token, as this agent or the one before it claimed it */
    if (!agent_token) {
        agent_cancel();
        /* v7: claim keeping the token for the boot (1), or resume with it after a restart, a cancel or a lost call.
         * A host from before v7 ignores both and hands out a new token after a lease's silence, as before. */
        if (!kept) kept = agent_saved_token();
        agent_token = kept;
        int64_t token = qc(0x160, 0, 1, 0);
        agent_token = 0;
        if (token <= 0) return;
        agent_token = token;
        if (agent_token != kept) agent_save_token(kept = agent_token);
    }
    /* The poll's window carries the state report (agent-report.h); a host from before it ignores the window. Its
     * offset names the app in front, whose it_typein alone may take the host's keys (a host from before v7: unused). */
    static char report[AG_REPORT_MAX];
    unsigned report_len = agent_report_now(report);
    int64_t size = qc(0x161, report, (uint32_t)agent_report_front(), report_len);
    if (size < 0) { agent_token = 0; agent_cancel(); return; }
    if (!(++tick % 4)) {
        int64_t epoch = qc(0x165, 0, 0, 0);
        struct timeval tv;
        gettimeofday(&tv, 0);
        if (epoch > 0 && llabs(epoch - tv.tv_sec) > 2) {
            tv.tv_sec = epoch; tv.tv_usec = 0; settimeofday(&tv, 0);
        }
    }
    if (ag_child) { agent_child_tick(); return; }
    if (!size) return;
    if (size > AG_REQUEST_MAX) { agent_done(-EFBIG); return; }
    /* cpu_memory_rw_debug cannot fault in demand-zero guest pages. */
    memset(ag_request, 0, size + 1);
    for (unsigned off = 0; off < size;) {
        unsigned len = size - off;
        if (len > 1024) len = 1024;
        if (qc(0x162, ag_request + off, off, len) != len) {
            agent_done(-EIO); return;
        }
        off += len;
    }
    ag_request[size] = 0;
    agent_dispatch(size);
}
