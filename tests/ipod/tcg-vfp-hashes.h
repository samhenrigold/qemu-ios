/* tcg-vfp.S's operations and their hashes: DUMP=1 tests/ipod/tcg-vfp-test.sh with a native build. */
        .align  3
.Lops:
        .word   .Ladds, 0xcdcbf95c
        .word   .Lsubs, 0xb0cb2119
        .word   .Lmuls, 0x50343b36
        .word   .Ldivs, 0x7fd66e85
        .word   .Lsqrts, 0xa6e4f390
        .word   .Lsitos, 0xa99b8508
        .word   .Luitos, 0x2447d157
        .word   .Ltosizs, 0x30021f97
        .word   .Ltosis, 0xc9656aa6
        .word   .Lcvtsd, 0x15ed8893
        .word   .Ltosizd, 0x88181a3e
        .word   .Lmlas, 0x9ff99ece
        .word   .Lmlss, 0x9e750a2a
        .word   .Lcmps, 0xee1e01eb
        .word   .Laddd, 0xa80cbc65
        .word   .Lsubd, 0xcfc42e09
        .word   .Lmuld, 0x672569e8
        .word   .Ldivd, 0xa859338c
        .word   .Lsqrtd, 0xe1807f6e
        .word   .Lsitod, 0xe5cb8275
        .word   .Luitod, 0xf50a73b9
        .word   .Lcvtds, 0x7a367618
        .word   .Lmlad, 0x912dea16
        .word   .Lcmpd, 0xecd3b4c8
        .word   0, 0
