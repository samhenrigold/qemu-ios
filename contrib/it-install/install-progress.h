/*
 * The bar and the label ("Downloading...", "Installing...") on SpringBoard's icon for a download. SpringBoard takes them
 * from the iTunes Store daemon's notification center alone (../it-instprogress/README.md), which this process stands in
 * for while it runs: with the daemon's job unloaded its name is free. Without any part of this the install goes on, and
 * the icon stays at "Waiting...".
 */
#define STORE_JOB "/System/Library/LaunchDaemons/com.apple.itunesstored.plist"
#define UTF8 0x08000100

static void *(*pg_msg)(void *, void *, ...);
static void *(*pg_class)(const char *), *(*pg_sel)(const char *);
static void *(*pg_string)(void *, const char *, unsigned);
static int (*pg_loop)(void *, double, unsigned char);
static void **pg_mode;
static void *pg_center, *pg_status, *pg_item;

#define MSG(object, selector, ...) pg_msg(object, pg_sel(selector) __VA_OPT__(,) __VA_ARGS__)
#define NEW(class) MSG(MSG(pg_class(class), "alloc"), "init")
#define STR(text) pg_string(0, text, UTF8)

static void store_job(char *verb)
{
    char *argv[] = { "/bin/launchctl", verb, STORE_JOB, 0 }, *environment[] = { 0 };
    pid_t pid;
    if (!posix_spawn(&pid, argv[0], 0, 0, argv, environment)) waitpid(pid, 0, 0);
}

static void pg_run(double seconds)
{
    if (pg_center) pg_loop(*pg_mode, seconds, 0);
    else if (seconds > 0) usleep(5000);
}

static void pg_post(const char *name, const char *key, void *value, const char *key2, void *value2)
{
    void *info = NEW("NSMutableDictionary");
    MSG(info, "setObject:forKey:", value, STR(key));
    if (key2) MSG(info, "setObject:forKey:", value2, STR(key2));
    MSG(pg_center, "postNotificationName:userInfo:", STR(name), info);
    pg_run(0);
}

static void *pg_archive(void *object)
{
    return MSG(pg_class("NSArchiver"), "archivedDataWithRootObject:", object);
}

/* part: 0..100 of the download, or then of the install. */
static void progress_show(int installing, int part)
{
    static int shown = -1;
    if (!pg_center || shown == installing * 1000 + part) return;
    shown = installing * 1000 + part;
    void *pool = NEW("NSAutoreleasePool"), *progress = NEW("ISOperationProgress");
    MSG(progress, "setOperationType:", installing);
    MSG(progress, "setMaxValue:", 100ll);
    MSG(progress, "setCurrentValue:", (long long)part);
    MSG(pg_status, "setProgress:", progress);
    pg_post("ISNotificationDownloadStatusChanged", "item-id", pg_item, "param", pg_archive(pg_status));
    MSG(pool, "drain");
}

static void progress_begin(unsigned item)
{
    void *objc = dlopen("/usr/lib/libobjc.A.dylib", 2);
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
    dlopen("/System/Library/PrivateFrameworks/AppSupport.framework/AppSupport", 2);
    void *store = dlopen("/System/Library/PrivateFrameworks/iTunesStore.framework/iTunesStore", 2);
    if (!objc || !cf || !store) return;
    pg_msg = dlsym(objc, "objc_msgSend");
    pg_class = dlsym(objc, "objc_getClass");
    pg_sel = dlsym(objc, "sel_registerName");
    pg_string = dlsym(cf, "CFStringCreateWithCString");
    pg_loop = dlsym(cf, "CFRunLoopRunInMode");
    pg_mode = dlsym(cf, "kCFRunLoopDefaultMode");
    if (!pg_msg || !pg_class || !pg_sel || !pg_string || !pg_loop || !pg_mode ||
        !pg_class("CPDistributedNotificationCenter") || !pg_class("ISDownload")) return;
    void *pool = NEW("NSAutoreleasePool");
    store_job("unload");
    pg_center = MSG(pg_class("CPDistributedNotificationCenter"), "centerNamed:",
                    STR("com.apple.iTunesStore.daemon-notifications"));
    if (pg_center) {
        MSG(pg_center, "retain");
        MSG(pg_center, "runServerOnCurrentThread");
        pg_run(1);      /* SpringBoard checks in again: it is told that the server restarted */
        pg_item = MSG(MSG(pg_class("NSNumber"), "numberWithUnsignedInt:", item), "retain");
        pg_status = NEW("ISDownloadStatus");
        void *download = NEW("ISDownload"), *facts = NEW("NSMutableDictionary");
        MSG(facts, "setObject:forKey:", pg_item, STR("item-id"));
        MSG(download, "setMetadata:", MSG(MSG(pg_class("ISDownloadMetadata"), "alloc"), "initWithDictionary:", facts));
        MSG(download, "setStatus:", pg_status);
        pg_post("ISNotificationDownloadsAdded", "param", pg_archive(MSG(pg_class("NSArray"), "arrayWithObject:", download)),
                "indexSet", pg_archive(MSG(pg_class("NSIndexSet"), "indexSetWithIndex:", 0)));
    }
    MSG(pool, "drain");
}

static void progress_end(void)
{
    if (!pg_center) return;
    void *pool = NEW("NSAutoreleasePool");
    pg_post("ISNotificationDownloadsRemoved", "param", MSG(pg_class("NSArray"), "arrayWithObject:", pg_item), 0, 0);
    pg_run(0.2);
    MSG(pool, "drain");
    store_job("load");
}
