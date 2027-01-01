/* itsong1x FILE EXTENSION MS TITLE ARTIST ALBUM, the last two or "": adds a song to the library of iPhone OS 1.0 (itsong1x.h). The page sends it there, and the
 * file. Written under iTunes' sync lock. An iPod app that runs reads the library again only after a whole sync, for which
 * SpringBoard shows Sync in progress, so there is one only then. */
#include "itsong1x.h"
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define MEDIA "/var/root/Media"
#define SYNC "com.apple.itunes-mobdev."
#define SEEN 1500000   /* us: SpringBoard misses an end that comes sooner */
#define LIBRARY MEDIA "/iTunes_Control/iTunes/iTunesDB"

static int fail(const char *what)
{
    printf("itsong1x: %s: %s\n", what, strerror(errno));
    return 1;
}

static int runs(const char *name)
{
    int all[] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL }, found = 0;
    size_t size = 0;
    struct kinfo_proc *p;
    if (sysctl(all, 3, NULL, &size, NULL, 0) || !(p = malloc(size += 16 * sizeof(*p)))) return 0;
    if (!sysctl(all, 3, p, &size, NULL, 0)) {
        for (size_t i = 0; i < size / sizeof(*p); i++) found |= !strncmp(p[i].kp_proc.p_comm, name, MAXCOMLEN);
    }
    free(p);
    return found;
}

static int add(struct song *s)
{
    static uint8_t old[MOST_LIBRARY];
    size_t length;
    ssize_t n = 0, got = 0;
    int fd = open(LIBRARY, O_RDONLY);
    uint8_t *new;
    if (fd < 0 && errno != ENOENT) return fail("library");
    if (fd >= 0) {
        while (n < (ssize_t)sizeof(old) && (got = read(fd, old + n, sizeof(old) - n)) > 0) n += got;
        close(fd);
        if (got < 0) return fail("library");
        if (!n) { errno = EFTYPE; return fail("library"); }
    }
    if (!(new = with_song(old, n, s, &length))) { errno = EFTYPE; return fail("library"); }
    fd = open(LIBRARY ".new", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, new, length) != (ssize_t)length || fsync(fd) || close(fd)) return fail("write");
    return rename(LIBRARY ".new", LIBRARY) ? fail("rename") : 0;
}

int main(int argc, char **argv)
{
    static const char *const FOLDERS[] = { MEDIA, MEDIA "/iTunes_Control", MEDIA "/iTunes_Control/iTunes",
                                           MEDIA "/iTunes_Control/Music", MEDIA "/iTunes_Control/Music/F00" };
    static const char *const KINDS[][3] = { { "mp3", "MP3 ", "MPEG audio file" }, { "m4a", "M4A ", "AAC audio file" },
                                            { "wav", "WAV ", "WAV audio file" } };
    char path[128], location[128];
    struct song s = { .location = location, .stamp = time(NULL) + 2082844800u };
    struct stat st;
    int lock, failed, sync = runs("MobileMusicPlayer");
    if (argc != 7) return 2;
    for (int i = 0; i < 3; i++) if (!strcmp(argv[2], KINDS[i][0])) s.type = KINDS[i][1], s.kind = KINDS[i][2];
    if (!s.type) return 2;
    if (stat(argv[1], &st)) return fail(argv[1]);
    for (int i = 0; i < 5; i++) if (mkdir(FOLDERS[i], 0755) && errno != EEXIST) return fail(FOLDERS[i]);
    if (*argv[5]) s.artist = argv[5];
    if (*argv[6]) s.album = argv[6];
    s.title = argv[4], s.ms = strtoul(argv[3], NULL, 10), s.bytes = st.st_size;
    s.id = (uint64_t)arc4random() << 32 | arc4random() | 4;
    snprintf(path, sizeof(path), "%s/LT%012llX.%s", FOLDERS[4], (unsigned long long)s.id >> 16, argv[2]);
    snprintf(location, sizeof(location), ":iTunes_Control:Music:F00:%s", strrchr(path, '/') + 1);

    if (sync) notify_post(SYNC "syncWillStart");
    lock = open(MEDIA "/com.apple.itunes.lock_sync", O_RDWR | O_CREAT, 0644);
    if (sync) notify_post(SYNC "syncLockRequest");
    for (int i = 0; lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) && i < 25; i++) usleep(200000);
    if (sync) notify_post(SYNC "syncDidStart"), usleep(SEEN);
    failed = rename(argv[1], path) ? fail(path) : add(&s);
    if (failed) unlink(path);
    if (lock >= 0) close(lock);
    if (sync) notify_post(SYNC "syncDidFinish");
    if (!failed) printf("%s\n", strrchr(path, '/') + 1);
    return failed;
}
