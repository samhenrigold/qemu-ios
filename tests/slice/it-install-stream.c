/* The guest's installer writes, as root, what an untrusted app archive names: only below its own directory, never more
 * than was announced, and nothing after the host gives up.
 *
 * SLICE:install-stream contrib/it-install/install-stream.h file
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>
static void pg_run(double seconds) {}
static int shown[2];
static void progress_show(int installing, int part)
{
    assert(part >= shown[installing] && part <= 100);
    shown[installing] = part;
}
#include "install-stream.h"

static const char *sent;
static size_t sent_left, sent_part;
static long long qc(unsigned call, void *buffer, unsigned offset, unsigned length)
{
    static int waited;
    assert(call == QC_AG_STREAM_READ && offset == 7);
    if ((waited = !waited)) return 0;
    if (!sent_left) return -1;
    size_t n = sent_part < length ? sent_part : length;
    if (n > sent_left) n = sent_left;
    memcpy(buffer, sent, n);
    sent += n;
    sent_left -= n;
    return n;
}

static char app[NAME_MAX + 1];
static int receive(const char *stream, size_t part)
{
    char dir[] = "app.XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    sent = stream;
    sent_left = strlen(stream);
    sent_part = part;
    st_at = st_end = 0;
    st_id = 7;
    st_written = shown[0] = shown[1] = 0;
    int status = receive_app(app, sizeof(app));
    if (status) assert(!chdir(".."));
    return status;
}

static void holds(const char *path, const char *want, int mode)
{
    char got[64] = "";
    struct stat st;
    int fd = open(path, O_RDONLY);
    assert(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0777) == mode && st.st_size == (off_t)strlen(want));
    assert(read(fd, got, sizeof(got)) == st.st_size && !strcmp(got, want));
    close(fd);
}

int main(void)
{
    static const char good[] = "% 0\n% 50\n% 400\n9 My Game.app\n5 x My Game.app/My Game\nab\nde0 - My Game.app/empty\n4 - My Game.app/a/b/..c\nwxyz.\n";
    umask(022);
    for (size_t part = 1; part < sizeof(good); part++) {
        assert(!receive(good, part) && !strcmp(app, "My Game.app"));
        holds("My Game.app/My Game", "ab\nde", 0755);
        holds("My Game.app/empty", "", 0644);
        holds("My Game.app/a/b/..c", "wxyz", 0644);
        assert(shown[0] == 100 && !chdir(".."));
    }
    static const char *const refused[] = {
        "1 - A.app/x\nx.\n", "9 A\n.\n", "9 x/A.app\n.\n", "9 ../A.app\n.\n", "-1 A.app\n.\n", "99999999999999999999999 A.app\n.\n",
        "9 A.app\n1 - A.app/../../out\nx.\n", "9 A.app\n1 - A.app/..\nx.\n", "9 A.app\n1 - /A.app/x\nx.\n", "9 A.app\n1 - B.app/x\nx.\n",
        "9 A.app\n1 - A.app\nx.\n", "9 A.app\n1 - A.app/\nx.\n", "9 A.app\n1 - A.app//x\nx.\n", "9 A.app\n1 - A.app/./x\nx.\n",
        "9 A.app\n10 - A.app/x\n0123456789.\n", "9 A.app\n5 - A.app/x\n012345 - A.app/y\n01234.\n", "9 A.app\n1 s A.app/x\nx.\n",
        "9 A.app\n1 - A.app/a\tb\nx.\n", "9 A.app\n1 - A.app/x\nx1 - A.app/x\ny.\n", "9 A.app\n1 - A.app/x\nx1 - A.app/x/y\ny.\n",
        "4000000000000000 A.app\n.\n", "9 A.app\n5 - A.app/x\n01", "9 A.app\n", "",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(*refused); i++) {
        int status = receive(refused[i], 7);
        if (status >= 0) printf("taken: %s\n", refused[i]);
        assert(status < 0 && access("out", F_OK) && access("../out", F_OK));
    }
    /* An app's own files take the place of what installd made, also where that is a link that leads elsewhere. */
    assert(!receive("99 files.app\n3 - files.app/Documents/save/1\nabc2 - files.app/Library/Preferences/com.x.plist\nde1 - files.app/Library/Caches/no\nx.\n", 7));
    assert(!mkdir("box", 0755) && give_files("files.app", "box") == -ENOTDIR);
    assert(!mkdir("box/Library", 0755) && !mkdir("box/Library/Preferences", 0755) && !mkdir("elsewhere", 0755) && !symlink("../elsewhere", "box/Documents"));
    close(open("elsewhere/stays", O_CREAT | O_WRONLY, 0644));
    close(open("box/Library/Preferences/old", O_CREAT | O_WRONLY, 0644));
    assert(!give_files("files.app", "box"));
    holds("box/Documents/save/1", "abc", 0644);
    holds("box/Library/Preferences/com.x.plist", "de", 0644);
    holds("elsewhere/stays", "", 0644);
    assert(access("box/Library/Preferences/old", F_OK) && access("box/Library/Caches", F_OK));

    /* Notes that are there already stay. */
    assert(!chdir("..") && !receive("9 files.app\n3 - files.app/Notes/notes.db\nold.\n", 7));
    assert(!mkdir("Library", 0755) && !give_new("files.app", "Notes", "Library", "."));
    holds("Library/Notes/notes.db", "old", 0644);
    assert(!mkdir("files.app/Notes", 0755) && give_new("files.app", "Notes", "Library", ".") == -EEXIST);
    holds("Library/Notes/notes.db", "old", 0644);
    return 0;
}
