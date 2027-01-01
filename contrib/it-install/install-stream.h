/* it_install's reader of the host's stream (it_install.c): includes what it needs before this one. */
#define QC_AG_STREAM_READ 0x16b
#define QC_AG_STREAM_DONE 0x16c

static long long qc(unsigned call, void *buffer, unsigned offset, unsigned length);

static unsigned st_id;
static char st_buffer[65536];   /* never paged out, so the host can write to it once it has been touched */
static unsigned st_at, st_end;

static int st_fill(void)
{
    memset(st_buffer, 0, sizeof(st_buffer));
    for (;;) {
        long long n = qc(QC_AG_STREAM_READ, st_buffer, st_id, sizeof(st_buffer));
        if (n < 0 || n > (long long)sizeof(st_buffer)) return -ECONNRESET;   /* the host gave up */
        if (n) {
            st_at = 0;
            st_end = n;
            return 0;
        }
        pg_run(0.005);
    }
}

static int st_line(char *line, unsigned size)
{
    for (unsigned n = 0; n < size; n++) {
        int status = st_at == st_end ? st_fill() : 0;
        if (status) return status;
        char c = st_buffer[st_at++];
        line[n] = c == '\n' ? 0 : c;
        if (c == '\n') return 0;
        if ((unsigned char)c < 32 || c == 127) return -EINVAL;
    }
    return -ENAMETOOLONG;
}

/* PATH is NAME.app/ and at least one more component, none of them empty, "." or "..". */
static int st_inside(const char *path, const char *app)
{
    size_t n = strlen(app);
    if (strncmp(path, app, n) || path[n] != '/') return 0;
    for (const char *p = path;; p++) {
        size_t part = strcspn(p, "/");
        if (!part || (part == 1 && p[0] == '.') || (part == 2 && p[0] == '.' && p[1] == '.')) return 0;
        p += part;
        if (!*p) return 1;
    }
}

static int st_parents(char *path)
{
    for (char *p = path; (p = strchr(p, '/')); p++) {
        *p = 0;
        int failed = mkdir(path, 0755) && errno != EEXIST;
        *p = '/';
        if (failed) return -errno;
    }
    return 0;
}

static unsigned long long st_total, st_written;

static int st_file(char *path, unsigned long long size, int mode)
{
    int status = st_parents(path);
    if (status) return status;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
    if (fd < 0) return -errno;
    while (size && !status) {
        if (st_at == st_end && (status = st_fill())) break;
        unsigned n = st_end - st_at;
        if (n > size) n = size;
        long wrote = write(fd, st_buffer + st_at, n);
        if (wrote < 0) status = -errno;
        else {
            st_at += wrote;
            size -= wrote;
            st_written += wrote;
            /* the link has no integer division */
            progress_show(1, (unsigned)(st_written >> 10) * 100.0 / ((unsigned)(st_total >> 10) + 1));
        }
    }
    if (close(fd) && !status) status = -errno;
    return status;
}

/* Writes the stream's files below the current directory, new and empty, and its NAME.app to app. 0, or -errno. */
static int receive_app(char *app, unsigned size)
{
    char line[PATH_MAX + 32], *end;
    struct statfs fs;
    int status;
    while (!(status = st_line(line, sizeof(line))) && line[0] == '%') {
        int part = atoi(line + 1);
        progress_show(0, part < 0 ? 0 : part > 100 ? 100 : part);
    }
    if (status) return status;
    errno = 0;
    unsigned long long left = strtoull(line, &end, 10);
    size_t n = strlen(end);
    if (errno || line[0] < '0' || line[0] > '9' || *end != ' ' || n < 6 || n > size || strchr(end + 1, '/') ||
        strcmp(end + n - 4, ".app")) return -EINVAL;
    memcpy(app, end + 1, n);
    st_total = left;
    if (statfs(".", &fs)) return -errno;
    /* installd and the system need room besides */
    if (left + (16 << 20) > (unsigned long long)fs.f_bavail * fs.f_bsize) return -ENOSPC;
    while (!(status = st_line(line, sizeof(line))) && strcmp(line, ".")) {
        errno = 0;
        unsigned long long bytes = strtoull(line, &end, 10);
        if (errno || line[0] < '0' || line[0] > '9' || bytes > left || *end != ' ' || (end[1] != 'x' && end[1] != '-') ||
            end[2] != ' ' || !st_inside(end + 3, app)) return -EINVAL;
        left -= bytes;
        if ((status = st_file(end + 3, bytes, end[1] == 'x' ? 0755 : 0644))) return status;
    }
    return status;
}

static void remove_tree(char *path)
{
    char *paths[] = { path, 0 };
    FTS *fts = fts_open(paths, FTS_PHYSICAL | FTS_NOSTAT, 0);
    FTSENT *e;
    while (fts && (e = fts_read(fts))) {
        if (e->fts_info != FTS_D) remove(e->fts_accpath);
    }
    if (fts) fts_close(fts);
}

/* Moves what the stream's NAME.app at FROM has of an app's own files into its container, in place of what installd made
 * there. 0, or -errno. */
static int give_files(const char *from, const char *container)
{
    static const char *const kept[] = { "Documents", "Library/Preferences" };
    char source[PATH_MAX], to[PATH_MAX];
    struct stat st;
    snprintf(to, sizeof(to), "%s/Library", container);
    if (lstat(to, &st) || !S_ISDIR(st.st_mode)) return -ENOTDIR;
    for (unsigned i = 0; i < sizeof(kept) / sizeof(*kept); i++) {
        snprintf(source, sizeof(source), "%s/%s", from, kept[i]);
        if (lstat(source, &st) || !S_ISDIR(st.st_mode)) continue;
        snprintf(to, sizeof(to), "%s/%s", container, kept[i]);
        remove_tree(to);
        if (rename(source, to)) return -errno;
    }
    return 0;
}

/* What an app of the system keeps: NAME at FROM into FOLDER of the user's LIBRARY, which has none before the app first opens.
 * One that is there may be open, or newer, and stays. 0, or -errno. */
static int give_new(const char *from, const char *name, const char *library, const char *folder)
{
    char source[PATH_MAX], to[PATH_MAX];
    struct stat st;
    snprintf(source, sizeof(source), "%s/%s", from, name);
    snprintf(to, sizeof(to), "%s/%s", library, folder);
    if (lstat(source, &st)) return -errno;
    if (lstat(to, &st) || !S_ISDIR(st.st_mode)) return -ENOTDIR;
    snprintf(to, sizeof(to), "%s/%s/%s", library, folder, name);
    if (!lstat(to, &st)) return -EEXIST;
    return rename(source, to) ? -errno : 0;
}
