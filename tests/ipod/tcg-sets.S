@ Checks for tests/ipod/tcg-sets-test.sh: a page of code that is replaced, changed and put back, while a set of blocks
@ recorded for it is given (accel/tcg/tb-trace.c). Run as the iPod's bootrom (at 0, SVC mode, MMU off). One character
@ per check on the semihosting console: its letter in lowercase if it passed, uppercase if not; then 'E'. With RECORD
@ it also calls the page's other function, and goes on for ever. With IDLE it only puts the page there and sleeps.
        .syntax unified
        .arch armv6k
        .arm
        .text
        .equ PAGE, RAM + 0x10000
_start:
        b       .Lreset
        .fill   7, 4, 0xeafffffe
.Lreset:
        ldr     sp, =RAM + 0x8000
#ifdef IDLE
        ldr     r0, =0x1000
        bl      .Lcopy
        mov     r0, #'i'
        bl      .Lputc
1:      mov     r0, #0
        mcr     p15, 0, r0, c7, c0, 4   @ wait for an interrupt
        b       1b
#endif
        ldr     r0, =0x1000             @ the first page
        mov     r1, #1
        mov     r2, #'a'
        bl      .Lcopy_call
        ldr     r0, =0x2000             @ another in its place
        mov     r1, #2
        mov     r2, #'b'
        bl      .Lcopy_call
        ldr     r4, =PAGE               @ one instruction of it changed
        ldr     r0, =0xe3a00003         @ mov r0, #3
        str     r0, [r4]
        bl      .Lflush
        blx     r4
        mov     r1, #3
        mov     r2, #'c'
        bl      .Lcheck
        ldr     r0, =0x1000             @ and the first again
        mov     r1, #1
        mov     r2, #'d'
        bl      .Lcopy_call
#ifdef RECORD
        ldr     r4, =PAGE + 0x100
        blx     r4
        b       .
#endif
        mov     r0, #'E'
        bl      .Lputc
        mov     r0, #0x18               @ SYS_EXIT
        ldr     r1, =0x20026
        svc     #0x123456
        b       .

@ copies the page at r0 to PAGE and calls it: r1 = what it should return, r2 = the check's letter
.Lcopy_call:
        push    {r1, r2, lr}
        bl      .Lcopy
        ldr     r4, =PAGE
        blx     r4
        pop     {r1, r2, lr}
        b       .Lcheck
@ the page at r0 to PAGE
.Lcopy:
        ldr     r4, =PAGE
        mov     r3, #0x1000
1:      ldr     r1, [r0], #4
        str     r1, [r4], #4
        subs    r3, r3, #4
        bne     1b
        b       .Lflush
@ r0 = got, r1 = expected, r2 = the check's letter
.Lcheck:
        cmp     r0, r1
        mov     r0, r2
        subne   r0, r0, #0x20
@ r0 = character, to the semihosting console (SYS_WRITEC)
.Lputc:
        push    {r0, lr}
        mov     r1, sp
        mov     r0, #3
        svc     #0x123456
        pop     {r0, pc}
.Lflush:
        mov     r3, #0
        mcr     p15, 0, r3, c7, c5, 0
        bx      lr
        .ltorg

@ the pages; the test fills the rest of each with noise
        .macro  page value
        mov     r0, #\value
        adr     r3, 2f + 1
        bx      r3
        .thumb
2:      bx      lr
        .arm
        .balign 0x100
        mov     r0, #0x55
        bx      lr
        .endm
        .org    0x1000
        page    1
        .org    0x2000
        page    2
