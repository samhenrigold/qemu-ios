@ Checks for tests/ipod/tcg-spin-test.sh: the two loops iPhone OS 3's kernel spins in when it goes idle, which the
@ wasm build translates as what they leave behind (skip_idle_spin in target/arm/tcg/translate.c). Run as the bootrom
@ (at 0, SVC mode, MMU off). One character per check on the semihosting console: its letter in lowercase if it
@ passed, uppercase if not; then 'E', and it exits.
        .syntax unified
        .arch armv6k
        .arm
        .text
_start:
        b       .Lreset
        b       .Lund
        bx      lr                      @ svc: stay in SVC
.Lund:
        add     r7, r7, #1
        movs    pc, lr
.Lreset:
        ldr     sp, =RAM + 0x8000
        msr     cpsr_f, #0xf0000000
        mov     r0, #0
1:      mcr     p15, 0, r0, c7, c10, 2
        add     r0, r0, #0x20
        tst     r0, #0x1000
        beq     1b
        mrs     r4, cpsr
        mov     r1, #0x1000
        mov     r2, #'a'
        bl      .Lcheck
        and     r0, r4, #0xf0000000
        mov     r1, #0x10000000         @ N, Z and C clear, V as it was
        mov     r2, #'b'
        bl      .Lcheck

        mov     r5, #0                  @ all four ways: the loop is entered again with bits 30 and 31 of r0 set
        mov     r0, #0
2:      add     r5, r5, #1
1:      mcr     p15, 0, r0, c7, c10, 2
        add     r0, r0, #0x20
        tst     r0, #0x1000
        beq     1b
        bic     r0, r0, #0x1000
        adds    r0, r0, #0x40000000
        bcc     2b
        orr     r0, r0, r5
        mov     r1, #4
        mov     r2, #'c'
        bl      .Lcheck

        mov     r0, #7                  @ not a multiple of 32
1:      mcr     p15, 0, r0, c7, c10, 2
        add     r0, r0, #0x20
        tst     r0, #0x1000
        beq     1b
        ldr     r1, =0x1007
        mov     r2, #'f'
        bl      .Lcheck
        ldr     r0, =0x1003             @ the last round: the bit is set already
1:      mcr     p15, 0, r0, c7, c10, 2
        add     r0, r0, #0x20
        tst     r0, #0x1000
        beq     1b
        ldr     r1, =0x1023
        mov     r2, #'g'
        bl      .Lcheck

        msr     cpsr_f, #0x90000000
        mov     r3, #5
1:      subs    r3, r3, #1
        bne     1b
        mov     r0, r0                  @ what the kernel has there: its nop, twice, and a branch over two
        mov     r0, r0
        b       2f
        mov     r0, r0
        mov     r0, r0
2:      mrs     r4, cpsr
        mov     r0, r3
        mov     r1, #0
        mov     r2, #'d'
        bl      .Lcheck
        and     r0, r4, #0xf0000000
        mov     r1, #0x60000000         @ Z and C
        mov     r2, #'e'
        bl      .Lcheck

        mov     r7, #0
        mov     r0, #0
        cps     #0x10                   @ User mode: each of the 128 is undefined
1:      mcr     p15, 0, r0, c7, c10, 2
        add     r0, r0, #0x20
        tst     r0, #0x1000
        beq     1b
        svc     #0
        mov     r0, r7
        mov     r1, #128
        mov     r2, #'h'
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
