@ Checks for tests/ipod/tcg-yield-test.sh: a thread that yields over and over, as games that wait for their next frame
@ do. The wasm build sleeps a little at some of those traps (rest_in_yield_loop in target/arm/tcg/op_helper.c). Run as the
@ bootrom (at 0, SVC mode, MMU off), with no interrupt. One character per check on the
@ semihosting console: its letter in lowercase if it passed, uppercase if not; then 'E', and it exits.
        .syntax unified
        .arch armv6k
        .arm
        .text
_start:
        b       .Lreset
        b       .
        b       .Lsvc
        b       .
        b       .
        b       .
        b       .
        b       .
@ counts the traps in r7, sums their return addresses' distance from r8 in r9; r12 = 0 ends User mode
.Lsvc:
        cmp     r12, #0
        bxeq    lr
        add     r7, r7, #1
        sub     r10, lr, r8
        add     r9, r9, r10
        movs    pc, lr
.Lreset:
        ldr     sp, =RAM + 0x8000

        mov     r7, #0
        mov     r9, #0
        adr     r8, 1f
        mov     r5, #100
        mov     r6, #58 ^ 2
        cps     #0x10
        mvn     r12, #58                @ -59, swtch_pri
0:      svc     #0x80
1:      eor     r12, r12, r6            @ to -3, mach_absolute_time, and back
        subs    r5, r5, #1
        bne     0b
        mov     r12, #0
        svc     #0x80
        mov     r0, r7
        mov     r1, #100
        mov     r2, #'a'
        bl      .Lcheck
        mov     r0, r9
        mov     r1, #0
        mov     r2, #'b'
        bl      .Lcheck

        mov     r7, #0
        mov     r9, #0
        adr     r8, .Lafter
        mov     r5, #100
        adr     r4, .Lthumb + 1
        cps     #0x10
        mvn     r12, #58
        bx      r4
        .thumb
.Lthumb:
        svc     #0x80
.Lafter:
        subs    r5, r5, #1
        bne     .Lthumb
        nop                             @ bx pc on a word boundary
        bx      pc
        nop
        .arm
        mov     r12, #0
        svc     #0x80
        mov     r0, r7
        mov     r1, #100
        mov     r2, #'c'
        bl      .Lcheck
        mov     r0, r9
        mov     r1, #0
        mov     r2, #'d'
        bl      .Lcheck

        mov     r0, #'E'
        bl      .Lputc
        mov     r0, #0x18               @ SYS_EXIT
        ldr     r1, =0x20026
        svc     #0x123456
        b       .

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
        .ltorg
