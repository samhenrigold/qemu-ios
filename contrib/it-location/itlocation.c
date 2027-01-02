/*
 * itlocation LAT LON | off: locationd's simulated location, as Xcode's Simulate Location sets it
 * (CoreLocation's CLSimulationManager, in 5.0 and later; the Developer Disk Image's simulatelocation
 * service calls the same). Every client of CoreLocation then gets that place once a second, on a device
 * with a GPS receiver or none, until `off` or until locationd restarts. locationd takes it only from a
 * process entitled com.apple.locationd.simulation (itlocation.entitlements). Prints "set" or "off" and
 * exits 0. The app uploads it and runs it through the guest agent's spawn. Built by build.sh.
 */
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern void _exit(int);
extern double strtod(const char *, char **);
extern int printf(const char *, ...);
extern int fflush(void *);

__attribute__((naked)) void _start(void) { __asm__ volatile("ldr r0,[sp]\n\tadd r1,sp,#4\n\tb _main"); }

typedef void *id;
typedef void *SEL;

static void finish(const char *said, int status)
{
    printf("%s\n", said);
    fflush(0);
    _exit(status);
}

int main(int argc, char **argv)
{
    double place[2];
    void *objc = dlopen("/usr/lib/libobjc.A.dylib", 2);
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);

    for (int i = 0; argc == 3 && i < 2; i++) {
        char *end;
        place[i] = strtod(argv[i + 1], &end);
        if (end == argv[i + 1] || *end || !(place[i] >= -180 && place[i] <= 180)) argc = 0;
    }
    if (argc != 3 && !(argc == 2 && argv[1][0] == 'o')) finish("usage: itlocation LAT LON | off", 2);
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 2);
    dlopen("/System/Library/Frameworks/CoreLocation.framework/CoreLocation", 2);
    id (*cls)(const char *) = dlsym(objc, "objc_getClass");
    SEL (*sel)(const char *) = dlsym(objc, "sel_registerName");
    id (*msg)(id, SEL, ...) = dlsym(objc, "objc_msgSend");
    void (*run_for)(void *, double, int) = dlsym(cf, "CFRunLoopRunInMode");
    void **default_mode = dlsym(cf, "kCFRunLoopDefaultMode");

    msg(msg(cls("NSAutoreleasePool"), sel("alloc")), sel("init"));
    id manager = msg(msg(cls("CLSimulationManager"), sel("alloc")), sel("init"));
    if (!manager) finish("no CLSimulationManager before iOS 5", 1);
    msg(manager, sel("clearSimulatedLocations"));
    if (argc == 2) {
        msg(manager, sel("stopLocationSimulation"));
    } else {
        id location = ((id (*)(id, SEL, double, double))msg)(
            msg(cls("CLLocation"), sel("alloc")), sel("initWithLatitude:longitude:"), place[0], place[1]);
        msg(manager, sel("setLocationRepeatBehavior:"), 1);   /* the last one again, a second apart */
        msg(manager, sel("appendSimulatedLocation:"), location);
        msg(manager, sel("flush"));
        msg(manager, sel("startLocationSimulation"));
    }
    run_for(*default_mode, 1, 0);   /* the messages go out */
    finish(argc == 2 ? "off" : "set", 0);
}
