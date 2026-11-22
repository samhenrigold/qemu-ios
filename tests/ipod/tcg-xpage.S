@ Cross-page goto_tb checks for tests/ipod/tcg-xpage-test.sh: a bare-metal program run as the bootrom (at 0, SVC mode,
@ MMU off) on an ARMv6 or ARMv7 board whose RAM starts at RAM (-DRAM=). A caller page at VA_K ("push {lr}; bl VA_C;
@ pop {pc}", global) makes a direct call to the next page, VA_C, which T1 (odd ASIDs) and T2 (even ones) map to
@ different code ("mov r0, #n; bx lr"); the program calls VA_K over and over, so the bl's TB links to VA_C's TB, and
@ changes what VA_C is between the calls: remapped, made execute-never, mapped in another ASID, its TLB slot taken by
@ another page, rewritten, in kernel mode and in user mode (where TCG keeps the TLB entries of the ASID left). One
@ character per check on the semihosting console: its letter in lowercase if every call reached the code VA_C maps
@ now, uppercase if not; then 'E', and it exits.
        .syntax unified
        .arm
        .text
        .equ T1, RAM + 0x20000          @ L1 table of the odd ASIDs
        .equ T2, RAM + 0x24000          @ L1 table of the even ASIDs
        .equ L2A, RAM + 0x28000         @ T1's L2 table for VA 0x70000000-0x700fffff
        .equ L2B, RAM + 0x28400         @ T2's
        .equ L2Z, RAM + 0x28800         @ both tables' for VA 0x70100000-0x701fffff
        .equ SAVED_SP, RAM + 0x2c000    @ the kernel's SP while user code runs
        .equ PA_K, RAM + 0x30000        @ the caller, VA_K in both (global)
        .equ PA_C1, RAM + 0x32000       @ code: return 1, VA_C in T1 (nG)
        .equ PA_C2, RAM + 0x33000       @ code: return 2, VA_C in T2 (nG)
        .equ PA_C3, RAM + 0x34000       @ code: return 3
        .equ PA_Z, PA_C1 + 0x100000     @ VA_Z: PA_C1's offset from VA_C, so the same TLB addend as VA_C in T1
        .equ VA_K, 0x70000000
        .equ VA_C, 0x70001000
        .equ VA_Z, VA_C + 0x100000      @ VA_C's TLB slot for any TLB of up to 256 entries
        .equ PG_NG, 0x872         @ small page: nG, AP=11, TEX=001 (normal), type 2
        .equ PG_G, 0x072          @ the same, global
        .equ XN, 1                @ small page: execute-never
        .equ SECT, 0x1c02         @ section: AP=11, TEX=001, domain 0, global
        .equ CALLS, 4             @ calls of VA_K per check, after as many to link it

_start: b       .Lstart
        b       .                           @ undefined
        b       .Lsvc                       @ SVC from user code: back to .Luser's caller
        b       .Lpabt                      @ prefetch abort: VA_C execute-never
        b       .                           @ data abort
        b       .
        b       .                           @ IRQ
        b       .                           @ FIQ
.Lstart:
        cpsid   aif
        ldr     sp, =RAM + 0xf000
        cps     #0x1f                       @ System mode: the user SP
        ldr     sp, =RAM + 0xe000
        cps     #0x17                       @ Abort mode: the abort handler's SP
        ldr     sp, =RAM + 0xd000
        cps     #0x13
        mov     r10, #0
        @ L1 tables: zero, then identity sections and the L2 tables
        ldr     r0, =T1
        mov     r1, #0
        ldr     r2, =0x8c00                 @ T1, T2 and the L2 tables
2:      str     r1, [r0], #4
        subs    r2, r2, #4
        bne     2b
        ldr     r0, =T1
        bl      .Lsections
        ldr     r0, =T2
        bl      .Lsections
        ldr     r1, =L2A | 1
        ldr     r0, =T1 + (VA_K >> 20) * 4
        str     r1, [r0]
        ldr     r1, =L2B | 1
        ldr     r0, =T2 + (VA_K >> 20) * 4
        str     r1, [r0]
        ldr     r1, =L2Z | 1
        ldr     r0, =T1 + (VA_Z >> 20) * 4
        str     r1, [r0]
        ldr     r0, =T2 + (VA_Z >> 20) * 4
        str     r1, [r0]
        ldr     r1, =PA_K | PG_G
        ldr     r0, =L2A
        str     r1, [r0, #0]
        ldr     r0, =L2B
        str     r1, [r0, #0]
        ldr     r1, =PA_C1 | PG_NG
        ldr     r0, =L2A
        str     r1, [r0, #4]
        ldr     r1, =PA_C2 | PG_NG
        ldr     r0, =L2B
        str     r1, [r0, #4]
        ldr     r1, =PA_Z | PG_G
        ldr     r0, =L2Z
        str     r1, [r0, #4]
        @ the caller and the callees
        ldr     r0, =PA_K
        ldr     r1, =0xe52de004             @ push {lr}
        str     r1, [r0]
        ldr     r1, =0xeb000000 | ((VA_C - (VA_K + 4 + 8)) >> 2)    @ bl VA_C
        str     r1, [r0, #4]
        ldr     r1, =0xe49df004             @ pop {pc}
        str     r1, [r0, #8]
        ldr     r0, =PA_C1
        mov     r1, #1
        bl      .Lputcode
        ldr     r0, =PA_C2
        mov     r1, #2
        bl      .Lputcode
        ldr     r0, =PA_C3
        mov     r1, #3
        bl      .Lputcode
        ldr     r0, =PA_Z
        mov     r1, #9
        bl      .Lputcode
        @ MMU on: domain 0 client, TTBCR 0, ASID 1 on T1
        mov     r0, #1
        mcr     p15, 0, r0, c3, c0, 0       @ DACR
        mov     r0, #0
        mcr     p15, 0, r0, c2, c0, 2       @ TTBCR
        mov     r0, #1
        bl      .Lswitch
        mcr     p15, 0, r0, c8, c7, 0       @ TLBIALL
        mrc     p15, 0, r0, c1, c0, 0
        orr     r0, r0, #1                  @ M
        orr     r0, r0, #0x800000           @ XP (v6; RES1 on v7)
        bic     r0, r0, #0x30000000         @ no TRE/AFE
        bic     r0, r0, #0x2000             @ low vectors
        mcr     p15, 0, r0, c1, c0, 0
        mcr     p15, 0, r0, c7, c5, 4       @ ISB

        @ a: the call, linked
        mov     r1, #1
        mov     r2, #'a'
        bl      .Lcalls
        @ b: VA_C remapped, TLBIMVA: the link's target is now another page's code
        ldr     r1, =PA_C3 | PG_NG
        bl      .Lremap
        mov     r1, #3
        mov     r2, #'b'
        bl      .Lcalls
        @ c: back, TLBIALL: the first link's target is right again
        ldr     r0, =L2A
        ldr     r1, =PA_C1 | PG_NG
        str     r1, [r0, #4]
        mcr     p15, 0, r0, c8, c7, 0       @ TLBIALL
        mov     r1, #1
        mov     r2, #'c'
        bl      .Lcalls
        @ d: ASID 2, where VA_C is PA_C2; e: back in ASID 1
        mov     r0, #2
        bl      .Lswitch
        mov     r1, #2
        mov     r2, #'d'
        bl      .Lcalls
        mov     r0, #1
        bl      .Lswitch
        mov     r1, #1
        mov     r2, #'e'
        bl      .Lcalls
        @ f: VA_C made execute-never, TLBIMVA: the call takes a prefetch abort (0xab); g: executable again. QEMU
        @ ignores XN before v7, so on the ARM1176 (RAM at 0x08000000) VA_C is unmapped instead
.if RAM == 0x08000000
        mov     r1, #0
.else
        ldr     r1, =PA_C1 | PG_NG | XN
.endif
        bl      .Lremap
        mov     r1, #0xab
        mov     r2, #'f'
        bl      .Lcalls
        ldr     r1, =PA_C1 | PG_NG
        bl      .Lremap
        mov     r1, #1
        mov     r2, #'g'
        bl      .Lcalls
        @ h: VA_C remapped, TLBIMVA, and its TLB slot taken by VA_Z, whose entry has the addend VA_C's had before
        ldr     r1, =PA_C3 | PG_NG
        bl      .Lremap
        mov     r1, #3
        mov     r2, #'h'
        ldr     r3, =VA_Z
        bl      .Lcalls_z
        ldr     r1, =PA_C1 | PG_NG
        bl      .Lremap
        @ i: VA_C's code rewritten (its TB invalidated, the link undone); j: and back
        ldr     r0, =PA_C1
        mov     r1, #4
        bl      .Lputcode
        mov     r1, #4
        mov     r2, #'i'
        bl      .Lcalls
        ldr     r0, =PA_C1
        mov     r1, #1
        bl      .Lputcode
        mov     r1, #1
        mov     r2, #'j'
        bl      .Lcalls

        @ k-n: the same calls from user mode, where TCG keeps the TLB entries of the ASID left and brings them back
        @ when it is switched straight back to: ASID 1, 2, 1, 2
        mov     r0, #1
        bl      .Lswitch
        mov     r1, #1
        mov     r2, #'k'
        bl      .Luser
        mov     r0, #2
        bl      .Lswitch
        mov     r1, #2
        mov     r2, #'l'
        bl      .Luser
        mov     r0, #1
        bl      .Lswitch
        mov     r1, #1
        mov     r2, #'m'
        bl      .Luser
        mov     r0, #2
        bl      .Lswitch
        mov     r1, #2
        mov     r2, #'n'
        bl      .Luser

        mov     r0, #'E'
        bl      .Lputc
        mov     r0, #'\n'
        bl      .Lputc
        mov     r0, #0x18                   @ SYS_EXIT
        ldr     r1, =0x20026                @ ADP_Stopped_ApplicationExit
        svc     0x123456
        b       .

@ r0 = L1 table: identity sections for the ROM at 0 (this code) and 64M of RAM
.Lsections:
        ldr     r1, =SECT
        str     r1, [r0]
        ldr     r1, =RAM | SECT
        add     r0, r0, #(RAM >> 20) * 4
        mov     r2, #64
1:      str     r1, [r0], #4
        add     r1, r1, #0x100000
        subs    r2, r2, #1
        bne     1b
        bx      lr

@ r0 = ASID: TTBR0 = T1 (odd) or T2 (even), then CONTEXTIDR
.Lswitch:
        tst     r0, #1
        ldrne   r1, =T1
        ldreq   r1, =T2
        mcr     p15, 0, r1, c2, c0, 0       @ TTBR0
        mcr     p15, 0, r0, c13, c0, 1      @ CONTEXTIDR
        mcr     p15, 0, r0, c7, c5, 4       @ ISB
        bx      lr

@ r1 = T1's descriptor for VA_C, then TLBIMVA (ASID 1)
.Lremap:
        ldr     r0, =L2A
        str     r1, [r0, #4]
        ldr     r0, =VA_C | 1
        mcr     p15, 0, r0, c8, c7, 1       @ TLBIMVA
        bx      lr

@ call VA_K CALLS times, then CALLS more checking each returns r1 (one character, r2); .Lcalls_z reads the word at
@ r3 before each call
.Lcalls:
        mov     r3, #0
.Lcalls_z:
        push    {r4, r5, r6, r7, r8, lr}
        mov     r5, #CALLS * 2
        mov     r6, #0                      @ mismatches
        mov     r7, r1
        mov     r8, r3
1:      cmp     r8, #0
        ldrne   r0, [r8]
        ldr     r4, =VA_K
        blx     r4
        cmp     r5, #CALLS
        bgt     2f
        cmp     r0, r7
        addne   r6, r6, #1
2:      subs    r5, r5, #1
        bne     1b
        mov     r0, r6
        mov     r1, #0
        bl      .Lcheck
        pop     {r4, r5, r6, r7, r8, pc}

@ .Lcalls (without r3) from user mode
.Luser:
        push    {r4, r5, r6, r7, r8, r9, r10, r11, lr}
        ldr     r0, =SAVED_SP
        str     sp, [r0]
        mov     r9, r1
        mov     r11, r2
        mov     r0, #0xd0                   @ User, IRQ and FIQ masked
        msr     spsr_cxsf, r0
        ldr     lr, =.Lucalls
        movs    pc, lr
.Lucalls:
        mov     r5, #CALLS * 2
        mov     r6, #0
1:      ldr     r4, =VA_K
        blx     r4
        cmp     r5, #CALLS
        bgt     2f
        cmp     r0, r9
        addne   r6, r6, #1
2:      subs    r5, r5, #1
        bne     1b
        mov     r0, r6
        svc     #1
.Lsvc:                                      @ from .Lucalls: r0 mismatches, r11 the letter
        ldr     sp, =SAVED_SP
        ldr     sp, [sp]
        mov     r2, r11
        mov     r1, #0
        bl      .Lcheck
        pop     {r4, r5, r6, r7, r8, r9, r10, r11, pc}

@ a prefetch abort at VA_C: return 0xab to its caller (in SVC mode, whose LR it left)
.Lpabt:
        cps     #0x13
        mov     r0, #0xab
        bx      lr

@ r0 = address: "mov r0, #r1; bx lr" there, then make it visible to instruction fetch
.Lputcode:
        orr     r1, r1, #0xe3000000
        orr     r1, r1, #0x00a00000
        str     r1, [r0]
        ldr     r1, =0xe12fff1e
        str     r1, [r0, #4]
        mov     r1, #0
        mcr     p15, 0, r1, c7, c10, 4      @ DSB
        mcr     p15, 0, r1, c7, c5, 0       @ ICIALLU
        mcr     p15, 0, r1, c7, c5, 6       @ BPIALL
        mcr     p15, 0, r1, c7, c5, 4       @ ISB
        bx      lr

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
