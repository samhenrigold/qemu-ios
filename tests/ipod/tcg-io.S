@ Checks for tests/ipod/tcg-io-test.sh: a bare-metal program run as the iPod touch 2G's bootrom (at 0, SVC mode, MMU
@ off; RAM at RAM, -DRAM=) whose device accesses sit in the middle of a block. It copies itself to RAM, primes the TLB
@ with the boot ROM's page at 0x8000, then in one block writes CLOCK1 CONFIG3 to show DRAM at 0 and back, and loads
@ and stores at 0x8000 between the writes. One character per check on the semihosting console: its letter in
@ lowercase if it passed, uppercase if not; then 'E', and it exits.
        .syntax unified
        .arch armv6k
        .arm
        .text
        .equ CONFIG3, 0x3e00000c        @ CLOCK1 CONFIG3: 1 shows DRAM's first 128 KiB at 0, 3 the boot ROM
        .equ P, 0x8000                  @ a page in that window
        .equ RUN, RAM + 0x100000        @ where the program runs, outside the window
        .equ ROM_W, 0x11111111
        .equ DRAM_W, 0x22222222
        .equ ST_W, 0x33333333

_start:
        ldr     sp, =RAM + 0x200000
        mov     r0, #0
        ldr     r1, =RUN
        ldr     r2, =.Lend - _start
1:      ldr     r3, [r0], #4
        str     r3, [r1], #4
        subs    r2, r2, #4
        bne     1b
        ldr     r0, =RUN + .Lram - _start
        bx      r0

.Lram:
        mov     r10, #0
        mov     r0, #P
        ldr     r1, =ROM_W
        mov     r2, #0
        str     r1, [r0]                @ the ROM's words (it is RAM-backed): ROM_W, 0
        str     r2, [r0, #4]
        ldr     r3, =RAM + P
        ldr     r1, =DRAM_W
        str     r1, [r3]                @ DRAM's: DRAM_W, 0
        str     r2, [r3, #4]
        ldr     r5, =CONFIG3
        ldr     r6, =ST_W
        mov     r7, #1
        mov     r8, #3
        ldr     r1, [r0]                @ the TLB now maps P to the ROM
        b       2f
        .balign 64
@ one block: nothing here branches, and nothing but the stores to CONFIG3 and the load from it is a device
2:      str     r7, [r5]                @ DRAM at 0
        ldr     r9, [r5]                @ a device read mid-block
        ldr     r1, [r0]                @ DRAM_W, unless the TLB still maps the ROM
        str     r6, [r0, #4]            @ to DRAM's P + 4
        str     r8, [r5]                @ the ROM at 0
        ldr     r2, [r0]                @ ROM_W
        ldr     r4, [r0, #4]            @ 0: the store went to DRAM
        b       3f
3:      ldr     r3, =RAM + P
        ldr     r3, [r3, #4]            @ ST_W

        push    {r1, r2, r3, r4}
        mov     r0, r9
        mov     r1, #1
        mov     r2, #'a'
        bl      .Lcheck
        pop     {r0}
        ldr     r1, =DRAM_W
        mov     r2, #'b'
        bl      .Lcheck
        pop     {r0}
        ldr     r1, =ROM_W
        mov     r2, #'c'
        bl      .Lcheck
        pop     {r0}
        ldr     r1, =ST_W
        mov     r2, #'d'
        bl      .Lcheck
        pop     {r0}
        mov     r1, #0
        mov     r2, #'e'
        bl      .Lcheck

        mov     r0, #'E'
        bl      .Lputc
        mov     r0, #'\n'
        bl      .Lputc
        mov     r0, #0x18                   @ SYS_EXIT
        ldr     r1, =0x20026                @ ADP_Stopped_ApplicationExit
        svc     0x123456
        b       .

@ r0 = got, r1 = expected, r2 = the check's letter
.Lcheck:
        cmp     r0, r1
        subne   r2, r2, #0x20
        addne   r10, r10, #1
        mov     r0, r2
@ r0 = character, to the semihosting console (SYS_WRITEC)
.Lputc:
        push    {r0, r1, r2, r3, r12, lr}
        mov     r1, sp
        mov     r0, #3
        svc     0x123456
        pop     {r0, r1, r2, r3, r12, pc}

        .ltorg
        .balign 4
.Lend:
