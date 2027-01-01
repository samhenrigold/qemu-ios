@ Checks for tests/ipod/tcg-vfp-test.sh: VFP arithmetic, bit by bit. Each operation runs over every pair of a table of
@ edge values and over random ones, in nine FPSCR modes; each result and the FPSCR after it go into a hash, which must
@ be softfloat's. Run as the bootrom (at 0, SVC mode, MMU off). One character per operation on the semihosting
@ console: its letter in lowercase if the hash is right, uppercase if not; then 'E', and it exits. With -DDUMP it
@ prints the hashes instead, for the table at the end.
        .syntax unified
        .arch armv6k
        .fpu vfpv2
        .arm
        .text
        .equ RANDOM, 400
_start:
        ldr     sp, =RAM + 0x8000
        mrc     p15, 0, r0, c1, c0, 2
        orr     r0, r0, #0xf00000       @ CP10 and CP11 for everyone
        mcr     p15, 0, r0, c1, c0, 2
        mov     r0, #0
        mcr     p15, 0, r0, c7, c5, 4
        mov     r0, #0x40000000
        vmsr    fpexc, r0

        ldr     r4, =.Lops               @ r4: the operation, its two words
.Lop:
        ldr     r9, [r4]
        cmp     r9, #0
        beq     .Ldone
        mov     r7, #0                  @ r7: the hash
        ldr     r10, =0x2545f491        @ r10: the random state
        ldr     r8, =.Lmodes
.Lmode:
        ldr     r11, [r8], #4
        cmn     r11, #1
        beq     .Lop_done
        mov     r5, #0
1:      mov     r6, #0
2:      adr     r0, .Lvalues            @ pairs of the table: 64-bit values, whose high words are the singles'
        add     r1, r0, r5, lsl #3
        add     r2, r0, r6, lsl #3
        ldrd    r0, r1, [r1]
        ldrd    r2, r3, [r2]
        bl      .Lrun
        add     r6, r6, #1
        cmp     r6, #(.Lvalues_end - .Lvalues) / 8
        blo     2b
        add     r5, r5, #1
        cmp     r5, #(.Lvalues_end - .Lvalues) / 8
        blo     1b
        ldr     r5, =RANDOM
3:      bl      .Lrandom
        mov     r6, r10
        bl      .Lrandom
        mov     r1, r10
        bl      .Lrandom
        mov     r2, r10
        bl      .Lrandom
        mov     r3, r10
        mov     r0, r6
        tst     r5, #1                  @ every other pair has exponents near each other
        ldrne   r12, =0x38000000
        bicne   r1, r1, #0x78000000
        orrne   r1, r1, r12
        bicne   r3, r3, #0x78000000
        orrne   r3, r3, r12
        bl      .Lrun
        subs    r5, r5, #1
        bne     3b
        b       .Lmode
.Lop_done:
        ldr     r1, [r4, #4]
        mov     r0, r7
        sub     r2, r4, #0
        ldr     r3, =.Lops
        sub     r2, r2, r3
        mov     r2, r2, lsr #3
        add     r2, r2, #'a'
        bl      .Lcheck
        add     r4, r4, #8
        b       .Lop
.Ldone:
        mov     r0, #'E'
        bl      .Lputc
        mov     r0, #0x18               @ SYS_EXIT
        ldr     r1, =0x20026
        svc     #0x123456
        b       .

.Lrandom:
        eor     r10, r10, r10, lsl #13
        eor     r10, r10, r10, lsr #17
        eor     r10, r10, r10, lsl #5
        bx      lr

@ r0, r1 and r2, r3: two 64-bit values. The singles are their high words.
.Lrun:
        push    {lr}
        vmov    d0, r0, r1
        vmov    d1, r2, r3
        vmov    s4, r1
        vmov    s5, r3
        vmov    d3, r2, r1              @ what a multiply-add adds to
        vmov    s8, r2
        mov     r0, #0
        mov     r1, #0
        vmsr    fpscr, r11
        tst     r11, #0x10              @ with the inexact flag set, set softfloat's own too, which a write clears
        ldrne   r12, =0x3f800000
        vmovne  s10, r12
        ldrne   r12, =0x40400000
        vmovne  s11, r12
        vdivne.f32 s10, s10, s11
        blx     r9
        vmrs    r2, fpscr
        eor     r7, r0, r7, ror #27
        add     r7, r7, r7, lsl #3
        eor     r7, r1, r7, ror #25
        add     r7, r7, r7, lsl #5
        eor     r7, r2, r7, ror #23
        add     r7, r7, r7, lsl #1
        pop     {pc}

        .macro  single name, insn:vararg
\name:  \insn
        vmov    r0, s6
        bx      lr
        .endm
        .macro  double name, insn:vararg
\name:  \insn
        vmov    r0, r1, d6
        bx      lr
        .endm
        single  .Ladds, vadd.f32 s6, s4, s5
        single  .Lsubs, vsub.f32 s6, s4, s5
        single  .Lmuls, vmul.f32 s6, s4, s5
        single  .Ldivs, vdiv.f32 s6, s4, s5
        single  .Lsqrts, vsqrt.f32 s6, s4
        single  .Lsitos, vcvt.f32.s32 s6, s4
        single  .Luitos, vcvt.f32.u32 s6, s4
        single  .Ltosizs, vcvt.s32.f32 s6, s4
        single  .Ltosis, vcvtr.s32.f32 s6, s4
        single  .Lcvtsd, vcvt.f32.f64 s6, d0
        single  .Ltosizd, vcvt.s32.f64 s6, d0
.Lmlas: vmov.f32 s6, s8
        vmla.f32 s6, s4, s5
        vmov    r0, s6
        bx      lr
.Lmlss: vmov.f32 s6, s8
        vmls.f32 s6, s4, s5
        vmov    r0, s6
        bx      lr
.Lcmps: vcmp.f32 s4, s5
        bx      lr
        double  .Laddd, vadd.f64 d6, d0, d1
        double  .Lsubd, vsub.f64 d6, d0, d1
        double  .Lmuld, vmul.f64 d6, d0, d1
        double  .Ldivd, vdiv.f64 d6, d0, d1
        double  .Lsqrtd, vsqrt.f64 d6, d0
        double  .Lsitod, vcvt.f64.s32 d6, s4
        double  .Luitod, vcvt.f64.u32 d6, s4
        double  .Lcvtds, vcvt.f64.f32 d6, s4
.Lmlad: vmov.f64 d6, d3
        vmla.f64 d6, d0, d1
        vmov    r0, r1, d6
        bx      lr
.Lcmpd: vcmp.f64 d0, d1
        bx      lr

@ r0 = got, r1 = expected, r2 = the check's letter
.Lcheck:
#ifdef DUMP
        push    {r4, r5, lr}
        mov     r4, r0
        mov     r5, #8
        mov     r0, #' '
        bl      .Lputc
1:      mov     r0, r4, lsr #28
        cmp     r0, #10
        addlo   r0, r0, #'0'
        addhs   r0, r0, #'a' - 10
        bl      .Lputc
        mov     r4, r4, lsl #4
        subs    r5, r5, #1
        bne     1b
        pop     {r4, r5, pc}
#endif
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

@ nearest with the inexact flag set and clear, flush-to-zero, default NaN, both, both with no flag, up, down, to zero
        .align  3
.Lmodes:
        .word   0x10, 0, 0x01000010, 0x02000010, 0x03000010, 0x03000000, 0x00400010, 0x00800010, 0x00c00010, -1
        .align  3
.Lvalues:
        .irp    v, 0, 0x80000000, 0x3f800000, 0xbf800000, 0x00800000, 0x80800000, 0x007fffff, 0x807fffff, 1, 0x80000001
        .word   0, \v
        .endr
        .irp    v, 0x7f7fffff, 0xff7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00001, 0x7f800001, 0xffa00000
        .word   0, \v
        .endr
        .irp    v, 0x4f000000, 0xcf000000, 0x4effffff, 0x4b000000, 0x4b800001, 0x3f000000, 0x3effffff, 0x3fc00000
        .word   0, \v
        .endr
        .irp    v, 0x00ffffff, 0x01000000, 0x33800000, 0x34000000, 0x7e800000, 0x1f800000, 0x20000000, 0x5f800000
        .word   0, \v
        .endr
@ doubles: one, the least normal and greatest denormal, the least denormal, the greatest, infinity, NaNs, around 2^31
        .word   1, 0x3ff00000, 0, 0x00100000, 0xffffffff, 0x000fffff, 1, 0, 0xffffffff, 0x7fefffff, 0, 0x7ff00000
        .word   0, 0xfff00000, 0, 0x7ff80000, 1, 0x7ff00000, 0, 0x41e00000, 0, 0xc1e00000, 0xffffffff, 0x41dfffff
        .word   0, 0x00200000, 1, 0x00100000, 0, 0x38100000, 0xffffffff, 0x380fffff, 0xe0000000, 0x47efffff, 0xf0000000, 0x47efffff
        .word   0, 0x5fe00000, 0, 0x1ff00000, 0, 0x3ca00000, 0, 0x3fe00000, 0, 0x36a00000, 0, 0xbff80000
.Lvalues_end:

#include "tcg-vfp-hashes.h"
