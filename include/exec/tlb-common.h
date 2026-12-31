/*
 * Common definitions for the softmmu tlb
 *
 * Copyright (c) 2003 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */
#ifndef EXEC_TLB_COMMON_H
#define EXEC_TLB_COMMON_H 1

/*
 * With 32-bit memory addresses in wasm (-sMEMORY64=2) an entry is half as big,
 * one 64-bit load gets a comparator and the addend, and the tables stay where
 * they are at one size, so a block has their addresses as constants.
 */
#ifdef WASM64_MEMORY64_2
#define CPU_TLB_ENTRY_BITS 4
#define CPU_TLB_FIXED_BITS 10

typedef struct CPUTLBEntry {
    uint32_t addr_read;
    uint32_t addend;
    uint32_t addr_write;
    uint32_t addr_code;
} CPUTLBEntry;

/*
 * The addend of each page of the guest's 4 GB that the TLB holds without flags
 * to be read (or written) at @mmu_idx, 0 for any other: what a compiled block
 * looks its page up in. Returns the table's address. Entry i is for page i, and
 * the 3 times 1 M entries after the last page stay 0: a misaligned address has
 * its low bits rotated to there.
 */
#define TLB_FLAT_PAGES (1u << 20)
uint32_t tlb_flat_table(int mmu_idx, bool write);
#else
#define CPU_TLB_ENTRY_BITS (HOST_LONG_BITS == 32 ? 4 : 5)

/* Minimalized TLB entry for use by TCG fast path. */
typedef union CPUTLBEntry {
    struct {
        uintptr_t addr_read;
        uintptr_t addr_write;
        uintptr_t addr_code;
        /*
         * Addend to virtual address to get host address.  IO accesses
         * use the corresponding iotlb value.
         */
        uintptr_t addend;
    };
    /*
     * Padding to get a power of two size, as well as index
     * access to addr_{read,write,code}.
     */
    uintptr_t addr_idx[(1 << CPU_TLB_ENTRY_BITS) / sizeof(uintptr_t)];
} CPUTLBEntry;
#endif

QEMU_BUILD_BUG_ON(sizeof(CPUTLBEntry) != (1 << CPU_TLB_ENTRY_BITS));

/*
 * Data elements that are per MMU mode, accessed by the fast path.
 * The structure is aligned to aid loading the pair with one insn.
 */
typedef struct CPUTLBDescFast {
    /* Contains (n_entries - 1) << CPU_TLB_ENTRY_BITS */
    uintptr_t mask;
    /* The array of tlb entries itself. */
    CPUTLBEntry *table;
} CPUTLBDescFast QEMU_ALIGNED(2 * sizeof(void *));

#endif /* EXEC_TLB_COMMON_H */
