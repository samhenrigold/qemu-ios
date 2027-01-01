/* A bounded native Saved Photos client: PLCameraAlbum on 3.1 and 3.2, ALAssetsLibrary from 4.0. A persistent
 * receipt prevents replay when a previous process died during an async save.
 * Native Photos supplies the saved photo's identity for deletion reconciliation: the DCIM path (3.x) or the
 * asset's assets-library URL (4.0 on). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <dlfcn.h>
#include <errno.h>

#define ROOT "/var/mobile/Media/LightTouch"
#define DCIM "/var/mobile/Media/DCIM"
typedef void *ID;
static ID (*getclass)(const char *), (*selector)(const char *);
static void *send;
static char photo_path[256], receipt_path[256], saved_path[256];
#define CALL(ret,args) ((ret (*)args)send)
static ID m0(ID o, const char *s) { return CALL(ID,(ID,ID))(o,selector(s)); }
static ID m1(ID o, const char *s, ID value) { return CALL(ID,(ID,ID,ID))(o,selector(s),value); }
static ID string(const char *s) {
    return CALL(ID,(ID,ID,const char *))(getclass("NSString"),selector("stringWithUTF8String:"),s);
}
static const char *utf8(ID o) { return CALL(const char *,(ID,ID))(o,selector("UTF8String")); }
static void fail(const char *reason) {
    fprintf(stderr,"itphoto: %s\n",reason);
    _exit(1);
}
#include "stage.h"
static void complete(void) {
    /* A repeated content import may have staged the JPEG again. */
    unlink(photo_path);
    puts("already-imported");
    fflush(stdout);
    _exit(0);
}
static int component(const char *s) {
    size_t length = strlen(s);
    if (!length || length > 128 || s[0] == '.') return 0;
    for (; *s; ++s) {
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
              (*s >= '0' && *s <= '9') || *s == '-' || *s == '_' || *s == '.')) return 0;
    }
    return 1;
}
static void directory(const char *path) {
    struct stat st;
    if (lstat(path,&st) || !S_ISDIR(st.st_mode)) fail("invalid staging directory");
}
/* Only native DCIM originals can be recorded. */
static int asset_path(const char *path) {
    const char *prefix = DCIM "/";
    if (!path || strncmp(path,prefix,strlen(prefix))) return 0;
    const char *folder = path + strlen(prefix), *slash = strchr(folder,'/');
    if (!slash || slash-folder != 8 || strncmp(folder+3,"APPLE",5)) return 0;
    for (int i=0; i<3; ++i) if (folder[i]<'0' || folder[i]>'9') return 0;
    const char *name = slash+1;
    if (strlen(name)!=12 || strncmp(name,"IMG_",4) || strcmp(name+8,".JPG")) return 0;
    for (int i=4; i<8; ++i) if (name[i]<'0' || name[i]>'9') return 0;
    return 1;
}
/* 4.0 on: ALAssetsLibrary's URL for a saved photo, assets-library://asset/asset.JPG?id=…&ext=JPG. */
#define ASSET_URL "assets-library://asset/asset.JPG?id="
static int asset_url(const char *url) {
    if (!url || strncmp(url,ASSET_URL,strlen(ASSET_URL))) return 0;
    const char *id = url + strlen(ASSET_URL), *end = strchr(id,'&');
    if (!end || end == id || end-id > 64 || strcmp(end,"&ext=JPG")) return 0;
    for (; id < end; ++id)
        if (!((*id >= 'a' && *id <= 'z') || (*id >= 'A' && *id <= 'Z') || (*id >= '0' && *id <= '9') || *id == '-'))
            return 0;
    return 1;
}
/* Check the directories as well as the original before reconciling deletion.
 * A missing album is a deletion; a symlink or unreadable directory is not. */
static int asset_exists(const char *path) {
    if (!asset_path(path)) fail("invalid saved photo identity");
    struct stat st;
    if (lstat(DCIM,&st) || !S_ISDIR(st.st_mode)) fail("cannot inspect Photos directory");
    char album[sizeof(DCIM)+9];
    snprintf(album,sizeof(album),"%.*s",(int)(strrchr(path,'/')-path),path);
    if (lstat(album,&st)) {
        if (errno == ENOENT) return 0;
        fail("cannot inspect saved photo album");
    }
    if (!S_ISDIR(st.st_mode)) fail("saved photo album is not a directory");
    if (lstat(path,&st)) {
        if (errno == ENOENT) return 0;
        fail("cannot inspect saved photo");
    }
    if (!S_ISREG(st.st_mode)) fail("saved photo is not a regular file");
    return 1;
}
static void receipt(int first) {
    int flags = O_WRONLY|O_NOFOLLOW|O_NONBLOCK|(first ? O_CREAT|O_EXCL : O_TRUNC);
    int fd = open(receipt_path,flags,0600);
    if (fd < 0) fail("cannot write import receipt; outcome may be unknown");
    struct stat st;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode)) fail("invalid import receipt");
    char completed[272];
    snprintf(completed,sizeof(completed),"done\n%s\n",saved_path);
    const char *text = first ? "pending\n" : completed;
    size_t length = strlen(text), offset = 0;
    while (offset < length) {
        ssize_t count = write(fd,text+offset,length-offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) fail("cannot finish import receipt; outcome may be unknown");
        offset += count;
    }
    if (fsync(fd)) fail("cannot flush import receipt; outcome may be unknown");
    close(fd);
}

/* The host supplies a baseline JPEG, already oriented and downsampled. Check
 * dimensions before asking UIKit to decode it in the 128 MiB guest. */
static int jpeg_size(FILE *file) {
    if (fgetc(file) != 0xff || fgetc(file) != 0xd8) return 0;
    for (;;) {
        if (fgetc(file) != 0xff) return 0;
        int marker;
        do { marker = fgetc(file); } while (marker == 0xff);
        if (marker <= 0 || marker == 0xda || marker == 0xd9) return 0;
        int hi = fgetc(file), lo = fgetc(file);
        if (hi < 0 || lo < 0) return 0;
        int length = (hi << 8) | lo;
        if (length < 2) return 0;
        if (marker == 0xc0) {
            unsigned char frame[6];
            if (length < 8 || fread(frame,1,sizeof(frame),file) != sizeof(frame)) return 0;
            int height = (frame[1] << 8) | frame[2];
            int width = (frame[3] << 8) | frame[4];
            return frame[0] == 8 && width > 0 && width <= 2048 && height > 0 && height <= 2048
                && (frame[5] == 1 || frame[5] == 3) && length == 8 + 3*frame[5];
        }
        if ((marker >= 0xc1 && marker <= 0xc3) || (marker >= 0xc5 && marker <= 0xcf && marker != 0xc8 && marker != 0xcc))
            return 0;
        if (fseek(file,length-2,SEEK_CUR)) return 0;
    }
}
static void staged_photo(void) {
    int fd = open(photo_path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 16*1024*1024)
        fail("staged photo must be a regular JPEG of at most 16 MiB");
    FILE *file = fdopen(fd,"rb");
    if (!file || !jpeg_size(file)) fail("expected an 8-bit baseline JPEG no larger than 2048 pixels per side");
    fclose(file);
}
static void saved(ID self, ID cmd, ID image, ID error, void *context) {
    (void)self; (void)cmd; (void)image;
    if (error) {
        const char *reason = utf8(m0(error,"localizedDescription"));
        fail(reason ? reason : "Photos did not confirm the save; outcome may be unknown");
    }
    const char *path = context ? utf8((ID)context) : NULL;
    if (!asset_path(path)) fail("Photos returned no valid asset identity; outcome may be unknown");
    snprintf(saved_path,sizeof(saved_path),"%s",path);
    if (!asset_exists(saved_path))
        fail("Photos asset is not readable; outcome may be unknown");
    receipt(0);
    /* Photos now owns its own copy. A receipt is sufficient for later retries. */
    unlink(photo_path);
    puts("imported");
    fflush(stdout);
    _exit(0);
}
/* 4.0 on: ALAssetsLibrary's completion blocks, as global block literals; it calls them on the main run loop. */
struct block_descriptor { unsigned long reserved, size; };
struct block { void *isa; int flags, reserved; void *invoke; const struct block_descriptor *descriptor; };
static struct block global_block(void *invoke) {
    static const struct block_descriptor descriptor = {0, sizeof(struct block)};
    struct block b = {dlsym(RTLD_DEFAULT,"_NSConcreteGlobalBlock"), 1<<28, 0, invoke, &descriptor};
    if (!b.isa) fail("cannot create photo callback");
    return b;
}
static void written(struct block *b, ID url, ID error) {
    (void)b;
    if (error) {
        const char *reason = utf8(m0(error,"localizedDescription"));
        fail(reason ? reason : "Photos did not confirm the save; outcome may be unknown");
    }
    const char *identity = url ? utf8(m0(url,"absoluteString")) : NULL;
    if (!asset_url(identity)) fail("Photos returned no valid asset identity; outcome may be unknown");
    snprintf(saved_path,sizeof(saved_path),"%s",identity);
    receipt(0);
    unlink(photo_path);
    puts("imported");
    fflush(stdout);
    _exit(0);
}
static int lookup;  /* 0 pending, 1 the asset exists, 2 deleted, 3 the library refused the lookup */
static void looked_up(struct block *b, ID asset) { (void)b; lookup = asset ? 1 : 2; }
static void lookup_failed(struct block *b, ID error) { (void)b; (void)error; lookup = 3; }
static void run_until(int *flag, double seconds) {
    ID loop = m0(getclass("NSRunLoop"),"currentRunLoop");
    for (int i = 0; !*flag && i < seconds * 4; ++i)
        m1(loop,"runUntilDate:",CALL(ID,(ID,ID,double))(getclass("NSDate"),selector("dateWithTimeIntervalSinceNow:"),0.25));
}
__attribute__((naked)) void _start(void) {
    __asm__ volatile("ldr r0, [sp]\n\tadd r1, sp, #4\n\tb _main");
}
int main(int argc, char **argv) {
    if (argc < 2 || argc > 3 || !component(argv[1])) fail("usage: itphoto staging-id [file]");
    if (getuid() == 0 && (setgid(501) || setuid(501))) fail("cannot become mobile");
    if (getuid() != 501) fail("must run as root or mobile");
    setenv("HOME","/var/mobile",1);
    if (argc == 3) stage(argv[2],ROOT,argv[1],"image.jpg");
    char folder[224];
    snprintf(folder,sizeof(folder),ROOT "/%s",argv[1]);
    directory(ROOT);
    directory(folder);
    snprintf(photo_path,sizeof(photo_path),"%s/image.jpg",folder);
    snprintf(receipt_path,sizeof(receipt_path),"%s/.photo-receipt",folder);
    int lock = open(ROOT "/.photo-import.lock",O_RDWR|O_CREAT|O_NOFOLLOW,0600);
    if (lock < 0 || flock(lock,LOCK_EX|LOCK_NB)) fail("another photo import is running");
    int fd = open(receipt_path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if (fd >= 0) {
        char state[272];
        struct stat st;
        if (fstat(fd,&st) || !S_ISREG(st.st_mode)) fail("invalid import receipt");
        ssize_t count = read(fd,state,sizeof(state));
        close(fd);
        if (count == 5 && !memcmp(state,"done\n",5)) complete(); /* Legacy receipt: no asset identity. */
        if (count <= 6 || count >= (ssize_t)sizeof(state) || memcmp(state,"done\n",5) || state[count-1]!='\n')
            fail("previous photo import has an uncertain outcome; inspect Saved Photos before importing again");
        state[count-1] = 0;
        if (strlen(state+5) != (size_t)count-6 || !(asset_path(state+5) || asset_url(state+5)))
            fail("invalid saved photo identity");
        /* An asset URL is checked through the library once it is loaded, below. */
        if (asset_url(state+5)) snprintf(saved_path,sizeof(saved_path),"%s",state+5);
        else {
            if (asset_exists(state+5)) complete();
            /* Only a confirmed completed import whose original is gone may replay. */
            if (unlink(receipt_path)) fail("cannot replace deleted photo receipt");
        }
    }
    else if (errno != ENOENT) fail("cannot read import receipt");
    /* A recorded asset may be in the library with its staged copy gone: the photo is checked after the lookup. */
    if (!*saved_path) staged_photo();

    void *objc = dlopen("/usr/lib/libobjc.A.dylib",RTLD_NOW);
    if (!objc) fail("cannot load Objective-C runtime");
    getclass = dlsym(objc,"objc_getClass");
    selector = dlsym(objc,"sel_registerName");
    send = dlsym(objc,"objc_msgSend");
    ID (*allocate)(ID,const char *,unsigned) = dlsym(objc,"objc_allocateClassPair");
    void (*register_class)(ID) = dlsym(objc,"objc_registerClassPair");
    int (*add_method)(ID,ID,void *,const char *) = dlsym(objc,"class_addMethod");
    if (!getclass || !selector || !send || !allocate || !register_class || !add_method ||
        !dlopen("/System/Library/Frameworks/Foundation.framework/Foundation",RTLD_NOW))
        fail("cannot load Foundation");
    m0(m0(getclass("NSAutoreleasePool"),"alloc"),"init");
    if (!dlopen("/System/Library/Frameworks/UIKit.framework/UIKit",RTLD_NOW))
        fail("cannot load the native photo-saving API");
    /* 4.0 on: the public save, whose completion names the new asset, and its lookup for a recorded one. */
    ID assets = dlopen("/System/Library/Frameworks/AssetsLibrary.framework/AssetsLibrary",RTLD_NOW)
        ? getclass("ALAssetsLibrary") : NULL;
    if (assets) {
        ID library = m0(m0(assets,"alloc"),"init");
        if (!library) fail("cannot open the photo library");
        if (*saved_path) {
            struct block found = global_block(looked_up), refused = global_block(lookup_failed);
            ID url = m1(getclass("NSURL"),"URLWithString:",string(saved_path));
            CALL(void,(ID,ID,ID,void *,void *))(library,selector("assetForURL:resultBlock:failureBlock:"),url,&found,&refused);
            run_until(&lookup,20);
            if (lookup == 1) complete();
            if (lookup != 2) fail("cannot inspect the saved photo; inspect Saved Photos before importing again");
            if (unlink(receipt_path)) fail("cannot replace deleted photo receipt");
            staged_photo();
        }
        ID jpeg = m1(getclass("NSData"),"dataWithContentsOfFile:",string(photo_path));
        if (!jpeg) fail("cannot read staged photo");
        /* 4.1 on saves the JPEG's own bytes; 4.0 only a decoded image (the JPEG is upright: orientation 0, Up). */
        const char *data_save = "writeImageDataToSavedPhotosAlbum:metadata:completionBlock:";
        void *cg = NULL;
        if (!CALL(int,(ID,ID,ID))(library,selector("respondsToSelector:"),selector(data_save))) {
            ID image = m1(getclass("UIImage"),"imageWithContentsOfFile:",string(photo_path));
            if (!image || !(cg = (void *)m0(image,"CGImage"))) fail("UIKit could not decode the photo");
        }
        receipt(1);  /* After input preparation, before submitting the mutation. */
        struct block done = global_block(written);
        if (!cg) CALL(void,(ID,ID,ID,ID,void *))(library,selector(data_save),jpeg,NULL,&done);
        else CALL(void,(ID,ID,void *,int,void *))(library,selector("writeImageToSavedPhotosAlbum:orientation:completionBlock:"),
                                                  cg,0,&done);
        int never = 0;
        run_until(&never,40);
        fail("photo save timed out; inspect Saved Photos before importing again");
    }
    if (*saved_path) fail("invalid saved photo identity");
    if (!dlopen("/System/Library/PrivateFrameworks/PhotoLibrary.framework/PhotoLibrary",RTLD_NOW))
        fail("cannot load the native photo-saving API");
    ID album = m0(getclass("PLCameraAlbum"),"sharedInstance");
    /* The camera's save with the saved path as context: 3.1's, or 3.2's with a zoom factor
     * (the same call otherwise). Later firmware saves through PLAssetsSaver instead. */
    const char *save = "addImage:withPreview:exifProperties:date:jpegData:notifyingTargetWithPath:selector:";
    const char *zoomed = "addCapturedImage:withPreview:zoomFactor:exifProperties:date:jpegData:notifyingTargetWithPath:selector:";
    int zoom = 0;
    if (album && !CALL(int,(ID,ID,ID))(album,selector("respondsToSelector:"),selector(save)))
        zoom = CALL(int,(ID,ID,ID))(album,selector("respondsToSelector:"),selector(zoomed));
    if (!album || (!zoom && !CALL(int,(ID,ID,ID))(album,selector("respondsToSelector:"),selector(save))))
        fail("unsupported firmware: no native photo identity API");
    ID cls = allocate(getclass("NSObject"),"LTPhotoSaver",0);
    if (!cls || !add_method(cls,selector("image:didFinishSavingWithError:contextInfo:"),saved,"v@:@@^v"))
        fail("cannot create photo callback");
    register_class(cls);
    ID target = m0(m0(cls,"alloc"),"init");
    ID image = m1(getclass("UIImage"),"imageWithContentsOfFile:",string(photo_path));
    if (!target || !image) fail("UIKit could not decode the photo");
    ID jpeg = m1(getclass("NSData"),"dataWithContentsOfFile:",string(photo_path));
    if (!jpeg) fail("cannot read staged photo");
    receipt(1);  /* After input preparation, before submitting the mutation. */
    /* 7E18 retains the saved full-size path and passes it as contextInfo. */
    ID callback = selector("image:didFinishSavingWithError:contextInfo:");
    if (zoom ? !CALL(int,(ID,ID,ID,ID,float,ID,ID,ID,ID,ID))(album,selector(zoomed),image,NULL,1.0f,NULL,NULL,jpeg,target,callback)
             : !CALL(int,(ID,ID,ID,ID,ID,ID,ID,ID,ID))(album,selector(save),image,NULL,NULL,NULL,jpeg,target,callback))
        fail("Photos declined the save; outcome may be unknown");
    ID deadline = CALL(ID,(ID,ID,double))(getclass("NSDate"),selector("dateWithTimeIntervalSinceNow:"),40.0);
    m1(m0(getclass("NSRunLoop"),"currentRunLoop"),"runUntilDate:",deadline);
    fail("photo save timed out; inspect Saved Photos before importing again");
    return 1;
}
