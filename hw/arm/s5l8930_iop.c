/*
 * S5L8930 ("A4") IOP: the AP-side control block at 0x86300000, which starts and stops the second core
 * (s5l8930_iop_core.c), and the NAND page store the H2FMI serves.
 *
 * NAND: with the "nand" property unset every page reads as erased. Set to a
 * directory, it is a writable file-backed store: geometry.json plus one
 * sparse file per chip select, bus<b>-ce<c>.pages, page index
 * block * pages_per_block + page at a stride of page_bytes + spare_bytes,
 * data then spare (the 10 meta bytes lead the spare). Holes (all-zero) read as 0xFF;
 * an all-0xFF page is blank (status 2). Explicit v2 uses XOR-FF storage.
 * Page I/O uses QEMU BlockBackends; ownership is published after data flush.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/bswap.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/s5l8930.h"
#include "system/address-spaces.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qobject/qjson.h"
#include "qobject/qdict.h"
#include "qobject/qnum.h"
#include "system/runstate.h"
#include "system/block-backend.h"
#include "block/block.h"
#include "qemu/coroutine.h"
#include "qemu/aio-wait.h"
#include "hw/arm/nand-image.h"
#include "qemu/error-report.h"
#include "trace.h"
#include "hw/trace-printf.h"

OBJECT_DECLARE_SIMPLE_TYPE(S5L8930IOPState, S5L8930_IOP)

/* A host writeback failure cannot be repaired by resetting the guest. */
static bool iop_storage_failed;

bool s5l8930_iop_io_failed(void)
{
    return qatomic_read(&iop_storage_failed);
}

#ifdef DEBUG_S5L8930_IOP
#define DPRINTF(fmt, ...) fprintf(stderr, "s5l8930_iop[%8.3f]: " fmt, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, ## __VA_ARGS__)
#else
#define DPRINTF(fmt, ...) do { } while (0)
#endif

/*
 * AP-side control block. _arm7mStart (c04d3420): CTRL=0x10, REQUIRE(CTRL&2)
 * "ARM7M not stopped for some reason", SELF=0x86300000, FW_BASE=phys,
 * FW_SIZE=size, CTRL=1. _arm7mStop (c04d2b84): wait up to 1 s for !(CTRL&4)
 * ("MOP", an outstanding memory op; never set here), CTRL=0, wait CTRL&2
 * "ARM7M failed to stop". Offsets 0x00-0x24 are the IOP's own cache controls
 * and are never touched by the AP.
 */
#define IOP_CTRL            0x100
#define IOP_CTRL_STOPPED    (1u << 1)
#define IOP_CTRL_RUN        0x1
#define IOP_CTRL_STOP       0x0
#define IOP_CTRL_HALT       0x10
#define IOP_FW_BASE         0x110   /* firmware physical base = IOP address 0 */
#define IOP_FW_SIZE         0x114
#define IOP_SELF            0x118   /* kext writes the block's own address */

#define IOP_VIC_COUNT       4           /* saved by earlier versions */
#define IOP_VIC_REGS        0x1000
#define IOP_MAX_ENDPOINTS   8

/* Status codes as _fmiTranslateResult (c04e8ef0) understands them. */
#define FMI_STATUS_OK           1
#define FMI_STATUS_BLANK        2           /* kIOReturnUnformattedMedia */
#define FMI_STATUS_UECC         0x80000001  /* "device error" */
#define FMI_STATUS_PARAM        0x80000004  /* fw: unrecognized opcode too */
#define FMI_STATUS_SOME_BLANK   0x80000023  /* read_multi: blank + good mix */
#define FMI_STATUS_SOME_UECC    0x80000024
#define FMI_STATUS_ALL_UECC     0x80000025

#define FMI_ID_BYTES            5           /* per CE, 16 CEs per bus */
#define FMI_ID_CES              16
#define FMI_META_BYTES          10          /* bytes_per_meta, fw set_config */
#define FMI_BOOTPAGE_BYTES      0x600       /* kext c04e92b6 */
#define FMI_MAX_PAGE            0x8800 /* includes data and spare on 16 KiB PPN parts */
#define FMI_MAX_MULTI           0x200       /* 0x800-byte CE/page arrays */

#define SDIO_OP_PING            1
#define SDIO_STATUS_OK          0
#define SDIO_STATUS_UNKNOWN     2           /* fw 0x164c "unrecognised sdio opcode" */

#define NAND_BUSES              2
#define NAND_CES                8

struct S5L8930IOPState {
    SysBusDevice parent_obj;
    MemoryRegion ctrl_mr;

    uint32_t nand_id;       /* the 4 ID bytes the kext compares, LE packed */
    uint8_t nand_ce_mask;   /* CE slots populated on each bus */
    char *nand_dir;         /* page store directory; NULL = blank chip */
    char *overlay_dir;      /* copy-on-write overlay; base is then read-only */
    BlockBackend *chip[NAND_BUSES][NAND_CES];
    BlockBackend *ovl[NAND_BUSES][NAND_CES];
    VMChangeStateEntry *vm_state_entry;
    BlockBackend *ownership[NAND_BUSES][NAND_CES];
    bool ownership_pending[NAND_BUSES][NAND_CES];
    uint8_t *dirty[NAND_BUSES][NAND_CES];   /* RAM ownership; publish after page flush */
    uint32_t page_stride;       /* store geometry: page + spare bytes */
    uint32_t store_page_bytes;
    uint32_t store_ppb;
    uint32_t pages_per_ce;
    bool nand_xor_ff;       /* explicit v2: sparse zero encodes erased FF */
    uint32_t snapshot_format; /* migration certificate; not storage state */
    unsigned nand_inflight;     /* H2FMI requests not yet ended (under the BQL; none at a stop or a save) */

    bool running;
    bool fw_size_mask;      /* S5L8920 (v1): 0x114 holds (-size) & 0x3ffff000 */
    uint32_t fw_base;
    uint32_t fw_size;
    uint32_t self_addr;
    DeviceState *core;      /* link: the second core */
    uint32_t ctrl_regs[0x40 / 4];  /* +0x00-0x3f: the IOP's own cache controls (RAM, read back) */
    /* Geometry per bus, the store's; defaults are the K48 part. */
    uint32_t bytes_per_page[NAND_BUSES];
    uint32_t bytes_per_spare[NAND_BUSES];
    uint32_t pages_per_block[NAND_BUSES];
};

/* ---- NAND ------------------------------------------------------------- */

static bool nand_addr_bad(S5L8930IOPState *s, int bus, uint32_t ce, uint32_t page)
{
    bool bad = bus < 0 || bus >= NAND_BUSES || ce >= NAND_CES || !(s->nand_ce_mask & (1u << ce)) ||
               (s->nand_dir && page >= s->pages_per_ce);

    if (bad) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: bus %d ce %u page 0x%x off the part\n",
                      __func__, bus, ce, page);
    }
    return bad;
}

static inline bool nand_dirty(S5L8930IOPState *s, int bus, uint32_t ce, uint32_t page)
{
    return s->overlay_dir && (s->dirty[bus][ce][page >> 3] & (1u << (page & 7)));
}

static inline void nand_set_dirty(S5L8930IOPState *s, int bus, uint32_t ce,
                                  uint32_t page)
{
    uint8_t bit = 1u << (page & 7);
    s->ownership_pending[bus][ce] |= !(s->dirty[bus][ce][page >> 3] & bit);
    s->dirty[bus][ce][page >> 3] |= bit;
}

/* The dirty bitmap selects an overlay page; untouched pages read the base.
 * QEMU owns file access, advisory locking and host I/O/error semantics. */
static BlockBackend *nand_backend(S5L8930IOPState *s, int bus, uint32_t ce,
                                 uint32_t page, bool for_write)
{
    if (!s->nand_dir) {
        return NULL;
    }
    return s->overlay_dir && (for_write || nand_dirty(s, bus, ce, page)) ?
           s->ovl[bus][ce] : s->chip[bus][ce];
}

static uint32_t nand_io_error(int result, int bus, uint32_t ce,
                              const char *operation)
{
    if (result < 0) {
        qatomic_set(&iop_storage_failed, true);
        error_report("s5l8930-iop: NAND %s bus%d-ce%u: %s; session cannot be saved or resumed",
                     operation, bus, ce, strerror(-result));
        return FMI_STATUS_UECC;
    }
    return FMI_STATUS_OK;
}

/* data gets page + spare bytes, meta the leading FMI_META_BYTES of the spare. */
static uint32_t nand_read_page(S5L8930IOPState *s, int bus, uint32_t ce,
                               uint32_t page, uint8_t *data, uint8_t *meta)
{
    uint32_t len = s->page_stride;
    g_autofree uint8_t *p = NULL;
    BlockBackend *blk;
    uint32_t i, result;

    if (bus >= 0 && bus < NAND_BUSES) {
        len = MAX(len, s->bytes_per_page[bus] + s->bytes_per_spare[bus]);
    }
    memset(data, 0xff, len);
    memset(meta, 0xff, FMI_META_BYTES);
    if (nand_addr_bad(s, bus, ce, page)) {
        return FMI_STATUS_PARAM;
    }
    blk = nand_backend(s, bus, ce, page, false);
    if (!blk) {
        return FMI_STATUS_BLANK;
    }
    len = s->page_stride;
    p = g_malloc(len);
    result = nand_io_error(blk_pread(blk, (int64_t)page * len, len, p, 0),
                           bus, ce, "read");
    if (result != FMI_STATUS_OK) {
        return result;
    }
    if (s->nand_xor_ff) {
        for (i = 0; i < len; i++) {
            data[i] = p[i] ^ 0xff;
        }
    } else {
        /* Legacy files cannot distinguish a sparse hole from zero data.
         * Retain their interpretation only for the legacy format. */
        for (i = 0; i < len && p[i] == 0; i++) {
        }
        if (i == len) {
            return FMI_STATUS_BLANK;
        }
        memcpy(data, p, len);
    }
    memcpy(meta, data + s->store_page_bytes, FMI_META_BYTES);
    for (i = 0; i < len; i++) {
        if (data[i] != 0xff) {
            return FMI_STATUS_OK;
        }
    }
    return FMI_STATUS_BLANK;
}

static uint32_t nand_program_page(S5L8930IOPState *s, int bus, uint32_t ce, uint32_t page,
                                  const uint8_t *data, uint32_t len, const uint8_t *meta);
static uint32_t nand_erase_block(S5L8930IOPState *s, int bus, uint32_t ce, uint32_t block);

/*
 * The store as raw flash, for the H2FMI model (iBoot's and the IOP firmware's direct NAND path). The page functions'
 * blk_* calls yield inside this coroutine, so the I/O runs on the block layer's threads while the caller (an MMIO
 * handler on the IOP's or the AP's vCPU) returns and lets go of the BQL; done runs when the coroutine is resumed.
 */
static void coroutine_fn nand_request_co(void *opaque)
{
    S5L8930NANDRequest *req = opaque;
    S5L8930IOPState *s = S5L8930_IOP(req->iop);
    uint8_t meta[FMI_META_BYTES];

    switch (req->op) {
    case S5L8930_NAND_READ:
        *req->stride = s->nand_dir ? s->page_stride : 0;
        req->result = req->bus >= 0 && req->bus < NAND_BUSES &&
                      nand_read_page(s, req->bus, req->ce, req->page, req->buf, meta) == FMI_STATUS_OK;
        break;
    case S5L8930_NAND_PROGRAM:
        req->result = nand_program_page(s, req->bus, req->ce, req->page, req->buf, req->len, req->meta);
        break;
    case S5L8930_NAND_ERASE:   /* the block holding the row the chip was given */
        req->result = nand_erase_block(s, req->bus, req->ce, s->store_ppb ? req->page / s->store_ppb : 0);
        break;
    }
    req->done(req);         /* may free req, and may start the next request: counted before this one ends */
    s->nand_inflight--;
    aio_wait_kick();
}

void s5l8930_iop_nand_async(DeviceState *dev, S5L8930NANDRequest *req)
{
    S5L8930IOPState *s = S5L8930_IOP(dev);

    req->iop = dev;
    s->nand_inflight++;
    qemu_coroutine_enter(qemu_coroutine_create(nand_request_co, req));
}

void s5l8930_iop_nand_quiesce(DeviceState *dev)
{
    S5L8930IOPState *s = S5L8930_IOP(dev);

    AIO_WAIT_WHILE(NULL, s->nand_inflight);
}

void s5l8930_iop_nand_info(DeviceState *dev, uint32_t *id, uint8_t *ce_mask,
                           uint32_t *page_bytes)
{
    S5L8930IOPState *s = S5L8930_IOP(dev);

    *id = s->nand_id;
    *ce_mask = s->nand_ce_mask;
    *page_bytes = s->nand_dir ? s->store_page_bytes : 0;
}

/*
 * len bytes of data land at the page start (a raw write carries page + spare,
 * a boot page 0x600 bytes); meta, if given, leads the spare.
 */
static uint32_t nand_program_page(S5L8930IOPState *s, int bus, uint32_t ce,
                                  uint32_t page, const uint8_t *data,
                                  uint32_t len, const uint8_t *meta)
{
    g_autofree uint8_t *p = NULL;
    BlockBackend *blk, *old;
    uint32_t result;

    if (nand_addr_bad(s, bus, ce, page) ||
        (s->nand_xor_ff && len > s->page_stride)) {
        return FMI_STATUS_PARAM;
    }
    blk = nand_backend(s, bus, ce, page, true);
    if (!blk) {
        return FMI_STATUS_OK; /* legacy no-store blank-chip configuration */
    }
    p = g_malloc(s->page_stride);
    old = nand_backend(s, bus, ce, page, false);
    result = nand_io_error(blk_pread(old, (int64_t)page * s->page_stride,
                                    s->page_stride, p, 0), bus, ce, "read before program");
    if (result != FMI_STATUS_OK) {
        return result;
    }
    if (trace_event_get_state_backends(TRACE_S5L8930_NAND_LOG)) {
        TRACE_PRINTF(trace_s5l8930_nand_log, "NAND program bus%d-ce%u row%x len%u input=%02x%02x%02x%02x\n",
                bus, ce, page, len, len > 0 ? data[0] : 255,
                len > 1 ? data[1] : 255, len > 2 ? data[2] : 255,
                len > 3 ? data[3] : 255);
    }
    if (s->nand_xor_ff) {
        /* Input ones leave physical bits unchanged; input zeros clear them.
         * XOR encoding turns upstream NAND mem_and into encoded OR. */
        for (uint32_t i = 0; i < len; i++) {
            p[i] |= data[i] ^ 0xff;
        }
        if (meta) {
            for (uint32_t i = 0; i < FMI_META_BYTES; i++) {
                p[s->store_page_bytes + i] |= meta[i] ^ 0xff;
            }
        }
    } else {
        memcpy(p, data, MIN(len, s->page_stride));
        if (meta) {
            memcpy(p + s->store_page_bytes, meta, FMI_META_BYTES);
        }
    }
    result = nand_io_error(blk_pwrite(blk, (int64_t)page * s->page_stride,
                                     s->page_stride, p, 0), bus, ce, "program");
    if (result == FMI_STATUS_OK && s->overlay_dir) {
        nand_set_dirty(s, bus, ce, page);
    }
    return result;
}

static uint32_t nand_erase_block(S5L8930IOPState *s, int bus, uint32_t ce,
                                 uint32_t block)
{
    uint64_t first64 = (uint64_t)block * s->store_ppb;
    uint32_t first, result;
    BlockBackend *blk;

    if (first64 > UINT32_MAX ||
        (s->nand_dir && first64 + s->store_ppb > s->pages_per_ce)) {
        return FMI_STATUS_PARAM;
    }
    first = first64;
    if (nand_addr_bad(s, bus, ce, first)) {
        return FMI_STATUS_PARAM;
    }
    blk = nand_backend(s, bus, ce, first, true);
    if (!blk) {
        return FMI_STATUS_OK;
    }
    if (trace_event_get_state_backends(TRACE_S5L8930_NAND_LOG)) {
        TRACE_PRINTF(trace_s5l8930_nand_log, "NAND erase bus%d-ce%u block%x row%x\n", bus, ce, block, first);
    }
    /* Both formats encode erased pages as zero; QEMU guarantees zero reads
     * whether the file backend can unmap the extent or writes zeros itself. */
    result = nand_io_error(blk_pwrite_zeroes(blk, (int64_t)first * s->page_stride,
                              (int64_t)s->store_ppb * s->page_stride,
                              BDRV_REQ_MAY_UNMAP), bus, ce, "erase");
    if (result == FMI_STATUS_OK && s->overlay_dir) {
        for (uint32_t i = 0; i < s->store_ppb; i++) {
            nand_set_dirty(s, bus, ce, first + i);
        }
    }
    return result;
}

/* ---- MMIO -------------------------------------------------------------- */

static uint64_t iop_ctrl_read(void *opaque, hwaddr offset, unsigned size)
{
    S5L8930IOPState *s = opaque;

    switch (offset) {
    case IOP_CTRL:
        return s->running ? 0 : IOP_CTRL_STOPPED;
    case IOP_FW_BASE:
        return s->fw_base;
    case IOP_FW_SIZE:
        return s->fw_size_mask ? -s->fw_size & 0x3ffff000 : s->fw_size;
    case IOP_SELF:
        return s->self_addr;
    case 0x00 ... 0x3c:
        return s->ctrl_regs[offset / 4];
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodeled read 0x%04" HWADDR_PRIx "\n",
                      __func__, offset);
        return 0;
    }
}

static void iop_ctrl_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    S5L8930IOPState *s = opaque;

    switch (offset) {
    case IOP_CTRL:
        switch (value) {
        case IOP_CTRL_RUN:
            if (s->core) {
                s5l8930_iop_core_run(s->core, s->fw_base, s->fw_size);
                s->running = true;
            }
            break;
        case IOP_CTRL_STOP:
        case IOP_CTRL_HALT:
            if (s->core && s->running) {
                s5l8930_iop_core_stop(s->core);
            }
            s->running = false;
            break;
        default:
            qemu_log_mask(LOG_GUEST_ERROR, "%s: CTRL <- 0x%" PRIx64 "\n",
                          __func__, value);
            break;
        }
        break;
    case IOP_FW_BASE:
        s->fw_base = value;
        break;
    case IOP_FW_SIZE:
        s->fw_size = s->fw_size_mask ? -value & 0x3ffff000 : value;
        break;
    case IOP_SELF:
        s->self_addr = value;
        break;
    case 0x00 ... 0x3c:
        s->ctrl_regs[offset / 4] = value;
        qemu_log_mask(LOG_UNIMP, "%s: cache control 0x%04" HWADDR_PRIx " <- 0x%08" PRIx64 "\n",
                      __func__, offset, value);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unmodeled write 0x%04" HWADDR_PRIx
                      " <- 0x%08" PRIx64 "\n", __func__, offset, value);
        break;
    }
}

static const MemoryRegionOps iop_ctrl_ops = {
    .read = iop_ctrl_read,
    .write = iop_ctrl_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

/* ---- device ------------------------------------------------------------ */

static void s5l8930_iop_reset(DeviceState *dev)
{
    S5L8930IOPState *s = S5L8930_IOP(dev);
    int i;

    s->running = false;
    s->fw_base = s->fw_size = s->self_addr = 0;
    for (i = 0; i < NAND_BUSES; i++) {
        s->bytes_per_page[i] = 8192;
        s->bytes_per_spare[i] = 0x1b4;
        s->pages_per_block[i] = 128;
    }
}

static int64_t geometry_get(QDict *g, const char *key, Error **errp)
{
    QNum *n = qobject_to(QNum, qdict_get(g, key));
    int64_t v;

    if (!n || !qnum_get_try_int(n, &v)) {
        if (!*errp) {
            error_setg(errp, "geometry.json: missing integer \"%s\"", key);
        }
        return -1;
    }
    return v;
}

/*
 * Ownership stays in RAM until page data is durable. A stop or snapshot first
 * flushes all page backends, then writes and flushes the old-compatible bitmap.
 * OS writeback cannot publish an ownership bit ahead of its page data.
 * The existing writeback-failure latch reaches the host save/resume guard.
 * This is not cross-file power-loss atomicity; storage-generation publication
 * remains a separate host transaction.
 */
static void iop_vm_state(void *opaque, bool running, RunState state)
{
    S5L8930IOPState *s = opaque;
    int64_t t0 = g_get_monotonic_time();
    bool failed = qatomic_read(&iop_storage_failed);

    if (running) {
        return;
    }
    /* The vCPUs are paused: what the chips were doing ends before the pages are flushed and the owners published. */
    s5l8930_iop_nand_quiesce(DEVICE(s));
    for (int bus = 0; bus < NAND_BUSES; bus++) {
        for (int ce = 0; ce < NAND_CES; ce++) {
            BlockBackend *pages = s->overlay_dir ? s->ovl[bus][ce] : s->chip[bus][ce];
            int result = pages ? blk_flush(pages) : 0;
            if (result < 0) {
                failed = true;
                error_report("s5l8930-iop: NAND flush bus%d-ce%d: %s", bus, ce, strerror(-result));
            }
        }
    }
    /* Never publish new owners if any page backend failed durability. */
    if (!failed) {
        for (int bus = 0; bus < NAND_BUSES; bus++) {
            for (int ce = 0; ce < NAND_CES; ce++) {
                BlockBackend *bitmap = s->ownership[bus][ce];
                if (!bitmap || !s->ownership_pending[bus][ce]) {
                    continue;
                }
                int result = blk_pwrite(bitmap, 0, ((size_t)s->pages_per_ce + 7) / 8,
                                        s->dirty[bus][ce], 0);
                if (result >= 0) {
                    result = blk_flush(bitmap);
                }
                if (result < 0) {
                    failed = true;
                    error_report("s5l8930-iop: ownership publish bus%d-ce%d: %s",
                                 bus, ce, strerror(-result));
                } else {
                    s->ownership_pending[bus][ce] = false;
                }
            }
        }
    }
    if (failed) {
        qatomic_set(&iop_storage_failed, true);
        error_report("s5l8930-iop: NAND writeback failed; this session cannot be saved or resumed");
    } else {
        info_report("s5l8930-iop: NAND synced on stop in %" PRId64 " ms",
                    (g_get_monotonic_time() - t0) / 1000);
    }
}

/*
 * Open the page store under "nand"; with "nand-overlay" the base is mapped
 * read-only and every program/erase lands in the overlay directory (same
 * file layout plus a bus<b>-ce<c>.dirty bitmap of the pages it owns). A
 * device reset is "delete the overlay", a snapshot is "copy it".
 */
static void s5l8930_iop_realize(DeviceState *dev, Error **errp)
{
    S5L8930IOPState *s = S5L8930_IOP(dev);
    g_autofree char *path = NULL;
    g_autofree char *json = NULL;
    QObject *obj;
    QDict *g;
    Error *err = NULL;
    const char *id, *format;
    char *id_end;
    int64_t page_bytes, spare_bytes, ppb, blocks, ce_per_bus, buses;
    size_t size;
    int bus, ce;

    if (!s->nand_dir) {
        if (s->overlay_dir) {
            error_setg(errp, "nand-overlay needs a base nand store");
        }
        return;
    }
    if (s->overlay_dir && g_mkdir_with_parents(s->overlay_dir, 0755) < 0) {
        error_setg_errno(errp, errno, "cannot create %s", s->overlay_dir);
        return;
    }
    path = g_strdup_printf("%s/geometry.json", s->nand_dir);
    if (!g_file_get_contents(path, &json, NULL, NULL)) {
        error_setg(errp, "cannot read %s", path);
        return;
    }
    obj = qobject_from_json(json, &err);
    g = qobject_to(QDict, obj);
    if (!g) {
        if (!err) {
            error_setg(&err, "not a JSON object");
        }
        error_propagate_prepend(errp, err, "%s: ", path);
        qobject_unref(obj);
        return;
    }
    page_bytes = geometry_get(g, "page_bytes", &err);
    spare_bytes = geometry_get(g, "spare_bytes", &err);
    ppb = geometry_get(g, "pages_per_block", &err);
    blocks = geometry_get(g, "blocks_per_ce", &err);
    ce_per_bus = geometry_get(g, "ce_per_bus", &err);
    buses = geometry_get(g, "buses", &err);
    id = qdict_get_try_str(g, "chip_id");
    format = qdict_get_try_str(g, "storage_format");
    if (qdict_haskey(g, "storage_format") &&
        (!format || (strcmp(format, "nand-xor-ff-v2") &&
                     strcmp(format, "legacy-zero-blank-v1")))) {
        error_setg(errp, "%s: unsupported NAND storage_format", path);
        qobject_unref(obj);
        return;
    }
    s->nand_xor_ff = format && !strcmp(format, "nand-xor-ff-v2");
    if (err) {
        error_propagate(errp, err);
        qobject_unref(obj);
        return;
    }
    /* The store defines the page geometry; the chip population must match the model. */
    if (page_bytes <= 0 || spare_bytes < FMI_META_BYTES ||
        page_bytes > FMI_MAX_PAGE || spare_bytes > FMI_MAX_PAGE - page_bytes ||
        ppb <= 0 || blocks <= 0 || ppb > UINT32_MAX ||
        blocks > UINT32_MAX / ppb ||
        (uint64_t)(blocks * ppb) > SIZE_MAX / (page_bytes + spare_bytes) ||
        buses != NAND_BUSES || ce_per_bus != ctpop8(s->nand_ce_mask) ||
        !id || g_ascii_strtoull(id, &id_end, 16) != s->nand_id || *id_end) {
        error_setg(errp, "%s does not match the IOP model (%d buses x %d CE, "
                   "id 0x%08x) or has a bad page geometry", path, NAND_BUSES,
                   ctpop8(s->nand_ce_mask), s->nand_id);
        qobject_unref(obj);
        return;
    }
    qobject_unref(obj);
    for (bus = 0; bus < NAND_BUSES; bus++) {
        s->bytes_per_page[bus] = page_bytes;
        s->bytes_per_spare[bus] = spare_bytes;
        s->pages_per_block[bus] = ppb;
    }
    s->page_stride = page_bytes + spare_bytes;
    s->store_page_bytes = page_bytes;
    s->store_ppb = ppb;
    s->pages_per_ce = blocks * ppb;
    size = (size_t)s->pages_per_ce * s->page_stride;

    if (s->overlay_dir) {
        g_autofree char *marker = g_build_filename(s->overlay_dir, "storage-format", NULL);
        g_autofree char *saved = NULL;
        const char *expected = s->nand_xor_ff ? "nand-xor-ff-v2" : "legacy-zero-blank-v1";

        if (g_file_get_contents(marker, &saved, NULL, NULL)) {
            if (strcmp(saved, expected)) {
                error_setg(errp, "%s: NAND overlay format mismatch", marker);
                return;
            }
        } else if (s->nand_xor_ff) {
            GDir *dir = g_dir_open(s->overlay_dir, 0, NULL);
            bool empty = dir && !g_dir_read_name(dir);
            if (dir) {
                g_dir_close(dir);
            }
            if (!empty || !g_file_set_contents(marker, expected, -1, NULL)) {
                error_setg(errp, "%s: v2 requires an empty or explicitly v2 overlay", marker);
                return;
            }
        }
    }

    for (bus = 0; bus < NAND_BUSES; bus++) {
        for (ce = 0; ce < NAND_CES; ce++) {
            g_autofree char *f = NULL;

            if (!(s->nand_ce_mask & (1u << ce))) {
                continue;
            }
            f = g_strdup_printf("%s/bus%d-ce%d.pages", s->nand_dir, bus, ce);
            s->chip[bus][ce] = nand_image_open_file(dev, f, size, !s->overlay_dir, errp);
            if (!s->chip[bus][ce]) {
                return;
            }
            if (!s->overlay_dir) {
                continue;
            }
            g_free(f);
            f = g_strdup_printf("%s/bus%d-ce%d.pages", s->overlay_dir, bus, ce);
            s->ovl[bus][ce] = nand_image_open_file(dev, f, size, true, errp);
            if (!s->ovl[bus][ce]) {
                return;
            }
            g_free(f);
            f = g_strdup_printf("%s/bus%d-ce%d.dirty", s->overlay_dir, bus, ce);
            size_t bitmap_bytes = ((size_t)s->pages_per_ce + 7) / 8;
            s->ownership[bus][ce] = nand_image_open_file(dev, f, bitmap_bytes, true, errp);
            if (!s->ownership[bus][ce]) {
                return;
            }
            s->dirty[bus][ce] = g_malloc0(bitmap_bytes);
            int result = blk_pread(s->ownership[bus][ce], 0, bitmap_bytes,
                                   s->dirty[bus][ce], 0);
            if (result < 0) {
                error_setg(errp, "cannot read NAND ownership %s: %s", f, strerror(-result));
                return;
            }
        }
    }
#ifndef _WIN32
    /* Make the fixed filenames/format marker durable before any ownership
     * can reference them. Operations never create new entries afterward. */
    const char *write_dir = s->overlay_dir ? s->overlay_dir : s->nand_dir;
    int dirfd = open(write_dir, O_RDONLY | O_DIRECTORY);
    if (dirfd < 0 || fsync(dirfd) < 0) {
        error_setg_errno(errp, errno, "cannot sync NAND directory %s", write_dir);
        if (dirfd >= 0) {
            close(dirfd);
        }
        return;
    }
    close(dirfd);
#endif
    s->vm_state_entry = qemu_add_vm_change_state_handler(iop_vm_state, s);
}

static void s5l8930_iop_init(Object *obj)
{
    S5L8930IOPState *s = S5L8930_IOP(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    int i;

    /* K48 part; realize validates the page store against these. */
    for (i = 0; i < NAND_BUSES; i++) {
        s->bytes_per_page[i] = 8192;
        s->bytes_per_spare[i] = 0x1b4;
        s->pages_per_block[i] = 128;
    }

    memory_region_init_io(&s->ctrl_mr, obj, &iop_ctrl_ops, s,
                          TYPE_S5L8930_IOP, S5L8930_IOP_SIZE);
    sysbus_init_mmio(sbd, &s->ctrl_mr);
}

static int iop_pre_save(void *opaque)
{
    S5L8930IOPState *s = opaque;
    /* Direct QMP users need the same storage guard as the GUI, including
     * snapshots requested while the VM was already stopped. */
    iop_vm_state(s, false, RUN_STATE_SAVE_VM);
    if (qatomic_read(&iop_storage_failed)) {
        error_report("s5l8930-iop: snapshot refused after NAND I/O failure");
        return -EIO;
    }
    s->snapshot_format = s->nand_xor_ff ? 2 : 0;
    return 0;
}

static int iop_pre_load(void *opaque)
{
    S5L8930IOPState *s = opaque;
    s->snapshot_format = 0;
    return 0;
}

static int iop_post_load(void *opaque, int version)
{
    S5L8930IOPState *s = opaque;
    if (s->snapshot_format != (s->nand_xor_ff ? 2 : 0)) {
        error_report("s5l8930-iop: snapshot NAND storage format mismatch");
        return -EINVAL;
    }
    for (int bus = 0; bus < NAND_BUSES; bus++) {     /* the page buffers' bounds */
        if (!s->bytes_per_page[bus] || s->bytes_per_page[bus] > FMI_MAX_PAGE ||
            s->bytes_per_spare[bus] > FMI_MAX_PAGE - s->bytes_per_page[bus]) {
            return -EINVAL;
        }
    }
    return 0;
}

static const VMStateDescription vmstate_s5l8930_iop = {
    .name = TYPE_S5L8930_IOP,
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_save = iop_pre_save,
    .pre_load = iop_pre_load,
    .post_load = iop_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_V(snapshot_format, S5L8930IOPState, 2),
        VMSTATE_UNUSED(8),
        VMSTATE_BOOL(running, S5L8930IOPState),
        VMSTATE_UINT32(fw_base, S5L8930IOPState),
        VMSTATE_UINT32(fw_size, S5L8930IOPState),
        VMSTATE_UINT32(self_addr, S5L8930IOPState),
        VMSTATE_UNUSED(4 * IOP_VIC_COUNT + IOP_VIC_COUNT * IOP_VIC_REGS + 4 * IOP_MAX_ENDPOINTS),
        VMSTATE_UINT32_ARRAY(bytes_per_page, S5L8930IOPState, NAND_BUSES),
        VMSTATE_UINT32_ARRAY(bytes_per_spare, S5L8930IOPState, NAND_BUSES),
        VMSTATE_UINT32_ARRAY(pages_per_block, S5L8930IOPState, NAND_BUSES),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * Samsung 0x7294D7EC: 8 KiB pages, 128 pages/block, 0x1038 blocks/CE, the
 * iBoot-817 chip table's part for the 16 GB K48 (2 buses x 2 CEs). The DT
 * nand node (#ce, #ce-blocks, #block-pages, #page-bytes, #spare-bytes,
 * device-readid) must describe the same part.
 */
static const Property s5l8930_iop_properties[] = {
    DEFINE_PROP_UINT32("nand-id", S5L8930IOPState, nand_id, 0xb614d5ad),
    DEFINE_PROP_UINT8("nand-ce-mask", S5L8930IOPState, nand_ce_mask, 0xf),
    DEFINE_PROP_STRING("nand", S5L8930IOPState, nand_dir),
    DEFINE_PROP_STRING("nand-overlay", S5L8930IOPState, overlay_dir),
    DEFINE_PROP_LINK("core", S5L8930IOPState, core, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_BOOL("fw-size-mask", S5L8930IOPState, fw_size_mask, false),
};

static void s5l8930_iop_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = s5l8930_iop_realize;
    dc->vmsd = &vmstate_s5l8930_iop;
    device_class_set_props(dc, s5l8930_iop_properties);
    device_class_set_legacy_reset(dc, s5l8930_iop_reset);
}

static void s5l8930_iop_finalize(Object *obj)
{
    S5L8930IOPState *s = S5L8930_IOP(obj);
    if (s->vm_state_entry) {
        qemu_del_vm_change_state_handler(s->vm_state_entry);
    }
    for (int bus = 0; bus < NAND_BUSES; bus++) {
        for (int ce = 0; ce < NAND_CES; ce++) {
            if (s->ovl[bus][ce]) {
                blk_detach_dev(s->ovl[bus][ce], DEVICE(obj));
                blk_unref(s->ovl[bus][ce]);
            }
            if (s->chip[bus][ce]) {
                blk_detach_dev(s->chip[bus][ce], DEVICE(obj));
                blk_unref(s->chip[bus][ce]);
            }
            if (s->ownership[bus][ce]) {
                blk_detach_dev(s->ownership[bus][ce], DEVICE(obj));
                blk_unref(s->ownership[bus][ce]);
            }
            g_free(s->dirty[bus][ce]);
        }
    }
}

static const TypeInfo s5l8930_iop_info = {
    .name          = TYPE_S5L8930_IOP,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(S5L8930IOPState),
    .instance_init = s5l8930_iop_init,
    .instance_finalize = s5l8930_iop_finalize,
    .class_init    = s5l8930_iop_class_init,
};

static void s5l8930_iop_register_types(void)
{
    type_register_static(&s5l8930_iop_info);
}

type_init(s5l8930_iop_register_types)
