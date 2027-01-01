/*
 * it_seal -- one clean shutdown for a freshly built NAND store, then gone.
 *
 * A store fresh from ipad1_nand.py has no YAFTL context ("CXT is not valid .
 * Performing full NAND R/O restore", ~13 s on every boot). The FTL writes one
 * when the kernel halts cleanly. So FirmwareKit installs this job for the one
 * sealing boot: it lets the boot settle, deletes itself, and asks launchd to halt,
 * as SpringBoard's power-off slider does (docs/research/userland-boot.md). Not
 * reboot(2): the kernel then SIGTERMs launchd first, whose own shutdown ends in
 * reboot(RB_AUTOBOOT), and on iPhone OS 3 the second call skips the sync and the
 * unmount the first is still waiting to do. Which one won was a race: a configd
 * slow to exit holds the first up to 30 s, launchd gives up on it after 20.
 * 7.x keeps its root read-only, so the job cannot delete itself there; a marker
 * on the data volume makes the seal happen once all the same, and every later boot's
 * run ends at once. It ends through _exit: the entry is main itself, with no crt1 to
 * return to (contrib/armv6-toolchain/README.md), and a main that returned jumped into
 * whatever dyld last called, which 7.x's dyld reported as a stack buffer overrun.
 */

extern unsigned int sleep(unsigned int);
extern int unlink(const char *);
extern int open(const char *, int, ...);
extern void sync(void);
extern int reboot2(int, const char *);
extern long write(int, const void *, unsigned long);
extern void _exit(int);

#define RB_HALT 0x08
#define O_WRONLY 0x0001
#define O_CREAT 0x0200
#define O_EXCL 0x0800

int main(void)
{
    static const char msg[] = "it_seal: halting to seal the NAND store\n";

    sleep(40);                      /* launchd's jobs up, SpringBoard settled */
    if (unlink("/System/Library/LaunchDaemons/com.qemu.it-seal.plist") != 0 &&
        open("/private/var/.it_sealed", O_WRONLY | O_CREAT | O_EXCL, 0644) < 0)
        _exit(0);                   /* read-only root, already sealed */
    unlink("/usr/local/bin/it_seal");
    sync();
    write(2, msg, sizeof(msg) - 1);
    _exit(reboot2(RB_HALT, 0) != 0);
}
