#include "hw/arm/ipod_touch_fmss.h"
#include "hw/arm/ipod_touch_guard.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "system/runstate.h"
#include "system/address-spaces.h"
#include "qemu/coroutine.h"
#include "qemu/aio-wait.h"
#ifndef _WIN32
#include <sys/mman.h>
#endif
#include <sys/stat.h>
#include "trace.h"
#include "hw/trace-printf.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include "hw/arm/spike-probe.h"
#endif

/*
 * Cached env lookups.
 *
 * fmss_load_page called getenv() four to five times PER 4 KB PAGE (FMSS_RTRACE
 * twice, FMSS_ERASE via fmss_block_is_erased, FMSS_USEDSPARE, FMSS_BASESPARE),
 * and fmss_store_page two more per written page. Each call is a linear scan of
 * environ, and all of it runs synchronously on the vCPU thread inside the MMIO
 * handler - so it is guest stall, not background work. A 20 MB app launch is
 * roughly 5,000 pages, i.e. 20,000+ environ scans.
 *
 * Same static-cached pattern already used by mbx_tracing(), amc_trace() and
 * mt_trace(). Purely mechanical: no semantic change, since none of these are
 * meant to be togglable mid-run.
 */
#define FMSS_ENV_FLAG(fn, name)                                               \
    static bool fn(void)                                                      \
    {                                                                         \
        static int on = -1;                                                   \
        if (on < 0) {                                                         \
            on = getenv(name) != NULL;                                        \
        }                                                                     \
        return on;                                                            \
    }

FMSS_ENV_FLAG(fmss_erase_on,  "FMSS_ERASE")
FMSS_ENV_FLAG(fmss_usedspare, "FMSS_USEDSPARE")
FMSS_ENV_FLAG(fmss_basespare, "FMSS_BASESPARE")
FMSS_ENV_FLAG(fmss_legacy_on, "FMSS_LEGACY")
FMSS_ENV_FLAG(fmss_physical,  "FMSS_PHYSICAL")

/* The tracing switches are trace events now: -trace 'ipod_touch_fmss_*'. */
#define FMSS_TRACE_FLAG(fn, id)                                               \
    static bool fn(void)                                                      \
    {                                                                         \
        return trace_event_get_state_backends(id);                            \
    }

FMSS_TRACE_FLAG(fmss_rtrace,    TRACE_IPOD_TOUCH_FMSS_READ_LOG)
FMSS_TRACE_FLAG(fmss_dump_on,   TRACE_IPOD_TOUCH_FMSS_DUMP_LOG)
FMSS_TRACE_FLAG(fmss_trace_on,  TRACE_IPOD_TOUCH_FMSS_LOG)
FMSS_TRACE_FLAG(fmss_stats_on,  TRACE_IPOD_TOUCH_FMSS_STATS_LOG)
FMSS_TRACE_FLAG(fmss_script_trace_on, TRACE_IPOD_TOUCH_FMSS_SCRIPT_LOG)

/* Observational only: no additional guest memory/MMIO reads. This bounded
 * process-wide diagnostic records instructions and transfer addresses, never
 * descriptor contents, NAND payloads or sequencer-store values. Completion
 * remains compatibility behavior even when a program reaches END. */
#define FMSS_SCRIPT_TRACE_LIMIT 16384
static void fmss_script_trace(const char *event, uint32_t program, uint32_t pc,
                              uint32_t arg, uint32_t value, uint32_t command)
{
    static unsigned records;
    static int selector = -1;
    static uint32_t selected_command;

    if (!fmss_script_trace_on() || records > FMSS_SCRIPT_TRACE_LIMIT) {
        return;
    }
    if (selector < 0) {
        const char *text = getenv("FMSS_SCRIPT_TRACE_CSGENRC");
        selector = 0;
        if (text) {
            char *end;
            unsigned long long parsed = strtoull(text, &end, 0);
            if (*text < '0' || *text > '9' || *end || parsed > UINT32_MAX) {
                selector = 2;
                TRACE_PRINTF(trace_ipod_touch_fmss_script_log, "FMSS_SCRIPT_TRACE invalid CSGENRC selector; "
                                "tracing disabled\n");
            } else {
                selected_command = parsed;
                selector = 1;
            }
        }
    }
    if (selector == 2 || (selector == 1 && command != selected_command)) {
        return;
    }
    if (records++ == FMSS_SCRIPT_TRACE_LIMIT) {
        TRACE_PRINTF(trace_ipod_touch_fmss_script_log, "FMSS_SCRIPT_TRACE truncated limit=%u\n",
                FMSS_SCRIPT_TRACE_LIMIT);
        return;
    }
    TRACE_PRINTF(trace_ipod_touch_fmss_script_log, "FMSS_SCRIPT_TRACE %u %s program=%08x pc=%04x "
                    "arg=%08x value=%08x\n",
            records, event, program, pc, arg, value);
}

/*
 * -trace ipod_touch_fmss_stats_log: how many pages the guest reads, and how long the host spends
 * serving them.
 *
 * The page-in cost of a large app is the leading hypothesis for why big apps
 * open with no zoom animation while small ones animate, so it has to be
 * measured rather than assumed. Every read runs synchronously on the vCPU
 * thread inside the MMIO handler, so time spent here is guest stall.
 *
 * Reported every 256 reads to keep the volume low enough to correlate against
 * a launch window without perturbing what is being measured.
 */
static struct {
    uint64_t reads, base, overlay, recall, blank, ns;
    /* Stores that landed on coordinates this session had already programmed --
     * the only way the phys_pages read-cache could shadow a newer write. See
     * the note in fmss_store_page. */
    uint64_t shadowed;
} fmss_stats;

static void fmss_stats_report(void)
{
    if (!fmss_stats_on()) {
        return;
    }
    if ((fmss_stats.reads & 0xff) != 0) {
        return;
    }
    TRACE_PRINTF(trace_ipod_touch_fmss_stats_log,
            "[FMSS] reads=%llu base=%llu ovl=%llu recall=%llu blank=%llu "
            "shadowed=%llu read_ms=%.1f\n",
            (unsigned long long)fmss_stats.reads,
            (unsigned long long)fmss_stats.base,
            (unsigned long long)fmss_stats.overlay,
            (unsigned long long)fmss_stats.recall,
            (unsigned long long)fmss_stats.blank,
            (unsigned long long)fmss_stats.shadowed,
            fmss_stats.ns / 1.0e6);
}

static uint8_t find_bit_index(uint8_t num) {
    int index = 0;
    while (num > 1) {
        num >>= 1;
        index++;
    }
    return index;
}

/*
 * The FMSS sequencer.
 *
 * FMSS is a small programmable engine in front of the FMC NAND controller.
 * The driver points 0xC04 at a program of two-word instructions, sets the
 * 0xDxx variables the program reads, and starts it through CSCTRL. Both
 * 3.1.3's and 4.2.1's iBoot read the chip IDs this way (ResetAndReadId:
 * D08 = buffer, D0C = number of chip enables, then run the READ ID program).
 * Firmware program locations belong in docs/ipod/from-ipsw.md and fixtures.
 *
 * The ID used to be DMAed at the moment the CPU wrote D08. Real hardware
 * writes it when the program runs, and 4.2.1 zeroes the buffer between the
 * two, so it saw no chip ("[NAND] findNandInfo: No NAND Detected"). 4.2.1's
 * program also reads 8 ID bytes per CE (FMDNUM 7, two words from 0x60/0x64)
 * where 3.1.3 reads 5 (FMDNUM 4, one word). Running the program gives each
 * build its own layout.
 *
 * Instruction: word0 = op << 24 | a << 16 | b, word1 = imm. r[] are the
 * sequencer's registers, FMC registers are offsets below 0xC00.
 *   00 end                      01 fmc[b] = imm
 *   02 fmc[b] = r[a]            03 r[a] = guest_le32[r[b]] (imm == 0)
 *   04 r[a] = reg[b] & imm      05 r[a] = imm
 *   06 r[a] = r[b] (imm == 0)   07 compatibility event wait (instant here)
 *   0a AND: imm ? r[b]&imm : r[a]&r[b]
 *   0b OR: imm ? r[b]|imm : r[a]|r[b]
 *   0c r[a] = r[b] + imm
 *   0d r[a] = r[b] - imm        13 nonzero imm: r[a] = r[b] << (imm & 31);
 *                              imm0: r[a] <<= r[b] for counts below32
 *   14 right shift16 for bit31-clear source only; other forms unmeasured
 *   0e if r[a] != 0 goto imm    17 if r[a] == 0 goto imm (byte offsets)
 *   11 mem32[r[b]] = r[a]
 * This lists implemented behavior, not a complete verified ISA.
 * Other sequencer writes to 0xDxx still have known gaps. Unsupported forms
 * stop with LOG_UNIMP. Instruction fetch, descriptor loads and opcode11
 * stores use checked little-endian AddressSpace transactions.
 *
 * NAND execution, event timing and completion remain separate incomplete
 * contracts. The CPU-side page model below still performs storage operations;
 * sequencer decoding does not establish actual NAND completion.
 *
 * FMC: FMCTRL0 (0x0) bits 1..8 select the chip enable, FMCMD (0x8) 0x90 is
 * READ ID and makes FMDATA 0x60/0x64 return the selected chip's ID bytes.
 * The flash is four Hynix dies (ID ad d5 14 b6, 0xb614d5ad, which both
 * builds' tables know); CE 4..7 are unpopulated and read 0.
 */
#define FMSS_CHIP_ID      0xb614d5adu
#define FMSS_CHIPS        4
#define FMSS_CHIP_BLOCKS  4096
#define FMSS_SCRIPT_STEPS 100000

static uint32_t fmss_var_read(IPodTouchFMSSState *s, uint32_t reg, bool *ok)
{
    switch (reg) {
    case FMSS_CINFO_TARGET_ADDR:   return s->reg_cinfo_target_addr;
    case FMSS_PAGES_IN_ADDR:       return s->reg_pages_in_addr;
    case FMSS_CS_BUF_ADDR:         return s->reg_cs_buf_addr;
    case FMSS_NUM_PAGES:           return s->reg_num_pages;
    case FMSS_PAGE_SPARE_OUT_ADDR: return s->reg_page_spare_out_addr;
    case FMSS_PAGES_OUT_ADDR:      return s->reg_pages_out_addr;
    case FMSS_CHUNKS_PER_PAGE:     return s->reg_chunks_per_page;
    case FMSS_CSGENRC:             return s->reg_csgenrc;
    case FMSS_SCRIPT_PARAM_D34:    return s->reg_script_param_d34;
    case FMSS_SCRIPT_PARAM_D38:    return s->reg_script_param_d38;
    case FMSS_SCRIPT_PARAM_D48:    return s->reg_script_param_d48;
    case FMSS_SCRIPT_PARAM_D4C:    return s->reg_script_param_d4c;
    case FMSS_SCRIPT_CSGENR15:     return s->reg_script_csgenr15;
    case FMSS_SCRIPT_SCRATCH_D3C:  return s->reg_script_scratch_d3c;
    case FMSS_SCRIPT_SCRATCH_D7C:  return s->reg_script_scratch_d7c;
    }
    *ok = false;
    return 0;
}

static bool fmss_script_erase(IPodTouchFMSSState *s, unsigned select, uint32_t row);

static void fmss_run_script(IPodTouchFMSSState *s)
{
    uint32_t r[32] = { 0 }, fmc[0x100 / 4] = { 0 };
    uint32_t pc = 0, cmd = 0;
    uint8_t id_fifo[8];
    unsigned id_fifo_size = 0, id_fifo_head = 0;

    if (!s->reg_cs_script) {
        return;
    }
    for (int step = 0; step < FMSS_SCRIPT_STEPS; step++) {
        uint8_t bytes[8];
        uint32_t address = s->reg_cs_script + pc;
        if (address_space_read(&address_space_memory, address,
                               MEMTXATTRS_UNSPECIFIED, bytes,
                               sizeof(bytes)) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "[fmss] instruction fetch at 0x%08x failed; "
                          "program stopped\n", address);
            return;
        }
        uint32_t insn[2] = { ldl_le_p(bytes), ldl_le_p(bytes + 4) };
        uint32_t op = insn[0] >> 24, a = (insn[0] >> 16) & 0x1f;
        uint32_t b = insn[0] & 0xffff, imm = insn[1];
        bool ok = true;
        pc += 8;
        fmss_script_trace("instruction", s->reg_cs_script, pc - 8,
                          insn[0], insn[1], s->reg_csgenrc);

        switch (op) {
        case 0x00:
            return;
        case 0x01:
        case 0x02:
            if (b == FMSS_PAGES_OUT_ADDR) {
                if (op == 2 && !imm) {
                    s->reg_pages_out_addr = r[a];
                } else {
                    ok = false; /* Only captured scalar register-write form. */
                }
            } else if (b == FMSS_PAGES_IN_ADDR) {
                if (op == 2 && !imm) {
                    s->reg_pages_in_addr = r[a];
                } else {
                    ok = false; /* Only captured scalar register-write form. */
                }
            } else if (b == FMSS_NUM_PAGES) {
                if (op == 2 && !imm) {
                    /* The stock erase program counts its block list down here. */
                    s->reg_num_pages = r[a];
                } else {
                    ok = false;
                }
            } else if (b == FMSS_CS_BUF_ADDR) {
                if (op == 2 && !imm) {
                    s->reg_cs_buf_addr = r[a];
                } else {
                    ok = false; /* Only captured descriptor-pointer writes. */
                }
            } else if (b == FMSS_SCRIPT_SCRATCH_D3C) {
                if (!imm && (op == 2 || !a)) {
                    /* Captured zero initializer or register-write form. */
                    s->reg_script_scratch_d3c = op == 1 ? 0 : r[a];
                } else {
                    ok = false;
                }
            } else if (b == FMSS_SCRIPT_CSGENR15 || b == FMSS_SCRIPT_SCRATCH_D7C) {
                if (op == 1 && b == FMSS_SCRIPT_SCRATCH_D7C) {
                    /* Stock initializer supplies the literal, not r[a]. */
                    s->reg_script_scratch_d7c = imm;
                } else if (op == 2 && !imm) {
                    if (b == FMSS_SCRIPT_CSGENR15) {
                        s->reg_script_csgenr15 = r[a];
                    } else {
                        s->reg_script_scratch_d7c = r[a];
                    }
                } else {
                    ok = false; /* Only the captured register-write form. */
                }
            } else if (b < 0xc00) {
                uint32_t v = op == 1 ? imm : r[a];
                fmss_script_trace(b < sizeof(fmc) ? "fmc_write" :
                                  "fmc_write_unmodeled", s->reg_cs_script,
                                  pc - 8, b,
                                  ((b >= 0x60 && b <= 0x68) || b >= sizeof(fmc)) ?
                                  0 : v, s->reg_csgenrc);
                if (b < sizeof(fmc)) {
                    fmc[b / 4] = v;
                }
                if (b == 0x8) {
                    /* BLOCK ERASE: 0x60, the row address in FMADDR0 (0x0C), 0xD0; the chip enable is FMCTRL0
                     * bits 1..8 (the stock kernel's erase program, one block per D0C/D10 entry). */
                    if (v == 0xd0 && cmd == 0x60 &&
                        !fmss_script_erase(s, (fmc[0] >> 1) & 0xff, fmc[0x0c / 4])) {
                        return;
                    }
                    cmd = v;
                    id_fifo_size = id_fifo_head = 0;
                } else if (b == 0x4 && v == 0xe2 && cmd == 0x90) {
                    /* READ ID actually receives DNUM+1 serial bytes before
                     * the window transfer. No register read fabricates data. */
                    unsigned sel = (fmc[0] >> 1) & 0xff;
                    unsigned ce = ctz32(sel);
                    if (fmc[0x30 / 4] < sizeof(id_fifo)) {
                        stl_le_p(id_fifo, ce < FMSS_CHIPS && sel == (1u << ce)
                                 ? FMSS_CHIP_ID : 0);
                        memset(id_fifo + 4, 0, 4);
                        id_fifo_size = fmc[0x30 / 4] + 1;
                        id_fifo_head = 0;
                    } else {
                        id_fifo_size = id_fifo_head = 0;
                    }
                } else if (b == 0x40 && (v & 0xf) == 1) {
                    /* A transmit: the stock write program loads the page's 12 spare bytes into FMDATA (0x60-0x68),
                     * writes 0xc1 here and waits for bit 0 to clear. The page itself moves CPU-side (write_nand_pages),
                     * so the bytes are already gone and busy clears at once. Left set, every write program polled it
                     * to FMSS_SCRIPT_STEPS on the vCPU thread. */
                    fmc[0x40 / 4] &= ~1u;
                } else if (b == 0x40 && (v & 0xf) == 2) {
                    unsigned count = v >> 4;
                    if (count && count <= sizeof(id_fifo) &&
                        count <= id_fifo_size - id_fifo_head) {
                        uint8_t window[8];
                        stl_le_p(window, fmc[0x60 / 4]);
                        stl_le_p(window + 4, fmc[0x64 / 4]);
                        memcpy(window, id_fifo + id_fifo_head, count);
                        id_fifo_head += count;
                        fmc[0x60 / 4] = ldl_le_p(window);
                        fmc[0x64 / 4] = ldl_le_p(window + 4);
                        /* Clear receive busy only after all requested bytes
                         * move. Unknown NAND/FIFO producers remain stalled. */
                        fmc[0x40 / 4] &= ~2u;
                    }
                }
            }
            /* 0xCxx writes (IRQ clear/mask, program length) stay with the
             * CPU-side model; the CPU sets the same values itself. */
            break;
        case 0x03: {
            uint8_t word[4];
            if (imm) {
                ok = false; /* No nonzero-immediate descriptor form observed. */
                break;
            }
            uint32_t address = r[b & 0x1f];
            fmss_script_trace("descriptor_read", s->reg_cs_script, pc - 8,
                              address, sizeof(word), s->reg_csgenrc);
            if (address_space_read(&address_space_memory, address,
                                   MEMTXATTRS_UNSPECIFIED, word,
                                   sizeof(word)) != MEMTX_OK) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "[fmss] descriptor read at 0x%08x failed; "
                              "program stopped\n", address);
                return;
            }
            r[a] = ldl_le_p(word);
            break;
        }
        case 0x04: {
            uint32_t v = 0;
            fmss_script_trace("register_read", s->reg_cs_script, pc - 8, b, imm, s->reg_csgenrc);
            if (b >= 0xd00) {
                v = fmss_var_read(s, b, &ok);
            } else if (b < sizeof(fmc)) {
                v = fmc[b / 4];
            }
            r[a] = v & imm;
            break;
        }
        case 0x05: r[a] = imm; break;
        case 0x06:
            if (imm) {
                ok = false; /* Only the observed register-copy form is known. */
            } else {
                r[a] = r[b & 0x1f];
            }
            break;
        case 0x07: break;
        case 0x0a:
            r[a] = imm ? (r[b & 0x1f] & imm) : (r[a] & r[b & 0x1f]);
            break;
        case 0x0b:
            r[a] = imm ? (r[b & 0x1f] | imm) : (r[a] | r[b & 0x1f]);
            break;
        case 0x0c: r[a] = r[b & 0x1f] + imm; break;
        case 0x0d: r[a] = r[b & 0x1f] - imm; break;
        case 0x13:
            if (imm) {
                r[a] = r[b & 0x1f] << (imm & 31);
            } else if (r[b & 0x1f] < 32) {
                r[a] <<= r[b & 0x1f];
            } else {
                ok = false; /* Register shift counts >=32 are unmeasured. */
            }
            break;
        case 0x14:
            if (imm != 16 || (r[b & 0x1f] & 0x80000000u)) {
                ok = false; /* Signedness and other shift forms unmeasured. */
            } else {
                r[a] = r[b & 0x1f] >> 16;
            }
            break;
        case 0x0e: if (r[a]) { pc = imm; } break;
        case 0x17: if (!r[a]) { pc = imm; } break;
        case 0x11: {
            uint8_t word[4];
            uint32_t address = r[b & 0x1f];
            stl_le_p(word, r[a]);
            fmss_script_trace("store", s->reg_cs_script, pc - 8,
                              address, sizeof(word), s->reg_csgenrc);
            if (address_space_write(&address_space_memory, address,
                                    MEMTXATTRS_UNSPECIFIED, word,
                                    sizeof(word)) != MEMTX_OK) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "[fmss] sequencer store at 0x%08x failed; "
                              "program stopped\n", address);
                return;
            }
            break;
        }
        default:
            ok = false;
            break;
        }
        if (!ok) {
            qemu_log_mask(LOG_UNIMP, "[fmss] program 0x%08x: op %08x %08x at +0x%x "
                          "not modeled; stopped\n", s->reg_cs_script,
                          insn[0], insn[1], pc - 8);
            return;
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "[fmss] program 0x%08x did not end\n",
                  s->reg_cs_script);
}

/*
 * Erased-block bookkeeping.
 *
 * The driver erases through a sequencer program (0x60, row, 0xD0), which
 * fmss_run_script carries out on physical images. Generated images relocate
 * writes to their logical home, so a physical erase means nothing there -- but
 * it certainly happens, because the FTL rewrites blocks that are fully
 * populated in the base image while only programming a handful of their pages.
 * Without modeling the erase, the pages the FTL did not rewrite still read
 * back as the base image's *old* contents instead of as erased flash, so on
 * the next boot the FTL's scan finds stale valid-looking data where it expects
 * clean pages.
 *
 * NAND cannot program a page without erasing its block first, so FMSS_ERASE infers
 * the erase from the write: the first time a block is programmed in the
 * overlay (and again whenever a page already present in the overlay is
 * reprogrammed) the whole block must have been erased just beforehand. We
 * record that as a marker file next to the pages so it survives a reboot, and
 * reads of unwritten pages in a marked block return erased flash rather than
 * falling through to the base image.
 */
static gpointer fmss_block_key(uint32_t cs, uint32_t block)
{
    return GUINT_TO_POINTER((cs << 24) | block);
}

/* Direct physical keys fit 32 bits. Ordered trees reuse QEMU's standard
 * VMState GTree serializer, including values that exist only in RAM. */
static gint fmss_key_compare(gconstpointer a, gconstpointer b, gpointer unused)
{
    uintptr_t left = (uintptr_t)a, right = (uintptr_t)b;
    return (left > right) - (left < right);
}

static void fmss_remember_erased(IPodTouchFMSSState *s, uint32_t cs, uint32_t block)
{
    uint8_t present = 1;
    g_tree_replace(s->erased_blocks, fmss_block_key(cs, block),
                   g_memdup2(&present, sizeof(present)));
}

static void fmss_block_marker_path(IPodTouchFMSSState *s, uint32_t cs,
                                   uint32_t block, char *buf, size_t len)
{
    snprintf(buf, len, "%s/cs%d/blk%u.erased", s->nand_overlay, cs, block);
}

static bool fmss_block_is_erased(IPodTouchFMSSState *s, uint32_t cs, uint32_t block)
{
    char marker[1152];

    if (!s->nand_overlay || !(fmss_erase_on() || fmss_physical())) {
        return false;
    }
    if (g_tree_lookup(s->erased_blocks, fmss_block_key(cs, block))) {
        return true;
    }
    fmss_block_marker_path(s, cs, block, marker, sizeof(marker));
    if (g_file_test(marker, G_FILE_TEST_EXISTS)) {
        fmss_remember_erased(s, cs, block);
        return true;
    }
    return false;
}

/* Host persistence failure is fatal to this session, even after reset. */
static bool fmss_io_failed;

bool ipod_touch_fmss_io_failed(void)
{
    return qatomic_read(&fmss_io_failed);
}

/* A request, as a vCPU thread's vm_stop makes: the transfer that fails runs in a coroutine (fmss_transfer). */
static void fmss_stop(void)
{
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_IO_ERROR);
}

/* Stop before acknowledging writes that did not reach the host filesystem. */
static bool fmss_io_error(const char *path, int err)
{
    qatomic_set(&fmss_io_failed, true);
    error_report("FMSS: cannot persist %s: %s; VM stopped", path, strerror(err));
    fmss_stop();
    return false;
}

/* Drop every overlay page of a block and mark it erased. */
static bool fmss_erase_block(IPodTouchFMSSState *s, uint32_t cs, uint32_t block)
{
    char path[1152], tmp[1200];
    uint32_t first = block * NAND_PAGES_PER_BLOCK;

    /*
     * Marker FIRST. The pages and the marker together say "this block is
     * erased"; with the pages removed and no marker, reads fall through to the
     * pristine BASE image and serve its stale contents in the middle of a live
     * volume -- valid-looking bytes, which is the worst kind of wrong. Writing
     * the marker first can only cost a block that reads back as erased, which
     * is what the guest asked for anyway.
     */
    snprintf(path, sizeof(path), "%s/cs%d", s->nand_overlay, cs);
    if (g_mkdir_with_parents(path, 0755) != 0) {
        return fmss_io_error(path, errno);
    }
    fmss_block_marker_path(s, cs, block, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return fmss_io_error(path, errno);
    }
    int err = 0;
    if (fflush(f) != 0 || fsync(fileno(f)) != 0) {
        err = errno;
    }
    if (fclose(f) != 0 && !err) {
        err = errno;
    }
    if (err) {
        remove(tmp);
        return fmss_io_error(path, err);
    }
    if (rename(tmp, path) != 0) {
        err = errno;
        remove(tmp);
        return fmss_io_error(path, err);
    }

    /* ponytail: multi-file erase can stop partway; journal blocks if atomic
     * crash recovery is needed. Never acknowledge a partial erase. */
    for (uint32_t p = first; p < first + NAND_PAGES_PER_BLOCK; p++) {
        snprintf(path, sizeof(path), "%s/cs%d/%u.page", s->nand_overlay, cs, p);
        if (remove(path) != 0 && errno != ENOENT) {
            return fmss_io_error(path, errno);
        }
        if (s->overlay_pages) {
            g_hash_table_remove(s->overlay_pages, fmss_block_key(cs, p));
        }
        if (s->phys_pages) {
            g_tree_remove(s->phys_pages, fmss_block_key(cs, p));
        }
    }

    fmss_remember_erased(s, cs, block);
    return true;
}

/* A BLOCK ERASE the sequencer issued: `select` is FMCTRL0's chip-enable bits, `row` the page address. Only
 * physical images erase; generated images keep writes at their logical home, where a physical block means
 * nothing. False stops the program (the host could not persist the erase). */
static bool fmss_script_erase(IPodTouchFMSSState *s, unsigned select, uint32_t row)
{
    unsigned ce = ctz32(select | 0x100);
    uint32_t block = row / NAND_PAGES_PER_BLOCK;

    if (!fmss_physical() || (!s->nand_overlay && !s->image)) {
        return true;
    }
    if (ce >= FMSS_CHIPS || select != (1u << ce) || block >= 4096) {
        qemu_log_mask(LOG_GUEST_ERROR, "[fmss] erase of row 0x%x on chip select 0x%x ignored\n", row, select);
        return true;
    }
    if (s->image) {
        int result = nand_image_erase(s->image, ce, block);
        for (uint32_t p = block * NAND_PAGES_PER_BLOCK; p < (block + 1) * NAND_PAGES_PER_BLOCK; p++) {
            g_tree_remove(s->phys_pages, fmss_block_key(ce, p));
        }
        return result < 0 ? fmss_io_error(s->nand_path, -result) : true;
    }
    return fmss_erase_block(s, ce, block);
}

/*
 * Load one physical page (data + spare) into the caller buffers. When a
 * writable overlay is configured it takes precedence over the read-only base
 * image (copy-on-write); a page present in neither reads back as a blank/erased
 * page, exactly as the original read-only model did.
 */
#ifdef __EMSCRIPTEN__
/* For the iPod kept between visits (spike-keep.c), which writes only the pages programmed since it was kept last: an app
 * of 50 MB is more than 100 here. Each record is a page's key and its bytes; FMSS_KEPT_NONE: what came before is gone. */
#define FMSS_KEPT_NONE UINT32_MAX
static GHashTable *fmss_unkept;
static GTree *fmss_apart;

/* In the browser every page programmed is in the page's memory already: in the image, where its logical block lives. Here
 * it only needs to be known where, for as long as that page of the image has nothing newer; then it goes to phys_pages. */
typedef struct FMSSAtHome {
    uint32_t home;          /* fmss_block_key */
    uint8_t spare[0xc];     /* the guest's, which the image has not */
} FMSSAtHome;
static GHashTable *fmss_at_home;    /* by the address it was programmed to */
static GHashTable *fmss_lodgers;    /* that address, by home */

static void fmss_at_home_none(void)
{
    if (fmss_at_home) {
        g_hash_table_destroy(fmss_at_home);
        g_hash_table_destroy(fmss_lodgers);
    }
    fmss_at_home = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    fmss_lodgers = g_hash_table_new(NULL, NULL);
}

static void fmss_leave_home(gpointer key)
{
    FMSSAtHome *at = fmss_at_home ? g_hash_table_lookup(fmss_at_home, key) : NULL;

    if (at) {
        gpointer home = GUINT_TO_POINTER(at->home);
        if (g_hash_table_lookup(fmss_lodgers, home) == key) {   /* not one that a kept iPod's records named first */
            g_hash_table_remove(fmss_lodgers, home);
        }
        g_hash_table_remove(fmss_at_home, key);
    }
}

static void fmss_stay_home(IPodTouchFMSSState *s, gpointer key, FMSSAtHome at)
{
    if (!fmss_at_home) {
        fmss_at_home_none();
    }
    fmss_leave_home(key);
    g_tree_remove(s->phys_pages, key);
    g_hash_table_insert(fmss_at_home, key, g_memdup2(&at, sizeof(at)));
    g_hash_table_insert(fmss_lodgers, GUINT_TO_POINTER(at.home), key);
    if (fmss_unkept) g_hash_table_add(fmss_unkept, key);
}

static bool fmss_read_home(IPodTouchFMSSState *s, gpointer key, uint8_t *data, uint8_t *spare)
{
    const FMSSAtHome *at = fmss_at_home ? g_hash_table_lookup(fmss_at_home, key) : NULL;
    uint8_t record[NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE];
    int result;

    if (!at) {
        return false;
    }
    result = nand_image_read(s->image, at->home >> 24, at->home & 0xffffff, record);
    if (result < 0) {
        return fmss_io_error(s->nand_path, -result);
    }
    memcpy(data, record, NAND_BYTES_PER_PAGE);
    memset(spare, 0, NAND_BYTES_PER_SPARE);
    memcpy(spare, at->spare, sizeof(at->spare));
    return true;
}
#endif

/* Record a page programmed at its physical address, so it reads back there. */
static void fmss_remember_physical(IPodTouchFMSSState *s, uint32_t cs,
                                   uint32_t page_nr, const uint8_t *data,
                                   const uint8_t *spare)
{
    uint8_t *slot = g_malloc(NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE);
    memcpy(slot, data, NAND_BYTES_PER_PAGE);
    memcpy(slot + NAND_BYTES_PER_PAGE, spare, NAND_BYTES_PER_SPARE);
#ifdef __EMSCRIPTEN__
    fmss_leave_home(fmss_block_key(cs, page_nr));
#endif
    g_tree_replace(s->phys_pages, fmss_block_key(cs, page_nr), slot);
#ifdef __EMSCRIPTEN__
    if (fmss_unkept) g_hash_table_add(fmss_unkept, fmss_block_key(cs, page_nr));
#endif
}

static bool fmss_recall_physical(IPodTouchFMSSState *s, uint32_t cs,
                                 uint32_t page_nr, uint8_t *data, uint8_t *spare)
{
    if (!s->phys_pages) {
        return false;
    }

#ifdef __EMSCRIPTEN__
    if (fmss_read_home(s, fmss_block_key(cs, page_nr), data, spare)) {
        return true;
    }
#endif
    const uint8_t *slot = g_tree_lookup(s->phys_pages,
                                              fmss_block_key(cs, page_nr));
    if (!slot) {
        return false;
    }
    memcpy(data, slot, NAND_BYTES_PER_PAGE);
    memcpy(spare, slot + NAND_BYTES_PER_PAGE, NAND_BYTES_PER_SPARE);
    return true;
}

#ifdef __EMSCRIPTEN__
/* The image's page at HOME is about to be written: the one that lives there goes to phys_pages. */
static void fmss_move_out(IPodTouchFMSSState *s, gpointer home)
{
    uint8_t data[NAND_BYTES_PER_PAGE], spare[NAND_BYTES_PER_SPARE];
    gpointer key;

    if (fmss_lodgers && g_hash_table_lookup_extended(fmss_lodgers, home, NULL, &key) && fmss_read_home(s, key, data, spare)) {
        fmss_remember_physical(s, GPOINTER_TO_UINT(key) >> 24, GPOINTER_TO_UINT(key) & 0xffffff, data, spare);
    }
}
#endif

static void fmss_load_page_inner(IPodTouchFMSSState *s, uint32_t cs,
                                 uint32_t page_nr, uint8_t *data,
                                 uint8_t *spare);
static void fmss_fix_generated_free_pool(IPodTouchFMSSState *s, uint32_t cs,
                                         uint32_t page, uint8_t *data,
                                         const uint8_t *spare);

/*
 * Time every page read. Split from the body so the accounting cannot miss one
 * of the several early returns -- the blank-page and recall paths both return
 * before the file is ever opened.
 */
static void fmss_load_page(IPodTouchFMSSState *s, uint32_t cs, uint32_t page_nr,
                           uint8_t *data, uint8_t *spare)
{
    int64_t t0;

    if (!fmss_stats_on()) {
        fmss_load_page_inner(s, cs, page_nr, data, spare);
        fmss_fix_generated_free_pool(s, cs, page_nr, data, spare);
        return;
    }
    t0 = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    fmss_load_page_inner(s, cs, page_nr, data, spare);
    fmss_fix_generated_free_pool(s, cs, page_nr, data, spare);
    fmss_stats.ns += qemu_clock_get_ns(QEMU_CLOCK_HOST) - t0;
    fmss_stats.reads++;
    fmss_stats_report();
}

/*
 * Map a packed base image, if that is what nand= points at.
 *
 * Serving the base NAND from a directory costs an fopen/fread/fclose per 4 KB
 * the guest reads -- three syscalls for every page of every file it opens, on
 * the vCPU thread. Packed (imgtools/pack_nand.py) the whole base is one
 * mapping and a read is a memcpy. Falls back silently: a directory still
 * works, just slower.
 */
static void fmss_try_map_packed(IPodTouchFMSSState *s)
{
    static const char magic[8] = "ITNAND01";
    struct stat st;
    const uint8_t *p;
    uint32_t page_size, spare_size;
    size_t index_bytes;
    int fd;

    if (!s->nand_path || stat(s->nand_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return;                       /* a directory, or nothing: legacy path */
    }

#ifdef _WIN32
    HANDLE fh = CreateFileA(s->nand_path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) {
        return;
    }
    HANDLE mh = CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(fh);
    if (!mh) {
        return;
    }
    p = MapViewOfFile(mh, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mh);
    if (!p) {
        return;
    }
#define FMSS_UNMAP(ptr, sz) UnmapViewOfFile(ptr)
#else
    fd = open(s->nand_path, O_RDONLY);
    if (fd < 0) {
        return;
    }
    p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);                        /* the mapping keeps its own reference */
    if (p == MAP_FAILED) {
        return;
    }
#define FMSS_UNMAP(ptr, sz) munmap((void *)(ptr), (sz))
#endif

    if ((size_t)st.st_size < 24 || memcmp(p, magic, sizeof(magic)) != 0) {
        fprintf(stderr, "[fmss] %s is not a packed NAND image\n", s->nand_path);
        FMSS_UNMAP(p, st.st_size);
        return;
    }

    page_size = ldl_le_p(p + 8);
    spare_size = ldl_le_p(p + 12);
    if (page_size != NAND_BYTES_PER_PAGE || spare_size != NAND_BYTES_PER_SPARE) {
        fprintf(stderr, "[fmss] %s has %u+%u byte pages, expected %u+%u\n",
                s->nand_path, page_size, spare_size,
                NAND_BYTES_PER_PAGE, NAND_BYTES_PER_SPARE);
        FMSS_UNMAP(p, st.st_size);
        return;
    }

    s->packed_num_cs = ldl_le_p(p + 16);
    s->packed_pages_per_cs = ldl_le_p(p + 20);
    index_bytes = (size_t)s->packed_num_cs * s->packed_pages_per_cs * 4;

    /*
     * Every bound below comes out of the file, so the file has to be checked
     * against itself. Only the 24-byte header was validated before: a
     * truncated or half-written image (an interrupted copy, a full disk) still
     * passed the magic check, and the first guest page read then indexed past
     * the mapping and took SIGBUS -- the whole app, during boot, with nothing
     * to suggest the image was the problem.
     */
    if (index_bytes > (size_t)st.st_size - 24) {
        fprintf(stderr, "[fmss] packed NAND %s is truncated (index wants %zu of "
                "%zu bytes); ignoring it\n", s->nand_path, index_bytes,
                (size_t)st.st_size - 24);
        FMSS_UNMAP(p, st.st_size);
        return;
    }
#undef FMSS_UNMAP

    s->packed = p;
    s->packed_size = st.st_size;
    s->packed_index = (const uint32_t *)(p + 24);
    s->packed_records = p + 24 + index_bytes;
    s->packed_record_count = ((size_t)st.st_size - 24 - index_bytes)
                             / (NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE);

    fprintf(stderr, "[fmss] mapped packed NAND %s (%u cs x %u pages, %zu MiB)\n",
            s->nand_path, s->packed_num_cs, s->packed_pages_per_cs,
            s->packed_size >> 20);
}

typedef enum FMSSPackedRead {
    FMSS_PACKED_INVALID,
    FMSS_PACKED_HOLE,
    FMSS_PACKED_DATA,
} FMSSPackedRead;

/* Identify present data, a valid hole, or an invalid address/record. */
static FMSSPackedRead fmss_packed_page(IPodTouchFMSSState *s, uint32_t cs,
                                      uint32_t page_nr, uint8_t *data,
                                      uint8_t *spare)
{
    const uint8_t *rec;
    uint32_t slot;

    if (!s->packed || cs >= s->packed_num_cs ||
        page_nr >= s->packed_pages_per_cs) {
        return FMSS_PACKED_INVALID;
    }

    slot = ldl_le_p(&s->packed_index[(size_t)cs * s->packed_pages_per_cs + page_nr]);
    if (slot == 0) {
        return FMSS_PACKED_HOLE; /* legitimate absent page */
    }
    /* The slot number is file data too, and it is the one that becomes a
     * pointer. Out of range means the image disagrees with itself. */
    if (slot > s->packed_record_count) {
        qemu_log_mask(LOG_GUEST_ERROR, "[fmss] packed slot %u past the end of "
                      "the image (%zu records); using legacy fallback\n",
                      slot, s->packed_record_count);
        return FMSS_PACKED_INVALID;
    }

    rec = s->packed_records +
          (size_t)(slot - 1) * (NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE);
    memcpy(data, rec, NAND_BYTES_PER_PAGE);
    memcpy(spare, rec + NAND_BYTES_PER_PAGE, NAND_BYTES_PER_SPARE);
    return FMSS_PACKED_DATA;
}

/*
 * Index the overlay once, so misses never reach the filesystem.
 *
 * Built by listing the directories rather than by remembering what this session
 * wrote, because the overlay persists across runs -- the pages that matter most
 * are the ones a previous boot left behind.
 */
static void fmss_overlay_index(IPodTouchFMSSState *s)
{
    uint32_t cs;

    if (s->overlay_indexed || !s->nand_overlay) {
        return;
    }
    s->overlay_indexed = true;
    s->overlay_pages = g_hash_table_new(g_direct_hash, g_direct_equal);

    for (cs = 0; cs < 4; cs++) {
        char dir[1088];
        const gchar *name;
        GDir *d;

        snprintf(dir, sizeof(dir), "%s/cs%u", s->nand_overlay, cs);
        d = g_dir_open(dir, 0, NULL);
        if (!d) {
            continue;
        }
        while ((name = g_dir_read_name(d))) {
            char *end;
            unsigned long page = strtoul(name, &end, 10);

            if (end != name && g_str_equal(end, ".page")) {
                g_hash_table_add(s->overlay_pages,
                                 fmss_block_key(cs, (uint32_t)page));
            }
        }
        g_dir_close(d);
    }
}

static bool fmss_overlay_has(IPodTouchFMSSState *s, uint32_t cs, uint32_t page_nr)
{
    fmss_overlay_index(s);
    return s->overlay_pages &&
           g_hash_table_contains(s->overlay_pages, fmss_block_key(cs, page_nr));
}

/* Stored spare is the current 64-byte controller metadata projection,
 * not the chip's complete raw OOB/ECC layout. Only a legitimate hole or
 * erased block receives physical erased bytes; corrupt packed fallbacks
 * retain their existing synthetic encoding until an explicit error policy. */
static void fmss_blank_page(uint8_t *data, uint8_t *spare, bool erased)
{
    bool physical_erased = erased && fmss_physical();
    int fill = physical_erased ? 0xff : 0;
    memset(data, fill, NAND_BYTES_PER_PAGE);
    memset(spare, fill, NAND_BYTES_PER_SPARE);
    if (!physical_erased) {
        ((uint32_t *)spare)[2] = 0x00FF00FF;
    }
}

/* All ones in the data and the 12 metadata bytes the driver sees: what the ECC engine calls clean. */
static bool fmss_page_erased(const uint8_t *data, const uint8_t *spare)
{
    for (unsigned i = 0; i < NAND_BYTES_PER_PAGE; i++) {
        if (data[i] != 0xff) {
            return false;
        }
    }
    for (unsigned i = 0; i < 0xc; i++) {
        if (spare[i] != 0xff) {
            return false;
        }
    }
    return true;
}

static void fmss_load_page_inner(IPodTouchFMSSState *s, uint32_t cs,
                                 uint32_t page_nr, uint8_t *data,
                                 uint8_t *spare)
{
    char filename[1088];
    FILE *f = NULL;
    bool from_overlay = false;
    bool open_failed = false, base_absent = false;

    /*
     * A page programmed in this session reads back as programmed, whatever the
     * base image holds at that physical address. Without this the FTL reads its
     * own freshly written page and gets an unrelated file, so anything written
     * and then read before the next boot -- an .ipa staged by installd, most
     * visibly -- comes back as garbage.
     */
    if (fmss_recall_physical(s, cs, page_nr, data, spare)) {
        fmss_stats.recall++;
        if (fmss_rtrace()) {
            TRACE_PRINTF(trace_ipod_touch_fmss_read_log, "RP cs=%u page=%u", cs, page_nr);
        }
        return;
    }

    if (s->image) {
        uint8_t record[NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE];
        int result = nand_image_read(s->image, cs, page_nr, record);
        if (result < 0) {
            /* As an unreadable page file: the permissive blank, never presented as erased flash. */
            error_report("FMSS: cannot read cs%u page %u of %s: %s", cs, page_nr, s->nand_path, strerror(-result));
            fmss_blank_page(data, spare, false);
            return;
        }
        memcpy(data, record, NAND_BYTES_PER_PAGE);
        memcpy(spare, record + NAND_BYTES_PER_PAGE, NAND_BYTES_PER_SPARE);
        fmss_stats.base++;
        if (fmss_usedspare() && ((uint32_t *)spare)[2] == 0x00FF00FF) {
            ((uint32_t *)spare)[2] = 0xFFFF40FF;
        }
        return;
    }

    if (s->nand_overlay && fmss_overlay_has(s, cs, page_nr)) {
        snprintf(filename, sizeof(filename), "%s/cs%d/%d.page", s->nand_overlay, cs, page_nr);
        f = fopen(filename, "rb");
        if (!f && errno != ENOENT) {
            open_failed = true;
        }
        from_overlay = (f != NULL);
        if (from_overlay) { fmss_stats.overlay++; }
        if (f && fmss_rtrace()) {
            TRACE_PRINTF(trace_ipod_touch_fmss_read_log, "RH cs=%u page=%u", cs, page_nr);
        }
    }
    bool known_erased = !f &&
        fmss_block_is_erased(s, cs, page_nr / NAND_PAGES_PER_BLOCK);
    if (!f && !known_erased) {
        if (s->packed) {
            FMSSPackedRead result = fmss_packed_page(s, cs, page_nr, data, spare);
            if (result == FMSS_PACKED_DATA) {
                fmss_stats.base++;
                /* The two diagnostics below only ever rewrite the spare of a
                 * base-image page, and both are off unless asked for. */
                if (fmss_usedspare() &&
                    ((uint32_t *)spare)[2] == 0x00FF00FF) {
                    ((uint32_t *)spare)[2] = 0xFFFF40FF;
                }
                return;
            }
            fmss_stats.blank++;
            /* Preserve the existing invalid-image fallback pending a
             * separate corruption/error contract. It is not erased flash. */
            fmss_blank_page(data, spare, !open_failed && result == FMSS_PACKED_HOLE);
            return;
        }
        snprintf(filename, sizeof(filename), "%s/cs%d/%d.page", s->nand_path, cs, page_nr);
        f = fopen(filename, "rb");
        if (!f) {
            base_absent = errno == ENOENT;
            open_failed |= !base_absent;
        }
        if (f) { fmss_stats.base++; }
    }

    if (!f) {
        fmss_stats.blank++;
        /* Non-absence open errors retain the previous permissive fallback.
         * Do not disguise inaccessible overlay/base data as erased NAND. */
        fmss_blank_page(data, spare, !open_failed && (known_erased || base_absent));
        return;
    }
    /* A short read is tolerated, but the tail MUST be zeroed: these buffers are
     * reused across pages, so leaving it would serve the previous page's bytes
     * as the missing half of this one -- a plausible-looking frankenpage in the
     * middle of a live filesystem. */
    size_t got = fread(data, 1, NAND_BYTES_PER_PAGE, f);
    if (got != NAND_BYTES_PER_PAGE) {
        memset(data + got, 0, NAND_BYTES_PER_PAGE - got);
    }
    got = fread(spare, 1, NAND_BYTES_PER_SPARE, f);
    if (got != NAND_BYTES_PER_SPARE) {
        memset(spare + got, 0, NAND_BYTES_PER_SPARE - got);
    }
    fclose(f);

    /* Diagnostic: every page of the reference image carries the emulator's own
     * "clean" marker in its spare, so the guest FTL believes the whole device
     * is free and happily allocates new writes on top of pages that are still
     * live. Claim occupied pages are programmed instead, and see whether the
     * allocator then steers around them. */
    if (!from_overlay && fmss_usedspare()) {
        if (((uint32_t *)spare)[2] == 0x00FF00FF) {
            ((uint32_t *)spare)[2] = 0xFFFF40FF;
        }
    }

    /* Diagnostic: serve the base image's spare metadata even for overlay
     * pages, to test whether the persisted FTL metadata is what breaks the
     * next boot. */
    if (from_overlay && fmss_basespare()) {
        snprintf(filename, sizeof(filename), "%s/cs%d/%d.page", s->nand_path, cs, page_nr);
        FILE *bf = fopen(filename, "rb");
        memset(spare, 0, NAND_BYTES_PER_SPARE);
        if (bf) {
            if (fseek(bf, NAND_BYTES_PER_PAGE, SEEK_SET) == 0) {
                if (fread(spare, 1, NAND_BYTES_PER_SPARE, bf) != NAND_BYTES_PER_SPARE) { }
            }
            fclose(bf);
        } else {
            ((uint32_t *)spare)[2] = 0x00FF00FF;
        }
    }
}

/*
 * Where the *generated* NAND image puts a filesystem block.
 *
 * `nand=` is not a dump of real flash. It is a synthetic image built by laying
 * a single HFSX volume (SugarBowl5F138.N72OS, 4096-byte allocation blocks,
 * 128000 of them) out across the four chip-selects with a fixed formula, and
 * every page carries the same placeholder spare, so the guest FTL believes the
 * whole device is free. Reads work because the FTL's mapping for the pristine
 * image is exactly this formula.
 *
 * Writes do not, because the FTL is log-structured: it programs each page to a
 * freshly allocated physical page, which here is still holding another file's
 * data. Persisting at that physical address corrupts the image -- measurably
 * so: it rewrites system frameworks (CoreAudio, AudioCodecs, aosnotifyd, ...)
 * and never touches /private/var, which is the opposite of what a first boot
 * should do.
 *
 * The destination the FTL actually intends is in the spare: its first word is
 * the logical page number, and `logical = block + 3` -- the same +3 that
 * appears in the layout formula. That was pinned down by content-anchoring 22
 * written pages against the pristine volume, and confirmed end to end: placing
 * the pages at their logical blocks yields a volume whose only changes are
 * /private/var/run/{configd.pid,lockdown,SCHelper,utmpx}, SpringBoard's and
 * mobile installation's plists, and Library/Keychains/TrustStore.sqlite3.
 *
 * So translate back into the generated layout on the way out. Returns false
 * for logical numbers outside the volume, which are FTL bookkeeping rather
 * than filesystem blocks and are meaningless once the indirection is undone.
 */
/*
 * How much of the flash the volume actually covers.
 *
 * The layout formula below is periodic and addresses erase blocks 2..4094 of
 * every chip-select -- the whole 8 GiB the part table gives chip id
 * 0xb614d5ad -- but a given image only *contains* a volume of a particular
 * size, and a write past its end is FTL bookkeeping rather than a filesystem
 * block. That boundary is a property of the image, so read it out of the
 * image: logical block 2 is the GPT's one-entry partition array, and the
 * entry's ending LBA is the last block of disk0s1.
 *
 * Falls back to the original image's 128000 if the GPT cannot be read, which
 * is what this was hardcoded to before.
 */
#define NAND_DEFAULT_TOTAL_BLOCKS 128000
#define NAND_MAX_TOTAL_BLOCKS     2090000  /* keeps eb clear of block 4095 */

static uint32_t fmss_total_blocks(IPodTouchFMSSState *s)
{
    char path[1088];
    uint8_t ent[NAND_BYTES_PER_PAGE], spare[NAND_BYTES_PER_SPARE];
    FILE *f;
    bool got = false;

    if (s->total_blocks) {
        return s->total_blocks;
    }
    s->total_blocks = NAND_DEFAULT_TOTAL_BLOCKS;

    /* logical 2 is cs2 page 256 under the formula below */
    if (s->image) {
        uint8_t record[NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE];
        got = nand_image_read(s->image, 2, 256, record) == 0;
        memcpy(ent, record, sizeof(ent));
    } else if (s->packed) {
        got = fmss_packed_page(s, 2, 256, ent, spare) == FMSS_PACKED_DATA;
    } else {
        snprintf(path, sizeof(path), "%s/cs2/256.page", s->nand_path);
        f = fopen(path, "rb");
        if (f) {
            got = fread(ent, 1, 0x30, f) == 0x30;
            fclose(f);
        }
    }
    if (got) {
        uint64_t start = ldq_le_p(ent + 0x20);
        uint64_t end = ldq_le_p(ent + 0x28);
        if (start == 3 && end > start && end - start < NAND_MAX_TOTAL_BLOCKS) {
            s->total_blocks = end - start + 1;
            s->total_blocks_from_gpt = true;
        }
    }
    return s->total_blocks;
}

/* The legacy generated image has an identity block map (LBN n -> VBN n+1),
 * but copied a factory free list containing VBNs 3..22. Those blocks already
 * contain system files. After a large install, phys_pages correctly returns
 * newly programmed IPA data there, corrupting reads of the original files.
 * Keep the pool outside the entire GPT volume, including its currently free
 * filesystem blocks. One VBN is 1024 pages: four chips, two 128-page planes.
 *
 * This is a compatibility correction to the known synthetic FTL context, not
 * a change to real NAND behavior. Physical images and updated/live contexts
 * are left alone. The image on disk is unchanged; reset reapplies the same
 * pool while the generated logical write-back preserves the filesystem.
 */
static void fmss_fix_generated_free_pool(IPodTouchFMSSState *s, uint32_t cs,
                                         uint32_t page, uint8_t *data,
                                         const uint8_t *spare)
{
    if (cs != 3 || page != 255 || fmss_physical() || spare[9] != 0x43 ||
        ldl_le_p(data) != 0 || ldl_le_p(data + 4) != 0 ||
        ldl_le_p(data + 8) != 20 || lduw_le_p(data + 12) != 0 ||
        ldl_le_p(data + 2040) != 0x46560000 ||
        ldl_le_p(data + 2044) != 0xb9a9ffff) {
        return;
    }
    for (unsigned i = 0; i < 20; i++) {
        if (lduw_le_p(data + 14 + i * 2) != i + 3) {
            return;
        }
    }
    uint32_t first = MAX(23, (fmss_total_blocks(s) + 3 + 1023) / 1024 + 1);
    if (!s->total_blocks_from_gpt) {
        fmss_io_error("generated NAND free pool requires a valid GPT", EINVAL);
        return;
    }
    /* Leave the reserved final physical erase block outside the pool. */
    if (first + 20 > 2047) {
        fmss_io_error("generated NAND has no room for a disjoint FTL free pool", EINVAL);
        return;
    }
    for (unsigned i = 0; i < 20; i++) {
        stw_le_p(data + 14 + i * 2, first + i);
    }
    fprintf(stderr, "[fmss] generated FTL free pool %u..%u (outside %u filesystem pages)\n",
            first, first + 19, fmss_total_blocks(s));
}

static bool fmss_generated_layout(IPodTouchFMSSState *s, uint32_t logical,
                                  uint32_t *cs, uint32_t *page)
{
    if (logical < 3 || (logical - 3) >= fmss_total_blocks(s)) {
        return false;
    }
    /* logical == block + 3, so these are just its quotient and remainder */
    uint32_t r = logical / 4;
    uint32_t eb = 2 * (r / 256) + 2 + (r % 2);
    *cs = logical % 4;
    *page = eb * 128 + (r % 256) / 2;
    return true;
}

/* Store one physical page (data + spare) into the overlay, atomically. */
static bool fmss_store_page(IPodTouchFMSSState *s, uint32_t cs, uint32_t page_nr,
                            const uint8_t *data, const uint8_t *spare)
{
    char dir[1088], filename[1152], tmp[1200];
    uint32_t block = page_nr / NAND_PAGES_PER_BLOCK;

    if (s->image) {
        /* In place: the kernel's page cache keeps it through a killed process, and a VM stop flushes it. */
        uint8_t record[NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE];
        memcpy(record, data, NAND_BYTES_PER_PAGE);
        memcpy(record + NAND_BYTES_PER_PAGE, spare, NAND_BYTES_PER_SPARE);
        int result = nand_image_write(s->image, cs, page_nr, record);
        return result < 0 ? fmss_io_error(s->nand_path, -result) : true;
    }

    snprintf(dir, sizeof(dir), "%s/cs%d", s->nand_overlay, cs);
    if (g_mkdir_with_parents(dir, 0755) != 0) {
        return fmss_io_error(dir, errno);
    }
    snprintf(filename, sizeof(filename), "%s/%d.page", dir, page_nr);
    snprintf(tmp, sizeof(tmp), "%s/.%d.page.tmp", dir, page_nr);

    /*
     * The rename below is what makes a page store atomic, but a rename only
     * orders the *name*: without an fsync the directory entry can reach the
     * host filesystem while the bytes behind it have not, so a host crash or a
     * SIGKILL leaves a short or empty N.page shadowing the good base-image page
     * underneath it. And an unchecked fwrite renames a truncated page over a
     * correct one even with no crash at all -- a full host disk was enough.
     * This is the guest's only durable storage; both cases lose user data.
     */
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return fmss_io_error(tmp, errno);
    }
    int err = 0;
    if (fwrite(data, 1, NAND_BYTES_PER_PAGE, f) != NAND_BYTES_PER_PAGE ||
        fwrite(spare, 1, NAND_BYTES_PER_SPARE, f) != NAND_BYTES_PER_SPARE ||
        fflush(f) != 0 || fsync(fileno(f)) != 0) {
        err = errno ? errno : EIO;
    }
    if (fclose(f) != 0 && !err) {
        err = errno;
    }
    if (err) {
        remove(tmp);
        return fmss_io_error(tmp, err);
    }

    /* Stage the new page before an inferred erase can remove old data. */
    if (fmss_erase_on() &&
        (!fmss_block_is_erased(s, cs, block) ||
         g_file_test(filename, G_FILE_TEST_EXISTS)) &&
        !fmss_erase_block(s, cs, block)) {
        remove(tmp);
        return false;
    }
    if (rename(tmp, filename) != 0) {
        err = errno;
        remove(tmp);
        return fmss_io_error(filename, err);
    }
    /*
     * DETECTION, not a fix. Reads consult phys_pages (pages the guest
     * programmed this session, remembered at the address it programmed
     * them to) BEFORE the overlay, and nothing invalidates an entry when a
     * later store lands on those same coordinates -- so in principle a
     * stale cached page can shadow a newer overlay write forever.
     *
     * Whether that is reachable depends on the FTL's allocation colliding
     * with fmss_generated_layout's relocation target, which is not obvious
     * either way. Removing the entry here would "fix" it and would ALSO
     * break the invariant the cache exists for -- the FTL must read back
     * what it programmed at an address, and a different logical block now
     * living there on disk is not that. So: count it, and only act if a
     * real session ever hits it. -trace ipod_touch_fmss_shadow_log prints each one.
     */
    if (s->phys_pages &&
        g_tree_lookup(s->phys_pages, fmss_block_key(cs, page_nr))) {
        fmss_stats.shadowed++;
        if (trace_event_get_state_backends(TRACE_IPOD_TOUCH_FMSS_SHADOW_LOG)) {
            TRACE_PRINTF(trace_ipod_touch_fmss_shadow_log, "[fmss] store cs=%u page=%u lands on a page this "
                    "session programmed there (%llu so far)\n",
                    cs, page_nr, (unsigned long long)fmss_stats.shadowed);
        }
    }
    fmss_overlay_index(s);
    if (s->overlay_pages) {
        g_hash_table_add(s->overlay_pages, fmss_block_key(cs, page_nr));
    }
    return true;
}

/* Four chips, 4096 erase blocks per chip. This is a sanity bound, not a
 * transfer size: real file writes exceed 512 pages in a single script. */
#define FMSS_MAX_WRITE_ENTRIES (4 * 4096 * NAND_PAGES_PER_BLOCK)

static bool fmss_write_dma_read(uint64_t addr, void *data, size_t len)
{
    MemoryRegionSection section = memory_region_find(get_system_memory(), addr, len);
    bool valid = section.mr && memory_region_is_ram(section.mr) &&
                 int128_eq(section.size, int128_make64(len));
    if (valid) {
        valid = address_space_read(&address_space_memory, addr,
                                   MEMTXATTRS_UNSPECIFIED, data,
                                   len) == MEMTX_OK;
    }
    if (section.mr) {
        memory_region_unref(section.mr);
    }
    return valid || fmss_io_error("guest write DMA", EFAULT);
}

/* CPU-side compatibility transfers still own their DMA until the FMC
 * execution contract replaces them. A failed transaction stops this transfer;
 * earlier writes and any partial effects of the failed transaction remain. */
static bool fmss_read_dma_word(uint64_t addr, uint32_t *value)
{
    uint8_t word[4];

    if (address_space_read(&address_space_memory, addr,
                           MEMTXATTRS_UNSPECIFIED, word,
                           sizeof(word)) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "[fmss] guest read descriptor at 0x%" PRIx64
                      " failed; transfer stopped\n", addr);
        return false;
    }
    *value = ldl_le_p(word);
    return true;
}

static bool fmss_read_dma_write(uint64_t addr, const void *data, size_t len)
{
    if (address_space_write(&address_space_memory, addr,
                            MEMTXATTRS_UNSPECIFIED, data, len) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "[fmss] guest read destination at 0x%" PRIx64
                      " failed; transfer stopped\n", addr);
        return false;
    }
    return true;
}

static void read_nand_pages(IPodTouchFMSSState *s)
{
    notifier_list_notify(&s->before_read, s);

    /* CSSTATUS (0xC30): the ECC engine reports a read of nothing but erased pages as clean (bit 29), which the
     * driver returns as a blank page instead of data. Only physical images have erased pages to read. The read
     * moves its data here, before the CPU starts the program; the status belongs to that program run. */
    bool clean = fmss_physical() && s->reg_num_pages > 0;
    s->read_clean = false;
    int page_out_buf_ind = 0;
    for(int page_ind = 0; page_ind < s->reg_num_pages; page_ind++) {
        uint32_t page_nr = 0;
        uint32_t page_out_addr = 0;
        uint32_t cs = 0;
        if (!fmss_read_dma_word(s->reg_pages_in_addr +
                                page_ind * sizeof(uint32_t), &page_nr) ||
            !fmss_read_dma_word(s->reg_cs_buf_addr +
                                page_ind * sizeof(uint32_t), &cs)) {
            return;
        }
        uint32_t og_cs = cs;
        cs = find_bit_index(cs);

        if(cs > 3) {
            /* The chip-select comes from a guest descriptor; a bad one skips
             * the page rather than aborting the whole process. */
            qemu_log_mask(LOG_GUEST_ERROR,
                          "[fmss] invalid CS %u (original 0x%x, page %u); skipped\n",
                          cs, og_cs, page_nr);
            continue;
        }

        fmss_load_page(s, cs, page_nr, s->page_buffer, s->page_spare_buffer);
        clean = clean && fmss_page_erased(s->page_buffer, s->page_spare_buffer);

        // we write away the page in two parts, 2048 bytes first and then the other 2048 bytes.
        int write_buf_size = NAND_BYTES_PER_PAGE / 2;
        for(int i = 0; i < 2; i++) {
            if (!fmss_read_dma_word(s->reg_pages_out_addr +
                                    page_out_buf_ind * sizeof(uint32_t),
                                    &page_out_addr) ||
                !fmss_read_dma_write(page_out_addr,
                                     s->page_buffer + i * write_buf_size,
                                     write_buf_size)) {
                return;
            }
            page_out_buf_ind++;
        }

        /*
         * Finally, the spare -- 0xc bytes, NOT NAND_BYTES_PER_SPARE.
         *
         * The driver's array is 3 words per page (stride 0xc; the write path at
         * the bottom of this file reads exactly 0xc back). Writing the full
         * 64-byte spare at a 12-byte stride meant every entry scribbled 52
         * bytes over the following four entries, which happened to work because
         * the next iteration rewrote them -- but the LAST entry had nothing
         * after it, so it ran 52 bytes past the end of the driver's array into
         * guest kernel heap. On every NAND read, for the life of the run.
         *
         * Writing 0xc is behavior-identical for every entry except that
         * overspill: bytes 0xc..0x3f were always overwritten by the next
         * iteration anyway.
         */
        if (!fmss_read_dma_write(s->reg_page_spare_out_addr +
                                 page_ind * 0xc, s->page_spare_buffer, 0xc)) {
            return;
        }
    }
    s->read_clean = clean;
}

/*
 * Handle a flash WRITE command (csgenrc 0xa02), storing pages into the overlay.
 *
 * Unlike a read, a write descriptor is NOT a flat page array. The driver
 * (_fmssPrepareWriteSequential / _fmssPrepareWriteScatteredPages in
 * com.apple.driver.AppleS5L8720xFMSS) builds a small script of two-word
 * entries and points FMSS_CS_BUF_ADDR (0xD10) at it:
 *
 *   [2i]   command word: 0x00801000 | (1 << csShift) | plane bits,
 *                        plus 0x70000000 when this chip-select already
 *                        appeared earlier in the same script
 *   [2i+1] physical page number on that chip-select
 *   ...
 *   [2n]   0x00000000 terminator
 *
 * A real 8-entry script observed at runtime (4 chip-selects x 2 planes):
 *   00801101 00000602  70811001 00000682   <- cs0, pages 0x602 / 0x682
 *   00801102 00000602  70811002 00000682   <- cs1
 *   00801104 00000602  70811004 00000682   <- cs2
 *   00801108 00000602  70811008 00000682   <- cs3
 *   00000000                                <- terminator
 *
 * Two consequences, both different from a read:
 *  - The write path never writes FMSS_PAGES_IN_ADDR (0xD0C) or FMSS_NUM_PAGES
 *    (0xD18); those still hold the previous *read*'s values, so reg_num_pages
 *    is meaningless here. The entry count comes from the terminator.
 *  - Everything past the terminator is stale data from earlier commands that
 *    shared the same DMA buffer, and must be ignored.
 *
 * Entry i's page data is the two 2048-byte DMA source addresses at
 * pages_out[2i] and pages_out[2i+1]; its 12-byte spare record is at
 * spare_out + i*0xc (stride 0xc == the driver's 3 spare words per page).
 */

static void write_nand_pages(IPodTouchFMSSState *s)
{
    if (ipod_touch_fmss_io_failed()) {
        fmss_stop();
        return;
    }
    s->read_clean = false;
    if (!s->nand_overlay && !s->image) {
        return; /* no writable overlay -> writes are discarded (original behavior) */
    }

    uint32_t desc = s->reg_cs_buf_addr;

    /* FMSS_LEGACY: the pre-2026-07-31 reading, kept so the two decodes can be
     * compared back to back -- treat pages_in as a flat array from word 3 with
     * reg_num_pages entries, striping chip-selects from the header bitmap. */
    bool legacy = fmss_legacy_on();
    int legacy_np = s->reg_num_pages;
    uint32_t legacy_hdr = 0;
    if (legacy) {
        if (!fmss_write_dma_read(s->reg_pages_in_addr, &legacy_hdr, 4)) return;
        legacy_hdr = find_bit_index(legacy_hdr & 0xff);
        desc = s->reg_pages_in_addr;
    }

    bool terminated = false;
    for (int i = 0; i < FMSS_MAX_WRITE_ENTRIES; i++) {
        uint32_t cmd = 0, page_nr = 0;

        if (legacy) {
            if (i >= legacy_np) {
                terminated = true;
                break;
            }
            if (!fmss_write_dma_read((uint64_t)desc + (3 + i) * 4, &page_nr, 4)) return;
            cmd = 1u << ((legacy_hdr + i) & 3);
        } else {
            if (!fmss_write_dma_read((uint64_t)desc + (2 * i) * 4, &cmd, 4)) return;
            if (cmd == 0) {
                terminated = true;
                break; /* end-of-script terminator */
            }
            if (!fmss_write_dma_read((uint64_t)desc + (2 * i + 1) * 4, &page_nr, 4)) return;
        }

        uint32_t cs = find_bit_index(cmd & 0xff);
        /* A malformed entry must not acknowledge an incomplete file write. */
        unsigned select = cmd & 0xff;
        if (!select || (select & (select - 1)) || cs > 3 ||
            page_nr >= 4096 * NAND_PAGES_PER_BLOCK) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "[fmss] bad chip-select in command word 0x%08x "
                          "(entry %d); write stopped\n", cmd, i);
            fmss_io_error("guest write chip-select", EINVAL);
            return;
        }

        /* gather the 4096-byte page from the two 2048-byte DMA source halves */
        int half = NAND_BYTES_PER_PAGE / 2;
        uint32_t src0 = 0, src1 = 0;
        if (!fmss_write_dma_read((uint64_t)s->reg_pages_out_addr + (2*i) * 4, &src0, 4) ||
            !fmss_write_dma_read((uint64_t)s->reg_pages_out_addr + (2*i + 1) * 4, &src1, 4)) return;
        memset(s->page_buffer, 0, NAND_BYTES_PER_PAGE);
        if (src0 && !fmss_write_dma_read(src0, s->page_buffer, half)) return;
        if (src1 && !fmss_write_dma_read(src1, s->page_buffer + half, half)) return;

        /* gather the 12-byte spare record, zero-padded to the on-disk 64 bytes */
        memset(s->page_spare_buffer, 0, NAND_BYTES_PER_SPARE);
        if (!fmss_write_dma_read((uint64_t)s->reg_page_spare_out_addr + i * 0xc,
                                s->page_spare_buffer, 0xc)) return;

        if (fmss_dump_on()) {
            static int nd = 0;
            if (nd++ < 400) {
                uint32_t *sp = (uint32_t *)s->page_spare_buffer;
                uint32_t d0 = 0, d1 = 0;
                memcpy(&d0, s->page_buffer, 4);
                memcpy(&d1, s->page_buffer + half, 4);
                TRACE_PRINTF(trace_ipod_touch_fmss_dump_log, "WE i=%2d cmd=%08x cs=%u page=%6u src=%08x/%08x data=%08x/%08x spare=%08x %08x %08x\n",
                       i, cmd, cs, page_nr, src0, src1, d0, d1, sp[0], sp[1], sp[2]);
            }
        }

        /* Before the relocation below, which can drop the page entirely: what
         * matters here is that the guest wrote these bytes, not where they end
         * up living. */

        /*
         * The page reads back at the address it was programmed to for the rest
         * of this session, with the spare the guest wrote -- the FTL validates
         * the logical number it finds there, so it has to be the guest's own
         * bytes and not the synthetic "clean" spare substituted below.
         */
        uint32_t physical_cs = cs, physical_page = page_nr;
        uint8_t physical_spare[NAND_BYTES_PER_SPARE];
        memcpy(physical_spare, s->page_spare_buffer, sizeof(physical_spare));

        /*
         * Undo the FTL's relocation -- see fmss_generated_layout(). The
         * physical page the driver picked is freshly allocated as far as it is
         * concerned, but in the generated image it is still holding somebody
         * else's file data. Store the page where its logical block actually
         * lives, and leave the synthetic clean spare in place so the image
         * stays uniformly "generated".
         *
         * This is what makes the *persisted* image correct across a reboot;
         * fmss_remember_physical below makes it correct before one.
         */
        if (!fmss_physical()) {
            uint32_t logical = ldl_le_p(s->page_spare_buffer);
            uint32_t rcs, rpage;
            if (!fmss_generated_layout(s, logical, &rcs, &rpage)) {
                if (fmss_rtrace()) {
                    TRACE_PRINTF(trace_ipod_touch_fmss_read_log, "SKIP logical=%u (cs=%u page=%u)\n", logical, cs, page_nr);
                    fflush(stdout);
                }
                /* FTL bookkeeping is intentionally session-only. */
                fmss_remember_physical(s, cs, page_nr, s->page_buffer,
                                       physical_spare);
                continue;
            }
            if (fmss_rtrace()) {
                TRACE_PRINTF(trace_ipod_touch_fmss_read_log, "KEEP logical=%u -> cs=%u page=%u\n", logical, rcs, rpage);
                fflush(stdout);
            }
            cs = rcs;
            page_nr = rpage;
            memset(s->page_spare_buffer, 0, NAND_BYTES_PER_SPARE);
            ((uint32_t *)s->page_spare_buffer)[2] = 0x00FF00FF;
        }

#ifdef __EMSCRIPTEN__
        if (s->image && !fmss_physical()) {
            FMSSAtHome at = { GPOINTER_TO_UINT(fmss_block_key(cs, page_nr)) };
            memcpy(at.spare, physical_spare, sizeof(at.spare));
            fmss_leave_home(fmss_block_key(physical_cs, physical_page));
            fmss_move_out(s, fmss_block_key(cs, page_nr));
            if (!fmss_store_page(s, cs, page_nr, s->page_buffer, s->page_spare_buffer)) {
                return;
            }
            fmss_stay_home(s, fmss_block_key(physical_cs, physical_page), at);
            continue;
        }
#endif
        if (!fmss_store_page(s, cs, page_nr, s->page_buffer,
                             s->page_spare_buffer)) {
            return;
        }
        fmss_remember_physical(s, physical_cs, physical_page, s->page_buffer,
                               physical_spare);
    }
    if (!terminated) {
        fmss_io_error("unterminated guest write script", EINVAL);
    }
}

static uint64_t ipod_touch_fmss_read(void *opaque, hwaddr addr, unsigned size)
{
    IPodTouchFMSSState *s = (IPodTouchFMSSState *)opaque;
    switch(addr)
    {
        case FMSS_CHUNKS_PER_PAGE:
            return s->reg_chunks_per_page;
        case FMSS_SCRIPT_PARAM_D34:
            return s->reg_script_param_d34;
        case FMSS_SCRIPT_PARAM_D38:
            return s->reg_script_param_d38;
        case FMSS_SCRIPT_PARAM_D48:
            return s->reg_script_param_d48;
        case FMSS_SCRIPT_PARAM_D4C:
            return s->reg_script_param_d4c;
        case FMSS_SCRIPT_CSGENR15:
            return s->reg_script_csgenr15;
        case FMSS_SCRIPT_SCRATCH_D3C:
            return s->reg_script_scratch_d3c;
        case FMSS_SCRIPT_SCRATCH_D7C:
            return s->reg_script_scratch_d7c;
        case FMSS__CS_BUF_RST_OK:
            return 0x1;
        case FMSS__CS_IRQ:
            return s->reg_cs_irq_bit;
        case FMSS__CS_IRQMASK:
            return s->reg_cs_irq_mask;
        case FMSS__FMCTRL1:
            return (0x1 << 30);
        case 0xD00:
            return 42;
        case FMSS_CS_STATUS:
            return s->reg_cs_status;
        default:
            qemu_log_mask(LOG_UNIMP, "%s: read invalid location 0x%08x.\n",
                          __func__, (unsigned)addr);
            break;
    }
    return 0;
}

/* CSCTRL bit 0 starts the sequencer; bit 6 enables interrupt delivery
 * (iBoot uses 0xffb5 and polls, XNU uses 0xfff5 and waits on its workloop).
 * CSIRQ is W1C, and CSIRQMASK uses one bits to enable delivery. A pending
 * completion survives masking until the guest acknowledges it.
 */
static void fmss_update_irq(IPodTouchFMSSState *s)
{
    qemu_set_irq(s->irq, (s->reg_cs_ctrl & 0x40) &&
                 (s->reg_cs_irq_bit & s->reg_cs_irq_mask));
}

static void fmss_complete(void *opaque)
{
    IPodTouchFMSSState *s = opaque;
    if (fmss_trace_on()) {
        TRACE_PRINTF(trace_ipod_touch_fmss_log, "FMSS_DONE ctrl=%x pending=%x mask=%x time=%" PRId64 "\n",
                s->reg_cs_ctrl, s->reg_cs_irq_bit, s->reg_cs_irq_mask,
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    if (!fmss_io_failed) {
        s->reg_cs_irq_bit |= 1;
        fmss_update_irq(s);
    }
}

/* CSCTRL go: the program runs and completes, its status that of the transfer it follows. */
static void fmss_go(IPodTouchFMSSState *s)
{
    s->reg_cs_status = s->read_clean ? FMSS_STATUS_CLEAN : FMSS_STATUS_DONE;
    s->read_clean = false;
    fmss_run_script(s);
    timer_mod(s->completion_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000);
}

/*
 * A page transfer (csgenrc 0xa01 read, 0xa02 write) runs in a coroutine: the store's blk_* calls yield in it, so the
 * host I/O waits off the BQL, and the program the CPU starts meanwhile (CSCTRL go) completes when the transfer has
 * ended, as the sequencer's completion follows its last page. The driver starts the next transfer after the
 * completion; one written before then runs after this one. None is in flight at a stop or a save
 * (fmss_quiesce), so none is migrated.
 */
static void coroutine_fn fmss_transfer_co(void *opaque)
{
    IPodTouchFMSSState *s = opaque;

    for (uint32_t op = s->transfer_op; op; op = s->transfer_op) {
        if (op == 0xa01) {
            read_nand_pages(s);
        } else {
            write_nand_pages(s);
        }
        s->transfer_op = s->transfer_next;
        s->transfer_next = 0;
    }
    s->transferring = false;
    if (s->go_pending) {
        s->go_pending = false;
        fmss_go(s);
    }
    aio_wait_kick();
}

#ifdef __EMSCRIPTEN__
/*
 * The page fetches the image in pieces (docs/spikes/wasm/paged-file.mjs), and a read of one that is not there yet stops
 * everything until it comes: picture, sound and the guest's other threads. So a transfer first asks for what it lacks
 * and begins when that is there; the guest goes on meanwhile, as it does while a real chip reads. What goes missing
 * again in between is read the old way.
 */
#define FMSS_LOOK_AGAIN_MS 2
#define FMSS_CHIP_PAGES (FMSS_CHIP_BLOCKS * NAND_PAGES_PER_BLOCK)
static uint8_t *fmss_here;      /* a bit for each page of each chip, set by the page */
static IPodTouchFMSSState *fmss_waiting;        /* the one disk there is */

/* Where the page says what is there, or 0 for a disk of another size, which is another controller's. */
EMSCRIPTEN_KEEPALIVE double fmss_pages_here(int pages);
EMSCRIPTEN_KEEPALIVE double fmss_pages_here(int pages)
{
    if (!fmss_here && pages == FMSS_CHIPS * FMSS_CHIP_PAGES) {
        fmss_here = g_malloc0(FMSS_CHIPS * FMSS_CHIP_PAGES / 8);
    }
    return (uintptr_t)fmss_here;
}

static bool fmss_lacks(IPodTouchFMSSState *s, bool ask)
{
    bool lacks = false;

    if (!fmss_here || !s->image || s->transfer_op != 0xa01) {
        return false;
    }
    for (uint32_t i = 0; i < s->reg_num_pages; i++) {
        uint32_t page, cs, at;

        if (!fmss_read_dma_word(s->reg_pages_in_addr + i * sizeof(uint32_t), &page) ||
            !fmss_read_dma_word(s->reg_cs_buf_addr + i * sizeof(uint32_t), &cs)) {
            return false;
        }
        cs = find_bit_index(cs);
        if (cs >= FMSS_CHIPS || page >= FMSS_CHIP_PAGES) {
            continue;
        }
        if (fmss_at_home && g_hash_table_contains(fmss_at_home, fmss_block_key(cs, page))) {
            continue;
        }
        at = cs * FMSS_CHIP_PAGES + page;
        if (qatomic_read(&fmss_here[at / 8]) >> at % 8 & 1 ||
            (s->phys_pages && g_tree_lookup(s->phys_pages, fmss_block_key(cs, page)))) {
            continue;
        }
        if (!ask) {
            return true;
        }
        lacks = true;
        MAIN_THREAD_ASYNC_EM_ASM({ Module.onDiskWanted($0, $1); }, cs, page);
    }
    return lacks;
}

static void fmss_begin(IPodTouchFMSSState *s)
{
    timer_del(s->wait_timer);
    s->waits = false;
    qemu_coroutine_enter(qemu_coroutine_create(fmss_transfer_co, s));
}

static void fmss_look_again(void *opaque)
{
    IPodTouchFMSSState *s = opaque;

    if (fmss_lacks(s, false)) {
        timer_mod(s->wait_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + FMSS_LOOK_AGAIN_MS);
    } else {
        fmss_begin(s);
    }
}

/* A machine that stops, to be saved say, has no transfer under way: this one ends now, if need be with a wait. */
static void fmss_vm_state(void *opaque, bool running, RunState state)
{
    IPodTouchFMSSState *s = opaque;

    if (!running && s->waits) {
        fmss_begin(s);
    }
}

bool fmss_awaits_page(void)
{
    return fmss_waiting && fmss_waiting->waits;
}
#endif

static void fmss_transfer(IPodTouchFMSSState *s, uint32_t op)
{
    if (s->transferring) {
        qemu_log_mask(LOG_GUEST_ERROR, "[fmss] transfer 0x%x while one runs: it follows\n", op);
        s->transfer_next = op;
        return;
    }
    s->transferring = true;
    s->transfer_op = op;
#ifdef __EMSCRIPTEN__
    if (fmss_lacks(s, true)) {
        s->waits = true;
        timer_mod(s->wait_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + FMSS_LOOK_AGAIN_MS);
        return;
    }
#endif
    qemu_coroutine_enter(qemu_coroutine_create(fmss_transfer_co, s));
}

static void fmss_quiesce(IPodTouchFMSSState *s)
{
#ifdef __EMSCRIPTEN__
    if (s->waits) {
        fmss_begin(s);
    }
#endif
    AIO_WAIT_WHILE(NULL, s->transferring);
}

static void ipod_touch_fmss_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    IPodTouchFMSSState *s = (IPodTouchFMSSState *)opaque;

    if (fmss_trace_on() && (addr == 0xc00 || addr == 0xc04 ||
                            addr == 0xc0c || addr == 0xc10)) {
        TRACE_PRINTF(trace_ipod_touch_fmss_log, "FMSS_CTL %03x=%08x pending=%x mask=%x time=%" PRId64 "\n",
                (unsigned)addr, (unsigned)val, s->reg_cs_irq_bit,
                s->reg_cs_irq_mask, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    if ((addr >= 0xd00 && addr <= 0xd7c) ||
        addr == 0xc00 || addr == 0xc04) {
        fmss_script_trace("cpu_write", s->reg_cs_script, 0, addr, val,
                          addr == FMSS_CSGENRC ? val : s->reg_csgenrc);
    }
    switch(addr) {
        case 0xC00:
            s->reg_cs_ctrl = val;
            s->go_pending = (val & 1) && s->transferring;
            if (val & 1) {
                if (!s->go_pending) {
                    fmss_go(s);
                }
            } else {
                timer_del(s->completion_timer);
            }
            fmss_update_irq(s);
            break;
        case FMSS__CS_IRQ:
            s->reg_cs_irq_bit &= ~(uint32_t)val;
            fmss_update_irq(s);
            break;
        case FMSS__CS_IRQMASK:
            s->reg_cs_irq_mask = val;
            fmss_update_irq(s);
            break;
        case FMSS__CS_SCRIPT:
            s->reg_cs_script = val;
            break;
        case FMSS_CINFO_TARGET_ADDR:
            s->reg_cinfo_target_addr = val;
            break;
        case FMSS_PAGES_IN_ADDR:
            s->reg_pages_in_addr = val;
            break;
        case FMSS_CS_BUF_ADDR:
            s->reg_cs_buf_addr = val;
            break;
        case FMSS_NUM_PAGES:
            /*
             * Bound to the device's own page count -- a command cannot
             * legitimately reference more pages than the NAND physically has,
             * so this can NEVER truncate a real read (kernel/ramdisk loads run
             * to thousands of pages), while still stopping a hostile
             * 0xFFFFFFFF from spinning the read/write loop for billions of
             * iterations under the BQL. A 512-page limit truncates legitimate
             * boot reads and bulk writes alike.
             */
            s->reg_num_pages = IT_SIZE("fmss", val,
                (uint64_t)fmss_total_blocks(s) * NAND_PAGES_PER_BLOCK);
            break;
        case FMSS_PAGE_SPARE_OUT_ADDR:
            s->reg_page_spare_out_addr = val;
            break;
        case FMSS_PAGES_OUT_ADDR:
            s->reg_pages_out_addr = val;
            break;
        case FMSS_CHUNKS_PER_PAGE:
            s->reg_chunks_per_page = val;
            break;
        case FMSS_SCRIPT_PARAM_D34:
            s->reg_script_param_d34 = val;
            break;
        case FMSS_SCRIPT_PARAM_D48:
            s->reg_script_param_d48 = val;
            break;
        case FMSS_SCRIPT_PARAM_D4C:
            s->reg_script_param_d4c = val;
            break;
        case FMSS_CSGENRC:
            s->reg_csgenrc = val;
            break;
        case FMSS_SCRIPT_PARAM_D38:
            s->reg_script_param_d38 = val;
            if (fmss_trace_on() && s->reg_csgenrc != 0xa01 && s->reg_csgenrc != 0xa02) {
                TRACE_PRINTF(trace_ipod_touch_fmss_log, "FMSS_OP csgenrc=%08x d0c=%08x d10=%08x d18=%08x\n",
                       s->reg_csgenrc, s->reg_pages_in_addr,
                       s->reg_cs_buf_addr, s->reg_num_pages);
            }
            if (s->reg_csgenrc == 0xa01 || s->reg_csgenrc == 0xa02) {
                fmss_transfer(s, s->reg_csgenrc);
            } else {
                /* Erase and the other opcodes are not modeled. Confirmed by
                 * instrumentation that none of them fires during boot or an
                 * app install, so erase is not what blocks persistence. */
            }
            break;
        default:
            if (fmss_trace_on()) {
                static uint8_t seen[0x1000];
                if (addr < 0x1000 && !seen[addr]) {
                    seen[addr] = 1;
                    TRACE_PRINTF(trace_ipod_touch_fmss_log, "FMSS_W %04x = %08x (first)",
                                 (unsigned)addr, (unsigned)val);
                }
            }
            break;
    }
}

static const MemoryRegionOps fmss_ops = {
    .read = ipod_touch_fmss_read,
    .write = ipod_touch_fmss_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static void ipod_touch_fmss_realize(DeviceState *dev, Error **errp)
{
    IPodTouchFMSSState *s = IPOD_TOUCH_FMSS(dev);
    static const NANDImageGeometry geo = {
        .chips = FMSS_CHIPS, .page_bytes = NAND_BYTES_PER_PAGE, .spare_bytes = NAND_BYTES_PER_SPARE,
        .pages_per_block = NAND_PAGES_PER_BLOCK, .blocks_per_chip = FMSS_CHIP_BLOCKS,
    };

    if (s->nand_path && nand_image_is_store(s->nand_path)) {
        if (s->nand_overlay) {
            error_setg(errp, "%s is a NAND image store, written in place: it takes no nandrw overlay",
                       s->nand_path);
            return;
        }
        s->image = nand_image_open(dev, s->nand_path, &geo, errp);
        return;
    }
    fmss_try_map_packed(s);
}

static void ipod_touch_fmss_init(Object *obj)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    DeviceState *dev = DEVICE(sbd);
    IPodTouchFMSSState *s = IPOD_TOUCH_FMSS(dev);

    memory_region_init_io(&s->iomem, obj, &fmss_ops, s, "fmss", 0xF00);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    notifier_list_init(&s->before_read);
    s->completion_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, fmss_complete, s);
#ifdef __EMSCRIPTEN__
    s->wait_timer = timer_new_ms(QEMU_CLOCK_REALTIME, fmss_look_again, s);
    qemu_add_vm_change_state_handler(fmss_vm_state, s);
    fmss_waiting = s;
#endif

    s->snapshot_mode = fmss_physical() | (fmss_erase_on() << 1) |
                       (fmss_usedspare() << 2) | (fmss_basespare() << 3) |
                       (fmss_legacy_on() << 4);
    s->phys_pages = g_tree_new_full(fmss_key_compare, NULL, NULL, g_free);
    s->erased_blocks = g_tree_new_full(fmss_key_compare, NULL, NULL, g_free);
    s->page_buffer = (uint8_t *)g_malloc(NAND_BYTES_PER_PAGE);
    s->page_spare_buffer = (uint8_t *)g_malloc(NAND_BYTES_PER_SPARE);
}

static void ipod_touch_fmss_finalize(Object *obj)
{
    IPodTouchFMSSState *s = IPOD_TOUCH_FMSS(obj);

    timer_free(s->completion_timer);
    g_free(s->page_buffer);
    g_free(s->page_spare_buffer);
    if (s->phys_pages) {
        g_tree_destroy(s->phys_pages);
    }
    if (s->erased_blocks) {
        g_tree_destroy(s->erased_blocks);
    }
}

/* Generated images persist writes at their logical home, while phys_pages
 * serves the running FTL's temporary physical mapping. A new boot rebuilds
 * the FTL from that generated layout, so retaining the previous mapping can
 * shadow its HFS header with unrelated data. Physical-image mode does not
 * relocate writes and must retain actual programmed pages across reset.
 */
static void ipod_touch_fmss_reset(DeviceState *dev)
{
    IPodTouchFMSSState *s = IPOD_TOUCH_FMSS(dev);

    s->go_pending = false;
    s->transfer_next = 0;
    fmss_quiesce(s);
    if (!fmss_physical() && s->phys_pages) {
#ifdef __EMSCRIPTEN__
        if (fmss_unkept) {
            g_hash_table_remove_all(fmss_unkept);
            g_hash_table_add(fmss_unkept, GUINT_TO_POINTER(FMSS_KEPT_NONE));
        }
        fmss_at_home_none();
#endif
        g_tree_remove_all(s->phys_pages);
    }
    s->reg_cs_irq_bit = 0;
    s->reg_cs_ctrl = 0;
    s->reg_cs_irq_mask = 1;
    timer_del(s->completion_timer);
    s->reg_cs_script = 0;
    s->reg_cinfo_target_addr = 0;
    s->reg_pages_in_addr = 0;
    s->reg_cs_buf_addr = 0;
    s->reg_num_pages = 0;
    s->reg_page_spare_out_addr = 0;
    s->reg_pages_out_addr = 0;
    s->reg_csgenrc = 0;
    s->reg_script_param_d34 = 0;
    s->reg_script_param_d38 = 0;
    s->reg_script_param_d48 = 0;
    s->reg_script_param_d4c = 0;
    s->reg_chunks_per_page = 0;
    s->reg_script_scratch_d3c = 0;
    s->reg_script_scratch_d7c = 0;
    s->reg_script_csgenr15 = 0;
    s->reg_cs_status = FMSS_STATUS_DONE;
    s->read_clean = false;
    memset(s->page_buffer, 0, NAND_BYTES_PER_PAGE);
    memset(s->page_spare_buffer, 0, NAND_BYTES_PER_SPARE);
    if (s->irq) {
        qemu_irq_lower(s->irq);
    }
}

/* Page contents at their physical addresses can differ from the generated
 * disk layout. Migrate that authoritative read view, plus erase markers,
 * using upstream VMState's GTree representation. Version 4 streams were
 * certified empty; older streams omitted unvalidated state and stay refused. */
typedef struct FMSSPhysicalPage {
    uint8_t bytes[NAND_BYTES_PER_PAGE + NAND_BYTES_PER_SPARE];
} FMSSPhysicalPage;

typedef struct FMSSMarker {
    uint8_t present;
} FMSSMarker;

static const VMStateDescription vmstate_fmss_page = {
    .name = "fmss/physical-page",
    .version_id = 5,
    .minimum_version_id = 5,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER(bytes, FMSSPhysicalPage),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_fmss_marker = {
    .name = "fmss/erase-marker",
    .version_id = 5,
    .minimum_version_id = 5,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(present, FMSSMarker),
        VMSTATE_END_OF_LIST()
    }
};

static int fmss_pre_save(void *opaque)
{
    fmss_quiesce(opaque);       /* the stop drained it already: the state saved is the transfer's end */
#ifdef __EMSCRIPTEN__
    if (fmss_lodgers && !fmss_apart) {      /* a saved state has every page's bytes */
        g_autoptr(GList) homes = g_hash_table_get_keys(fmss_lodgers);
        for (GList *home = homes; home; home = home->next) {
            fmss_move_out(opaque, home->data);
        }
    }
#endif
    return 0;
}

static int fmss_pre_load(void *opaque)
{
    IPodTouchFMSSState *s = opaque;
    g_tree_remove_all(s->phys_pages);
    g_tree_remove_all(s->erased_blocks);
#ifdef __EMSCRIPTEN__
    fmss_at_home_none();
#endif
    if (s->overlay_pages) {
        g_hash_table_remove_all(s->overlay_pages);
    }
    s->overlay_indexed = false;
    s->reg_script_param_d34 = 0; /* Absent from pre-v8 streams. */
    s->reg_script_param_d38 = 0; /* Absent from pre-v10 streams. */
    s->reg_script_param_d48 = 0; /* Absent from pre-v8 streams. */
    s->reg_script_param_d4c = 0; /* Absent from pre-v6 streams. */
    s->reg_chunks_per_page = 0; /* Absent from pre-v7 streams. */
    s->reg_script_scratch_d3c = 0; /* Absent from pre-v12 streams. */
    s->reg_script_scratch_d7c = 0; /* Absent from pre-v11 streams. */
    s->reg_script_csgenr15 = 0; /* Absent from pre-v9 streams. */
    s->reg_cs_status = FMSS_STATUS_DONE; /* Absent from pre-v13 streams. */
    s->read_clean = false;
    return 0;
}

static gboolean fmss_invalid_page(gpointer key, gpointer value, gpointer unused)
{
    uintptr_t k = (uintptr_t)key;
    bool *invalid = unused;
    *invalid = (k >> 24) >= 4 || (k & 0xffffff) >= 4096 * NAND_PAGES_PER_BLOCK;
    return *invalid;
}

static gboolean fmss_invalid_marker(gpointer key, gpointer value, gpointer unused)
{
    uintptr_t k = (uintptr_t)key;
    bool *invalid = unused;
    *invalid = (k >> 24) >= 4 || (k & 0xffffff) >= 4096 || *(uint8_t *)value != 1;
    return *invalid;
}

static int fmss_post_load(void *opaque, int version_id)
{
    IPodTouchFMSSState *s = opaque;
    bool invalid = false;
    g_tree_foreach(s->phys_pages, fmss_invalid_page, &invalid);
    invalid |= s->total_blocks > NAND_MAX_TOTAL_BLOCKS;      /* fmss_total_blocks' own bound */
    if (!invalid) {
        g_tree_foreach(s->erased_blocks, fmss_invalid_marker, &invalid);
    }
    if (invalid) {
        error_report("FMSS snapshot has invalid physical coordinates or markers");
        return -EINVAL;
    }
    /* Whether the count came from a GPT is not in the stream: read both from the image again. */
    s->total_blocks = 0;
    fmss_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_ipod_touch_fmss = {
    .name = "ipod_touch_fmss",
    .version_id = 13,
    .minimum_version_id = 4,
    .pre_save = fmss_pre_save,
    .pre_load = fmss_pre_load,
    .post_load = fmss_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(reg_cs_irq_bit, IPodTouchFMSSState),
        VMSTATE_UINT32(reg_cinfo_target_addr, IPodTouchFMSSState),
        VMSTATE_UINT32(reg_pages_in_addr, IPodTouchFMSSState),
        VMSTATE_UINT32(reg_cs_buf_addr, IPodTouchFMSSState),
        VMSTATE_UINT32(reg_num_pages, IPodTouchFMSSState),
        VMSTATE_UINT32(reg_page_spare_out_addr, IPodTouchFMSSState),
        VMSTATE_UINT32(reg_pages_out_addr, IPodTouchFMSSState),
        VMSTATE_UINT32(reg_csgenrc, IPodTouchFMSSState),
        VMSTATE_UINT32(total_blocks, IPodTouchFMSSState),
        VMSTATE_UINT32_V(reg_cs_ctrl, IPodTouchFMSSState, 2),
        VMSTATE_UINT32_V(reg_cs_irq_mask, IPodTouchFMSSState, 2),
        VMSTATE_TIMER_PTR_V(completion_timer, IPodTouchFMSSState, 2),
        VMSTATE_UINT32_V(reg_cs_script, IPodTouchFMSSState, 3),
        VMSTATE_UINT32_EQUAL_V(snapshot_mode, IPodTouchFMSSState, 5,
                              "FMSS startup read/write modes differ"),
        VMSTATE_GTREE_DIRECT_KEY_V(phys_pages, IPodTouchFMSSState, 5,
                                  &vmstate_fmss_page, FMSSPhysicalPage),
        VMSTATE_GTREE_DIRECT_KEY_V(erased_blocks, IPodTouchFMSSState, 5,
                                  &vmstate_fmss_marker, FMSSMarker),
        VMSTATE_UINT32_V(reg_script_param_d4c, IPodTouchFMSSState, 6),
        VMSTATE_UINT32_V(reg_chunks_per_page, IPodTouchFMSSState, 7),
        VMSTATE_UINT32_V(reg_script_param_d34, IPodTouchFMSSState, 8),
        VMSTATE_UINT32_V(reg_script_param_d48, IPodTouchFMSSState, 8),
        VMSTATE_UINT32_V(reg_script_csgenr15, IPodTouchFMSSState, 9),
        VMSTATE_UINT32_V(reg_script_param_d38, IPodTouchFMSSState, 10),
        VMSTATE_UINT32_V(reg_script_scratch_d7c, IPodTouchFMSSState, 11),
        VMSTATE_UINT32_V(reg_script_scratch_d3c, IPodTouchFMSSState, 12),
        VMSTATE_UINT32_V(reg_cs_status, IPodTouchFMSSState, 13),
        VMSTATE_BOOL_V(read_clean, IPodTouchFMSSState, 13),
        VMSTATE_END_OF_LIST()
    }
};

#ifdef __EMSCRIPTEN__
#define FMSS_KEPT_HOME 0x80000000u      /* a record of an FMSSAtHome, not of the bytes */

static gboolean fmss_keep_page(gpointer key, gpointer value, gpointer out)
{
    uint32_t k = GPOINTER_TO_UINT(key);
    return fwrite(&k, 4, 1, out) != 1 || fwrite(value, sizeof(FMSSPhysicalPage), 1, out) != 1;
}

static void fmss_keep_home(gpointer key, gpointer value, gpointer out)
{
    uint32_t k = GPOINTER_TO_UINT(key) | FMSS_KEPT_HOME;
    fwrite(&k, 4, 1, out);
    fwrite(value, sizeof(FMSSAtHome), 1, out);
}

void ipod_fmss_keep_apart(IPodTouchFMSSState *s, bool apart)
{
    if (apart) {
        fmss_apart = s->phys_pages;
        s->phys_pages = g_tree_new_full(fmss_key_compare, NULL, NULL, g_free);
    } else {
        g_tree_destroy(s->phys_pages);
        s->phys_pages = fmss_apart;
        fmss_apart = NULL;
    }
}

void ipod_fmss_keep_to(IPodTouchFMSSState *s, FILE *out, bool all)
{
    GHashTableIter it;
    gpointer key;

    if (!fmss_unkept) {
        fmss_unkept = g_hash_table_new(NULL, NULL);
        all = true;
    }
    if (all || g_hash_table_contains(fmss_unkept, GUINT_TO_POINTER(FMSS_KEPT_NONE))) {
        uint32_t none = FMSS_KEPT_NONE;
        fwrite(&none, 4, 1, out);
        g_tree_foreach(s->phys_pages, fmss_keep_page, out);
        if (fmss_at_home) {
            g_hash_table_foreach(fmss_at_home, fmss_keep_home, out);
        }
    } else {
        g_hash_table_iter_init(&it, fmss_unkept);
        while (g_hash_table_iter_next(&it, &key, NULL)) {
            gpointer at = fmss_at_home ? g_hash_table_lookup(fmss_at_home, key) : NULL;
            if (at) {
                fmss_keep_home(key, at, out);
            } else {
                fmss_keep_page(key, g_tree_lookup(s->phys_pages, key), out);
            }
        }
    }
    g_hash_table_remove_all(fmss_unkept);
}

bool ipod_fmss_keep_from(IPodTouchFMSSState *s, FILE *in)
{
    uint32_t key;
    bool invalid = false;

    while (!invalid && fread(&key, 4, 1, in) == 1) {
        if (key == FMSS_KEPT_NONE) {
            g_tree_remove_all(s->phys_pages);
            fmss_at_home_none();
            continue;
        }
        if (key & FMSS_KEPT_HOME) {
            FMSSAtHome at;
            key &= ~FMSS_KEPT_HOME;
            invalid = fread(&at, sizeof(at), 1, in) != 1 || fmss_invalid_page(GUINT_TO_POINTER(key), NULL, &invalid) ||
                      fmss_invalid_page(GUINT_TO_POINTER(at.home), NULL, &invalid);
            if (!invalid) {
                fmss_stay_home(s, GUINT_TO_POINTER(key), at);
            }
            continue;
        }
        FMSSPhysicalPage *page = g_new(FMSSPhysicalPage, 1);
        invalid = fread(page, sizeof(*page), 1, in) != 1 || fmss_invalid_page(GUINT_TO_POINTER(key), page, &invalid);
        fmss_leave_home(GUINT_TO_POINTER(key));
        g_tree_replace(s->phys_pages, GUINT_TO_POINTER(key), page);
    }
    fmss_unkept = g_hash_table_new(NULL, NULL);
    return !invalid;
}
#endif

static void ipod_touch_fmss_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ipod_touch_fmss_realize;
    device_class_set_legacy_reset(dc, ipod_touch_fmss_reset);
    dc->vmsd = &vmstate_ipod_touch_fmss;
}

static const TypeInfo ipod_touch_fmss_info = {
    .name          = TYPE_IPOD_TOUCH_FMSS,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodTouchFMSSState),
    .instance_init = ipod_touch_fmss_init,
    .instance_finalize = ipod_touch_fmss_finalize,
    .class_init    = ipod_touch_fmss_class_init,
};

static void ipod_touch_machine_types(void)
{
    type_register_static(&ipod_touch_fmss_info);
}

type_init(ipod_touch_machine_types)
