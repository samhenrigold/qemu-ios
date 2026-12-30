/* Included by it_agent.c. iOS 9's pasteboard, by its file.
 *
 * iOS 9's pasteboardd answers only a process that is an app in front, or a view service ("Not allowing bundle ID %@
 * access to the pasteboard while it's not foreground", 13G36 pasteboardd 0x9090); no entitlement lets a daemon in, and
 * UIPasteboard then does nothing without saying so. 8.x has no such check, and 10.x another server, which has none.
 * But pasteboardd writes its database inside every set and reads it when it starts, which it does on demand: so the
 * text is read there, and set by writing it there and ending the pasteboardd that has the old one.
 *
 * The database: [1, {name, persistent, changecount, items: {mobile: [{type: data}, ...]}, ...}, ...]. Data of 4 KB and
 * more has its own file ("data<time>") in the pasteboard's directory beside it, and its name in place of the data. */
#include <dirent.h>
#include <signal.h>
#include <string.h>
#include <sys/sysctl.h>

#define PB_DIR "/var/mobile/Library/Caches/com.apple.UIKit.pboard"
#define PB_DB PB_DIR "/pasteboardDB"
#define PB_MOBILE 501

/* The pid of the process whose command name is `name`, 0 when there is none. */
static int process_id(const char *name)
{
    int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL }, pid = 0;
    size_t size = 0;
    if (sysctl(mib, 3, 0, &size, 0, 0)) return 0;
    size += 16 * sizeof(struct kinfo_proc);  /* room for what starts between the two calls */
    struct kinfo_proc *procs = malloc(size);
    if (procs && !sysctl(mib, 3, procs, &size, 0, 0)) {
        for (unsigned i = 0; i < size / sizeof(procs[0]) && !pid; i++) {
            if (!strcmp(procs[i].kp_proc.p_comm, name)) pid = procs[i].kp_proc.p_pid;
        }
    }
    free(procs);
    return pid;
}

/* iOS 9.x, by CoreFoundation: 1240.1 is 9.0's, 1348 is 10.0's. Positive doubles compare as their bits do. */
static int pb_is_ios9(void *cf)
{
    const long long *version = dlsym(cf, "kCFCoreFoundationVersionNumber");
    return version && *version >= 0x4093600000000000LL && *version < 0x4095100000000000LL;
}

static id_ pb_str(const char *s) { return m1s(cls_string, sel_stringWithUTF8, s); }
static id_ pb_get(id_ dictionary, const char *key) { return dictionary ? m1(dictionary, S("objectForKey:"), pb_str(key)) : 0; }
static id_ pb_at(id_ array, long i) { return m1(array, S("objectAtIndex:"), (id_)i); }
static int pb_is(id_ object, const char *class)
{
    return object && ((long)m1(object, S("isKindOfClass:"), C(class)) & 0xff);
}

/* The general pasteboard's place in the database `db` (0: it isn't there). */
static long pb_general(id_ db)
{
    for (long i = 1, n = db ? mlong(db, S("count")) : 0; i < n; i++) {
        id_ board = pb_at(db, i), name = pb_is(board, "NSDictionary") ? pb_get(board, "name") : 0;
        if (name && ((long)m1(name, S("isEqualToString:"), pb_str("com.apple.UIKit.pboard.general")) & 0xff)) return i;
    }
    return 0;
}

/* A large item's data, from its file in one of the pasteboards' directories. */
static id_ pb_file(id_ name)
{
    const char *file = (const char *)m0(name, S("UTF8String"));
    DIR *dir = file && !strchr(file, '/') ? opendir(PB_DIR) : 0;
    id_ data = 0;
    for (struct dirent *e; dir && !data && (e = readdir(dir));) {
        char path[1024];
        if (e->d_name[0] == '.' ||
            snprintf(path, sizeof(path), PB_DIR "/%s/%s", e->d_name, file) >= (int)sizeof(path)) continue;
        data = m1(C("NSData"), S("dataWithContentsOfFile:"), pb_str(path));
    }
    if (dir) closedir(dir);
    return data;
}

static id_ pb_db_text(void)
{
    id_ db = m1(C("NSArray"), S("arrayWithContentsOfFile:"), pb_str(PB_DB));
    long at = pb_general(db);
    id_ items = at ? pb_get(pb_at(db, at), "items") : 0;
    items = pb_is(items, "NSDictionary") ? pb_get(items, "mobile") : 0;
    id_ item = pb_is(items, "NSArray") && mlong(items, S("count")) ? pb_at(items, 0) : 0;
    if (!pb_is(item, "NSDictionary")) return 0;
    id_ text = m1(item, S("objectForKey:"), s_uti);
    if (!text) text = m1(item, S("objectForKey:"), s_uti_text);
    return pb_is(text, "NSData") ? text : pb_is(text, "NSString") ? pb_file(text) : 0;
}

static void pb_db_set(id_ string)
{
    id_ db = m1(C("NSMutableArray"), S("arrayWithContentsOfFile:"), pb_str(PB_DB));
    long at = pb_general(db);
    id_ cls_dictionary = C("NSMutableDictionary"), cls_number = C("NSNumber"), set = S("setObject:forKey:");
    id_ board = m0(cls_dictionary, S("dictionary")), items = m0(cls_dictionary, S("dictionary"));
    id_ item = m0(cls_dictionary, S("dictionary"));
    id_ count = at ? pb_get(pb_at(db, at), "changecount") : 0;

    if (at) m1(board, S("addEntriesFromDictionary:"), pb_at(db, at));
    m2(item, set, m1(string, S("dataUsingEncoding:"), (id_)4 /* UTF-8 */), s_uti);
    m2(items, set, m1(C("NSArray"), S("arrayWithObject:"), item), pb_str("mobile"));
    m2(board, set, items, pb_str("items"));
    m2(board, set, pb_str("com.apple.UIKit.pboard.general"), pb_str("name"));
    m2(board, set, m1(cls_number, S("numberWithBool:"), (id_)1), pb_str("persistent"));
    m2(board, set, m1(cls_number, S("numberWithInt:"), (id_)((count ? mlong(count, S("intValue")) : 0) + 1)),
       pb_str("changecount"));
    if (!db || !mlong(db, S("count"))) {
        db = m1(C("NSMutableArray"), S("arrayWithObject:"), m1(cls_number, S("numberWithInt:"), (id_)1));
    }
    if (at) m2(db, S("replaceObjectAtIndex:withObject:"), (id_)at, board);
    else m1(db, S("addObject:"), board);
    if (!mkdir(PB_DIR, 0755)) chown(PB_DIR, PB_MOBILE, PB_MOBILE);  /* there from pasteboardd's first start on */
    if (!((long)m2(db, S("writeToFile:atomically:"), pb_str(PB_DB), (id_)1) & 0xff)) return;
    chown(PB_DB, PB_MOBILE, PB_MOBILE);
    int pid = process_id("pasteboardd");
    if (pid > 1) kill(pid, SIGKILL);  /* asked to end, it might write what it holds first */
}

/* Whether the database has been written since the last call. */
static int pb_db_changed(void)
{
    static struct stat last;
    struct stat now;
    if (stat(PB_DB, &now)) return 0;
    int same = now.st_ino == last.st_ino && now.st_mtime == last.st_mtime && now.st_size == last.st_size;
    last = now;
    return !same;
}
