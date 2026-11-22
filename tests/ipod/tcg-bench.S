@ The loops of tests/ipod/tcg-bench.sh: a bare-metal program for the ARM1176 and Cortex-A8 boards (and the iPhone 5),
@ entered at its first word in SVC mode with the MMU off (RAM at RAM, -DRAM=; the program's own address is wherever
@ the board puts it). It runs the loop LOOP (-DLOOP=) N times (-DN=), as ARM code or, with -DTHUMB=1, as Thumb-2,
@ and exits through semihosting with status 0 if the loop counted N, 1 if not; LOOP 0 exits at once (the boot's cost).
@   1  calls and returns across pages with push/pop    9 instructions an iteration  (the design study's BENCH 1)
@   2  an ldm/stm copy, 16 pairs of 8 registers       37
@   3  a pointer chase over 60 nodes in 2 pages       11
@   4  pure ALU, shifted operands, no memory          17
@   5  indirect calls through a table of 8 functions  8, each function on its own page
        .syntax unified
        .text
        .arm
        .equ BUF, RAM + 0x200000
        .equ STACK, RAM + 0x300000

_start:
        b       .Lstart
        .rept 7
        b       .
        .endr
.Lstart:
        cpsid   aif
        ldr     sp, =STACK
.if LOOP
        ldr     r0, =bench
        blx     r0
        ldr     r1, =N
        cmp     r0, r1
        movne   r0, #1
        moveq   r0, #0
.else
        mov     r0, #0
.endif
        ldr     r2, =0x20026                @ ADP_Stopped_ApplicationExit, then the status
        mov     r3, r0
        stmdb   sp!, {r2, r3}
        mov     r1, sp
        mov     r0, #0x20                   @ SYS_EXIT_EXTENDED
        svc     0x123456
        b       .
        .ltorg

.if THUMB
        .thumb
.endif
        .macro BENCH
.if THUMB
        .thumb_func
.endif
bench:
        .endm
        .macro FN name                      @ a function on a page of its own
        .balign 4096
.if THUMB
        .thumb_func
.endif
\name:
        .endm

.if LOOP == 1
        BENCH
        push    {r4-r11, lr}
        ldr     r4, =N
        mov     r0, #0
1:      bl      f1
        subs    r4, r4, #1
        bne     1b
        pop     {r4-r11, pc}
        .ltorg
        FN f1
        push    {r4, r5, lr}
        bl      f2
        pop     {r4, r5, pc}
        FN f2
        push    {r4, lr}
        add     r0, r0, #1
        pop     {r4, pc}
.endif

.if LOOP == 2
        BENCH
        push    {r4-r11, lr}
        ldr     r4, =N
        mov     r0, #0
        ldr     r10, =BUF
        ldr     r11, =BUF + 0x1800
1:      mov     r5, r10
        mov     r6, r11
        .rept 16
        ldmia   r5!, {r1-r3, r7-r9, r12, lr}
        stmia   r6!, {r1-r3, r7-r9, r12, lr}
        .endr
        add     r0, r0, #1
        subs    r4, r4, #1
        bne     1b
        pop     {r4-r11, pc}
        .ltorg
.endif

.if LOOP == 3
        BENCH
        push    {r4-r11, lr}
        ldr     r10, =BUF
        mov     r1, r10                     @ 60 nodes 132 bytes apart, each pointing at the next, the last at the first
        mov     r2, #59
2:      add     r3, r1, #132
        str     r3, [r1]
        mov     r1, r3
        subs    r2, r2, #1
        bne     2b
        str     r10, [r1]
        ldr     r4, =N
        mov     r0, #0
        mov     r5, r10
1:      .rept 8
        ldr     r5, [r5]
        .endr
        add     r0, r0, #1
        subs    r4, r4, #1
        bne     1b
        pop     {r4-r11, pc}
        .ltorg
.endif

.if LOOP == 4
        BENCH
        push    {r4-r11, lr}
        ldr     r4, =N
        mov     r0, #0
        mov     r1, #1
        mov     r2, #3
        mov     r3, #5
1:      add     r1, r1, r2
        eor     r2, r2, r1, ror #5
        orr     r3, r3, r2, lsl #3
        and     r5, r3, r1
        sub     r6, r5, r2
        add     r7, r6, r3
        eor     r1, r1, r7
        add     r2, r2, #7
        bic     r3, r3, r6
        orr     r5, r5, r1, lsr #2
        sub     r6, r6, r5
        eor     r7, r7, r3
        add     r1, r1, r5
        mvn     r3, r3
        add     r0, r0, #1
        subs    r4, r4, #1
        bne     1b
        pop     {r4-r11, pc}
        .ltorg
.endif

.if LOOP == 5
        BENCH
        push    {r4-r11, lr}
        ldr     r4, =N
        mov     r0, #0
        ldr     r5, =table
        mov     r6, #0
1:      and     r2, r6, #7
        ldr     r1, [r5, r2, lsl #2]
        blx     r1
        add     r6, r6, #1
        subs    r4, r4, #1
        bne     1b
        pop     {r4-r11, pc}
        .ltorg
        .balign 4
table:  .word   g0, g1, g2, g3, g4, g5, g6, g7
        .irp n, 0, 1, 2, 3, 4, 5, 6, 7
        FN g\n
        add     r0, r0, #1
        bx      lr
        .endr
.endif
