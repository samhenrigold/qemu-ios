/* it_empty MB [KEEP]: fills memory with zeros until it holds MB of it or KEEP MB (4) are left, gives it back and removes its
 * own file. A saved state has nothing of a page of zeros, and the old bytes in free memory are a third of one: with MB a
 * little under the "free" it prints, they go and the iPod stays as warm as it is. With more the kernel drops its file caches
 * too. save-app.py runs it last: an app opened after it leaves old bytes again. No CRT: contrib/armv6-toolchain/README.md. */
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#ifndef ARMV6_LEGACY_H  /* for 1.x, LEGACY_LINK=1, crt1old.c has one */
__attribute__((naked)) void _start(void)
{
    __asm__ volatile("ldr r0, [sp]\n\tadd r1, sp, #4\n\tb _main");
}
#endif

static unsigned left(const char *when, unsigned held)
{
    vm_statistics_data_t s;
    mach_msg_type_number_t n = HOST_VM_INFO_COUNT;

    if (host_statistics(mach_host_self(), HOST_VM_INFO, (host_info_t)&s, &n)) _exit(3);
    if (when) {
        printf("%s: free %u, inactive %u, active %u, wired %u MB, holding %u\n", when, s.free_count >> 8,
               s.inactive_count >> 8, s.active_count >> 8, s.wire_count >> 8, held);
        fflush(stdout);
    }
    return (s.free_count + s.inactive_count) >> 8;
}

int main(int argc, char **argv)
{
    unsigned most = argc > 1 ? atoi(argv[1]) : 0, keep = argc > 2 ? atoi(argv[2]) : 4, held = 0;

    unlink(argv[0]);
    left("before", 0);
    while (held < most && left(NULL, held) > keep) {
        vm_address_t at = 0;
        if (vm_allocate(mach_task_self(), &at, 1 << 20, VM_FLAGS_ANYWHERE)) break;
        for (unsigned i = 0; i < 1 << 20; i += 4096) *(volatile int *)(at + i) = 0;
        held++;
        usleep(2000);   /* the pager writes and drops meanwhile */
    }
    left("full", held);
    _exit(0);
}
