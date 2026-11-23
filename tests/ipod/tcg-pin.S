@ Checks for tests/ipod/tcg-pin-test.sh: a bare-metal Cortex-A8 program run as the bootrom (at 0, SVC mode; RAM at
@ RAM, -DRAM=). TCG keeps r0-r5, r7, SP and LR in host registers from TB to TB and stores them to env only where
@ something outside the generated code looks; these check what each such place sees of registers set in an earlier
@ TB or just before: a data abort after a goto_tb chain and two exits through the jump cache probe, a mode change
@ and an undefined instruction (helper calls), a data abort after a skipped conditional helper call, a prefetch
@ abort out of the probe's miss path, and an IRQ in a loop of chained TBs; in ARM and Thumb. One character per
@ check on the semihosting console: its letter in lowercase if it passed, uppercase if not; then 'E', and it exits.
        .syntax unified
        .arch armv7-a
        .text
        .arm
        .equ T, RAM + 0x20000           @ L1 table: identity sections, nothing at 0x70000000
        .equ BAD, 0x70000000            @ unmapped
        .equ REC, RAM + 0x100           @ at each exception: count, r0-r7, SPSR, LR
        .equ CONT, RAM + 0x180          @ where a prefetch abort resumes
        .equ SAVESP, RAM + 0x184
        .equ DATA, RAM + 0x1000
        .equ TESTSP, RAM + 0x9000       @ the SP the checks set
        .equ SYS_SP, RAM + 0xb000
        .equ SYS_LR, 0x5150
        .equ VIC, 0xbf200000            @ S5L8930 VIC0
        .equ INTENABLE, 0x10
        .equ SOFTINT, 0x18
        .equ SOFTINTCLEAR, 0x1c
        .equ VECTADDR, 0xf00
        .equ SECT, 0x1c02               @ section: AP=11, TEX=001, domain 0, global
        .equ DEV, 0x0c16                @ section: AP=11, device (B), XN

_start:
        b       .Lreset
        b       .Lund
        b       .
        b       .Lpabt
        b       .Ldabt
        b       .
        b       .Lirq
        b       .

@ every exception: count it, record r0-r7, SPSR and LR
        .macro  record
        push    {r8, r9}
        ldr     r8, =REC
        ldr     r9, [r8]
        add     r9, r9, #1
        str     r9, [r8]
        add     r9, r8, #4
        stm     r9, {r0-r7}
        mrs     r9, spsr
        str     r9, [r8, #36]
        str     lr, [r8, #40]
        pop     {r8, r9}
        .endm
@ a data abort resumes after the access (the Thumb checks' are 16-bit)
.Ldabt:
        record
        push    {r9}
        mrs     r9, spsr
        tst     r9, #0x20
        pop     {r9}
        subsne  pc, lr, #6
        subs    pc, lr, #4
@ a prefetch abort at CONT
.Lpabt:
        record
        push    {r9}
        ldr     r9, =CONT
        ldr     lr, [r9]
        pop     {r9}
        movs    pc, lr
@ an undefined instruction after it (the Thumb checks' are 16-bit)
.Lund:
        record
        movs    pc, lr
@ an IRQ: acknowledge and clear SOFTINT
.Lirq:
        record
        push    {r0, r1}
        ldr     r1, =VIC
        ldr     r0, [r1, #VECTADDR]
        mov     r0, #1
        str     r0, [r1, #SOFTINTCLEAR]
        str     r0, [r1, #VECTADDR]
        pop     {r0, r1}
        subs    pc, lr, #4
        .ltorg

.Lreset:
        cpsid   aif
        cps     #0x17                       @ abort
        ldr     sp, =RAM + 0xe000
        cps     #0x1b                       @ undefined
        ldr     sp, =RAM + 0xd000
        cps     #0x12                       @ IRQ
        ldr     sp, =RAM + 0xc000
        cps     #0x1f                       @ system
        ldr     sp, =SYS_SP
        ldr     lr, =SYS_LR
        cps     #0x13
        ldr     sp, =RAM + 0xf000
        mov     r10, #0
        ldr     r0, =T
        mov     r1, #0
        mov     r2, #0x4000
1:      str     r1, [r0], #4
        subs    r2, r2, #4
        bne     1b
        ldr     r0, =T
        ldr     r1, =SECT
        str     r1, [r0]                    @ the ROM
        mov     r2, #0x400
2:      orr     r3, r1, r2, lsl #20         @ the RAM
        str     r3, [r0, r2, lsl #2]
        add     r2, r2, #1
        cmp     r2, #0x500
        bne     2b
        ldr     r1, =VIC | DEV
        ldr     r2, =T + (VIC >> 20) * 4
        str     r1, [r2]
        ldr     r1, =(RAM + 0x100000) | SECT    @ the section below BAD, so its last words are just before it
        ldr     r2, =T + ((BAD >> 20) - 1) * 4
        str     r1, [r2]
        mcr     p15, 0, r0, c2, c0, 0       @ TTBR0
        mov     r0, #0
        mcr     p15, 0, r0, c2, c0, 2       @ TTBCR
        mov     r0, #1
        mcr     p15, 0, r0, c3, c0, 0       @ DACR: domain 0 client
        mcr     p15, 0, r0, c8, c7, 0       @ TLBIALL
        mrc     p15, 0, r0, c1, c0, 0
        bic     r0, r0, #0x2000             @ low vectors
        orr     r0, r0, #1
        mcr     p15, 0, r0, c1, c0, 0
        isb
        ldr     r1, =VIC
        mov     r0, #1
        str     r0, [r1, #INTENABLE]
        bl      .La
        bl      .Lb
        bl      .Lc
        bl      .Ld
        bl      .Le
        bl      .Lf
        bl      .Lg
        bl      .Lh
        bl      .Li
        bl      .Lj
        bl      .Lk
        bl      .Ll
        mov     r0, #'E'
        bl      .Lputc
        mov     r0, #0x18                   @ SYS_EXIT
        ldr     r1, =0x20026                @ ADP_Stopped_ApplicationExit
        svc     0x123456
        b       .

@ r11 = mismatches, r2 = the check's letter; restores SP from SAVESP
.Lverdict:
        ldr     r0, =SAVESP
        ldr     sp, [r0]
        mov     r0, r2
        cmp     r11, #0
        subne   r0, r0, #0x20
        addne   r10, r10, #1
.Lputc:
        push    {r0, r1, lr}
        mov     r1, sp
        mov     r0, #0x03                   @ SYS_WRITEC
        svc     0x123456
        pop     {r0, r1, pc}

@ r11 += 1 unless \a == \b (r12 and the flags clobbered)
        .macro  expect a, b
        ldr     r12, =\b
        cmp     \a, r12
        addne   r11, r11, #1
        .endm
@ the last exception recorded r\n = \v
        .macro  rec n, v
        ldr     r9, =REC + 4 + 4 * \n
        ldr     r9, [r9]
        expect  r9, \v
        .endm
@ exactly one exception was recorded since the last; clear the count
        .macro  rec_one
        ldr     r8, =REC
        ldr     r9, [r8]
        expect  r9, 1
        mov     r9, #0
        str     r9, [r8]
        .endm
@ r0-r5 and r7 recorded as \base + 0, ..., + 5 and + 7
        .macro  rec_all base
        rec     0, \base
        rec     1, \base + 1
        rec     2, \base + 2
        rec     3, \base + 3
        rec     4, \base + 4
        rec     5, \base + 5
        rec     7, \base + 7
        .endm
@ save SP for .Lverdict; r11 = 0
        .macro  enter
        push    {r4-r11, lr}
        ldr     r9, =SAVESP
        str     sp, [r9]
        mov     r11, #0
        .endm
        .macro  leave letter
        mov     r2, #\letter
        bl      .Lverdict
        pop     {r4-r11, pc}
        .endm

@ a: r0-r5, r7, SP and LR set in one TB, carried through a goto_tb chain and through calls to and returns from
@ another page (both exits through the jump cache probe), three times, each time with other values; a data abort the
@ third time, in the TB the return reaches, records the third time's, and SP and LR are as set after it
.La:
        enter
        mov     r6, #3
1:      ldr     r8, =DATA
        cmp     r6, #1
        ldreq   r8, =BAD
        add     r0, r6, #0xa0 - 1           @ the third time (r6 = 1): 0xa0
        add     r1, r6, #0xa1 - 1
        add     r2, r6, #0xa2 - 1
        add     r3, r6, #0xa3 - 1
        add     r4, r6, #0xa4 - 1
        add     r5, r6, #0xa5 - 1
        add     r7, r6, #0xa7 - 1
        ldr     sp, =TESTSP - 0x10
        add     sp, sp, r6, lsl #4          @ TESTSP
        ldr     lr, =0xa14 - 1
        add     lr, lr, r6                  @ 0xa14
        b       2f
2:      adr     r9, 3f
        ldr     r12, =.Lfar
        bx      r12
3:      ldr     r9, [r8]                    @ aborts the third time
        subs    r6, r6, #1
        bne     1b
        rec_all 0xa0
        rec_one
        expect  sp, TESTSP
        expect  lr, 0xa14
        expect  r0, 0xa0
        expect  r7, 0xa7
        leave   'a'
        .ltorg

@ b: the same in Thumb
.Lb:
        enter
        ldr     r0, =.Lb_thumb
        blx     r0
        rec_all 0xb0
        rec_one
        leave   'b'

@ c: SP and LR set in the TB that changes mode to System and back (helper calls that read and write them): System's
@ are seen there, SVC's again after; r0-r5 and r7 set just before an undefined instruction are what it records
.Lc:
        enter
        ldr     sp, =TESTSP
        ldr     lr, =0xc14
        cps     #0x1f
        mov     r8, sp
        mov     r9, lr
        cps     #0x13
        expect  r8, SYS_SP
        expect  r9, SYS_LR
        expect  sp, TESTSP
        expect  lr, 0xc14
        mov     r0, #0xc0
        mov     r1, #0xc1
        mov     r2, #0xc2
        mov     r3, #0xc3
        mov     r4, #0xc4
        mov     r5, #0xc5
        mov     r7, #0xc7
        udf     #0
        rec_all 0xc0
        rec_one
        expect  r1, 0xc1
        leave   'c'
        .ltorg

@ d: the same in Thumb
.Ld:
        enter
        ldr     r0, =.Ld_thumb
        blx     r0
        expect  r8, SYS_SP
        expect  r9, SYS_LR
        rec_all 0xd0
        rec_one
        leave   'd'

@ e: r0-r5 and r7 set before a conditional helper call that is skipped, then a data abort: they're recorded (the
@ helper's path stored them, the path taken didn't)
.Le:
        enter
        ldr     r6, =BAD
        ldr     r8, =REC
        ldr     r8, [r8]                    @ 0, unknown to the translator
        mov     r0, #0xe0
        mov     r1, #0xe1
        mov     r2, #0xe2
        mov     r3, #0xe3
        mov     r4, #0xe4
        mov     r5, #0xe5
        mov     r7, #0xe7
        cmp     r8, #0
        mrsne   r9, apsr
        ldr     r9, [r6]                    @ aborts
        rec_all 0xe0
        rec_one
        leave   'e'

@ f: the same in Thumb, in an IT block
.Lf:
        enter
        ldr     r0, =.Lf_thumb
        blx     r0
        rec_all 0xf0
        rec_one
        leave   'f'

@ g: r0-r5, r7, SP and LR set just before an indirect branch to an unmapped page no TB has branched to: the
@ prefetch abort out of the jump cache probe's miss records them, and SP and LR are as set after it
.Lg:
        enter
        adr     r9, 1f
        ldr     r8, =CONT
        str     r9, [r8]
        ldr     r12, =BAD + 0x100
        mov     r0, #0x90
        mov     r1, #0x91
        mov     r2, #0x92
        mov     r3, #0x93
        mov     r4, #0x94
        mov     r5, #0x95
        mov     r7, #0x97
        ldr     sp, =TESTSP
        ldr     lr, =0x914
        bx      r12
1:      rec_all 0x90
        rec_one
        ldr     r9, =REC + 40
        ldr     r9, [r9]
        expect  r9, BAD + 0x104             @ the abort's LR
        expect  sp, TESTSP
        expect  lr, 0x914
        leave   'g'
        .ltorg

@ h: the same in Thumb
.Lh:
        enter
        ldr     r0, =.Lh_thumb
        blx     r0
        rec_all 0x80
        rec_one
        ldr     r9, =REC + 40
        ldr     r9, [r9]
        expect  r9, BAD + 0x204
        leave   'h'

@ i: an IRQ raised part way through 1000 passes of a loop of chained TBs that add to r0-r5 and r7, with SP and LR
@ set before it: taken once, at a TB boundary, where r1-r5 and r7 are r0's multiples; all are exact after the loop
.Li:
        enter
        mov     r0, #0
        mov     r1, #0
        mov     r2, #0
        mov     r3, #0
        mov     r4, #0
        mov     r5, #0
        mov     r7, #0
        mov     r6, #0
        ldr     sp, =TESTSP
        ldr     lr, =0x1a14
        ldr     r8, =VIC
        mov     r9, #1
        cpsie   i
1:      add     r0, r0, #1
        add     r1, r1, #2
        add     r2, r2, #3
        add     r3, r3, #4
        add     r4, r4, #5
        add     r5, r5, #6
        add     r7, r7, #8
        add     r6, r6, #1
        cmp     r6, #500
        streq   r9, [r8, #SOFTINT]
        b       2f
2:      cmp     r6, #1000
        bne     1b
        cpsid   i
        expect  lr, 0x1a14
        bl      .Lirq_check
        leave   'i'

@ r11 += mismatches in .Li's and .Lj's results: r0-r5, r7 at 1000 passes, SP, the IRQ's record
.Lirq_check:
        expect  r0, 1000
        expect  r1, 2000
        expect  r2, 3000
        expect  r3, 4000
        expect  r4, 5000
        expect  r5, 6000
        expect  r7, 8000
        expect  sp, TESTSP
        ldr     r8, =REC + 4
        ldr     r0, [r8]
        cmp     r0, #500                    @ taken after the store at pass 500
        addlo   r11, r11, #1
        cmp     r0, #1000
        addhi   r11, r11, #1
        .irp    n, 1, 2, 3, 4, 5, 7
        ldr     r1, [r8, #4 * \n]
        .if     \n == 7
        mov     r2, #8
        .else
        mov     r2, #\n + 1
        .endif
        mul     r2, r2, r0
        cmp     r1, r2
        addne   r11, r11, #1
        .endr
        ldr     r8, =REC
        ldr     r9, [r8]
        expect  r9, 1
        mov     r9, #0
        str     r9, [r8]
        bx      lr
        .ltorg

@ j: the same in Thumb
.Lj:
        enter
        ldr     r0, =.Lj_thumb
        blx     r0
        bl      .Lirq_check
        leave   'j'

@ k: a push with SP at an unmapped page aborts and leaves SP as it was; an LDM with its base in the list whose last
@ word is on the unmapped page aborts and leaves the base as it was (the stores and the last load fault after the
@ new SP and base are computed, before they may be written)
.Lk:
        enter
        ldr     sp, =BAD + 0x1000
        mov     r0, #0x60
        mov     r1, #0x61
        mov     r2, #0x62
        mov     r3, #0x63
        push    {r0-r3, lr}                 @ aborts
        rec_one
        expect  sp, BAD + 0x1000
        ldr     r2, =BAD - 8
        ldm     r2, {r1, r2, r3}            @ aborts at r3's word
        rec     2, BAD - 8
        rec_one
        expect  r2, BAD - 8
        @ an LDM with its base first in the list of six: the later words come from the base as it was
        ldr     r8, =DATA
        mov     r9, #0x70
1:      str     r9, [r8], #4
        add     r9, r9, #1
        cmp     r9, #0x78
        bne     1b
        ldr     r2, =DATA
        ldm     r2, {r2-r7}
        expect  r2, 0x70
        expect  r3, 0x71
        expect  r4, 0x72
        expect  r5, 0x73
        expect  r6, 0x74
        expect  r7, 0x75
        ldr     r0, =DATA
        ldm     r0, {r0-r5}
        expect  r0, 0x70
        expect  r4, 0x74
        expect  r5, 0x75
        leave   'k'
        .ltorg

@ l: the same in Thumb
.Ll:
        enter
        ldr     r0, =.Ll_thumb
        blx     r0
        rec     2, BAD - 8
        rec_one
        expect  r2, BAD - 8
        expect  r6, BAD + 0x1000
        leave   'l'
        .ltorg

        .thumb
        .thumb_func
.Ll_thumb:
        mov     r10, lr
        ldr     r6, =BAD + 0x1000
        mov     sp, r6
        movs    r0, #0x60
        movs    r1, #0x61
        movs    r2, #0x62
        movs    r3, #0x63
        push    {r0-r3, lr}                 @ aborts
        mov     r6, sp
        ldr     r9, =REC
        ldr     r8, [r9]
        mov     r12, #0
        str     r12, [r9]
        cmp     r8, #1
        it      ne
        addne   r11, r11, #1
        ldr     r2, =BAD - 8
        ldm     r2, {r1, r2, r3}            @ aborts at r3's word
        bx      r10
        .ltorg

        .thumb_func
.Lb_thumb:
        mov     r10, lr                     @ the ARM caller's return
        mov     r12, #3
        ldr     r11, =BAD
1:      ldr     r6, =DATA
        cmp     r12, #1
        it      eq
        moveq   r6, r11
        add     r0, r12, #0xb0 - 1          @ the third time (r12 = 1): 0xb0
        add     r1, r12, #0xb1 - 1
        add     r2, r12, #0xb2 - 1
        add     r3, r12, #0xb3 - 1
        add     r4, r12, #0xb4 - 1
        add     r5, r12, #0xb5 - 1
        add     r7, r12, #0xb7 - 1
        ldr     r8, =TESTSP - 0x10
        add     r8, r8, r12, lsl #4
        mov     sp, r8
        ldr     r8, =0xb14 - 1
        add     r8, r8, r12
        mov     lr, r8
        b       2f
2:      adr     r9, 3f
        orr     r9, r9, #1
        ldr     r8, =.Lfar_thumb
        bx      r8
3:      ldr     r6, [r6]                    @ aborts the third time
        subs    r12, r12, #1
        bne     1b
        mov     r11, #0
        ldr     r8, =TESTSP
        cmp     sp, r8
        it      ne
        addne   r11, r11, #1
        ldr     r8, =0xb14
        cmp     lr, r8
        it      ne
        addne   r11, r11, #1
        bx      r10
        .ltorg

        .thumb_func
.Ld_thumb:
        mov     r10, lr
        ldr     r8, =TESTSP
        mov     sp, r8
        ldr     r8, =0xd14
        mov     lr, r8
        cps     #0x1f
        mov     r8, sp
        mov     r9, lr
        cps     #0x13
        mov     r11, #0
        ldr     r6, =TESTSP
        cmp     sp, r6
        it      ne
        addne   r11, r11, #1
        ldr     r6, =0xd14
        cmp     lr, r6
        it      ne
        addne   r11, r11, #1
        movs    r0, #0xd0
        movs    r1, #0xd1
        movs    r2, #0xd2
        movs    r3, #0xd3
        movs    r4, #0xd4
        movs    r5, #0xd5
        movs    r7, #0xd7
        udf     #0
        bx      r10
        .ltorg

        .thumb_func
.Lf_thumb:
        push    {lr}
        ldr     r6, =BAD
        ldr     r8, =REC
        ldr     r8, [r8]
        movs    r0, #0xf0
        movs    r1, #0xf1
        movs    r2, #0xf2
        movs    r3, #0xf3
        movs    r4, #0xf4
        movs    r5, #0xf5
        movs    r7, #0xf7
        cmp     r8, #0
        it      ne
        mrsne   r9, apsr
        ldr     r6, [r6]                    @ aborts
        pop     {pc}
        .ltorg

        .thumb_func
.Lh_thumb:
        mov     r10, lr
        adr     r9, 1f
        ldr     r8, =CONT
        str     r9, [r8]
        ldr     r12, =BAD + 0x201
        movs    r0, #0x80
        movs    r1, #0x81
        movs    r2, #0x82
        movs    r3, #0x83
        movs    r4, #0x84
        movs    r5, #0x85
        movs    r7, #0x87
        ldr     r8, =TESTSP
        mov     sp, r8
        ldr     r8, =0x814
        mov     lr, r8
        bx      r12
        .balign 4
1:      mov     r11, #0
        ldr     r8, =TESTSP
        cmp     sp, r8
        it      ne
        addne   r11, r11, #1
        ldr     r8, =0x814
        cmp     lr, r8
        it      ne
        addne   r11, r11, #1
        bx      r10
        .ltorg

        .thumb_func
.Lj_thumb:
        mov     r10, lr
        movs    r0, #0
        movs    r1, #0
        movs    r2, #0
        movs    r3, #0
        movs    r4, #0
        movs    r5, #0
        movs    r7, #0
        movs    r6, #0
        ldr     r8, =TESTSP
        mov     sp, r8
        ldr     r8, =0x1a14
        mov     lr, r8
        ldr     r8, =VIC
        mov     r9, #1
        cpsie   i
1:      adds    r0, r0, #1
        adds    r1, r1, #2
        adds    r2, r2, #3
        adds    r3, r3, #4
        adds    r4, r4, #5
        adds    r5, r5, #6
        adds    r7, r7, #8
        adds    r6, r6, #1
        cmp     r6, #500
        it      eq
        streq   r9, [r8, #SOFTINT]
        b       2f
2:      cmp     r6, #1000
        bne     1b
        cpsid   i
        ldr     r8, =0x1a14
        cmp     lr, r8
        it      ne
        addne   r11, r11, #1
        bx      r10
        .ltorg

@ in another page: return to r9
        .arm
        .balign 0x1000
.Lfar:
        bx      r9
        .thumb
        .thumb_func
.Lfar_thumb:
        bx      r9
