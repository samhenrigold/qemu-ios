/* it_play FILE LOOPS [SECONDS]: plays a sound file in the guest through AVAudioPlayer, in the background, starting after
 * SECONDS (audio.py). LOOPS as numberOfLoops: 0 plays once, -1 until killed. No CRT: contrib/armv6-toolchain/README.md. */
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef void *ID;

__attribute__((naked)) void _start(void)
{
    __asm__ volatile("ldr r0, [sp]\n\tadd r1, sp, #4\n\tb _main");
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        _exit(2);
    }
    if (fork()) {
        _exit(0);
    }
    setsid();
    int log = open("/var/log/it_play.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    dup2(log, 1);
    dup2(log, 2);

    void *objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_NOW);
    dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_NOW);
    dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_NOW);
    ID (*cls)(const char *) = dlsym(objc, "objc_getClass"), (*sel)(const char *) = dlsym(objc, "sel_registerName");
    void *send = dlsym(objc, "objc_msgSend");
#define SEND(ret, types, ...) ((ret (*) types)send)(__VA_ARGS__)
    ID pool = SEND(ID, (ID, ID), cls("NSAutoreleasePool"), sel("alloc")), error = NULL;
    SEND(ID, (ID, ID), pool, sel("init"));
    ID path = SEND(ID, (ID, ID, const char *), cls("NSString"), sel("stringWithUTF8String:"), argv[1]);
    ID url = SEND(ID, (ID, ID, ID), cls("NSURL"), sel("fileURLWithPath:"), path);
    ID player = SEND(ID, (ID, ID), cls("AVAudioPlayer"), sel("alloc"));
    player = SEND(ID, (ID, ID, ID, ID *), player, sel("initWithContentsOfURL:error:"), url, &error);
    if (!player) {
        ID what = SEND(ID, (ID, ID), error, sel("description"));
        fprintf(stderr, "it_play: %s\n", SEND(const char *, (ID, ID), what, sel("UTF8String")));
        _exit(1);
    }
    SEND(void, (ID, ID, int), player, sel("setNumberOfLoops:"), atoi(argv[2]));
    fprintf(stderr, "it_play: prepared %d\n", SEND(signed char, (ID, ID), player, sel("prepareToPlay")));
    if (argc > 3) {
        sleep(atoi(argv[3]));
    }
    fprintf(stderr, "it_play: playing %d\n", SEND(signed char, (ID, ID), player, sel("play")));
    ID loop = SEND(ID, (ID, ID), cls("NSRunLoop"), sel("currentRunLoop"));
    SEND(void, (ID, ID), loop, sel("run"));
    while (SEND(signed char, (ID, ID), player, sel("isPlaying"))) {
        sleep(1);
    }
    fprintf(stderr, "it_play: done\n");
    _exit(0);
}
