/*
 * The iPod kept between visits to the page (docs/spikes/wasm/keep.mjs): what its memory holds differently from the saved
 * state the page starts from, its devices as QEMU saves them, and apart from those the GL bridge's, in /keep.gl, and the
 * pages the NAND's controller holds, in /keep.phys: only those since the last time, unless it's told all. The page keeps
 * the NAND and NOR it holds itself.
 */
#include "qemu/osdep.h"
#include "qemu/rcu.h"
#include "qapi/error.h"
#include "io/channel-file.h"
#include "system/cpus.h"
#include "system/ramblock.h"
#include "migration/ram.h"
#include "migration/qemu-file.h"
#include "migration/savevm.h"
#include "hw/arm/spike-probe.h"
#include "hw/arm/ipod_touch_fmss.h"

#ifdef __EMSCRIPTEN__
#define KEEP_PAGE 4096
#define KEEP_BUFFER (1 << 20)
#define KEEP_MAGIC 0x6b656570u

typedef struct KeepHash { uint64_t a, b; } KeepHash;
typedef struct KeepPage { uint32_t block, page; } KeepPage;

static KeepHash *base;      /* each page of each block as the saved state left it */

static KeepHash keep_hash(const void *page)
{
    const uint64_t *p = page;
    KeepHash h = { 0 };

    for (unsigned i = 0; i < KEEP_PAGE / 8; i++) {
        h.a = (rol64(h.a, 5) ^ p[i]) * 0x9e3779b97f4a7c15ULL;
        h.b = (rol64(h.b, 23) + p[i]) * 0xc2b2ae3d27d4eb4fULL;
    }
    return h;
}

/* each(page's address, its block and number, its place among all) for the memory a saved state carries. */
#define KEEP_EACH_PAGE(at, where, index) \
    RCU_READ_LOCK_GUARD(); \
    RAMBlock *block_; \
    uint32_t block_n = 0, index = 0; \
    RAMBLOCK_FOREACH_MIGRATABLE(block_) { \
        for (KeepPage where = { block_n, 0 }; where.page < block_->used_length / KEEP_PAGE; where.page++, index++) { \
            uint8_t *at = block_->host + (size_t)where.page * KEEP_PAGE;
#define KEEP_EACH_END } block_n++; }

static uint32_t keep_pages(void)
{
    uint32_t n = 0;
    KEEP_EACH_PAGE(at, where, index)
        (void)at;
        n++;
    KEEP_EACH_END
    return n;
}

void spike_keep_base(void)
{
    base = g_new(KeepHash, keep_pages());
    KEEP_EACH_PAGE(at, where, index)
        base[index] = keep_hash(at);
    KEEP_EACH_END
}

/* A file the page takes as it is written, and gives back as it is read (keep.mjs). */
static bool keep_part(const char *path, const char *mode, bool (*each)(FILE *, bool), bool all, Error **errp)
{
    FILE *f = fopen(path, mode);
    g_autofree char *buffer = g_malloc(KEEP_BUFFER);    /* each read or write goes to the page's own thread and back */
    bool ok = f && !setvbuf(f, buffer, _IOFBF, KEEP_BUFFER) && each(f, all) && !ferror(f);

    if (f && fclose(f)) {
        ok = false;
    }
    if (!ok) {
        error_setg(errp, "%s of the kept iPod: failed", path);
        return false;
    }
    return true;
}

/* NULL on the boards whose NAND has another controller, which holds no pages. */
static IPodTouchFMSSState *keep_nand(void)
{
    return (IPodTouchFMSSState *)object_resolve_path_type("", TYPE_IPOD_TOUCH_FMSS, NULL);
}

static bool keep_gl_to(FILE *f, bool all) { gles_snapshot_to(f); return true; }
static bool keep_nand_to(FILE *f, bool all) { if (keep_nand()) ipod_fmss_keep_to(keep_nand(), f, all); return true; }
static bool keep_nand_from(FILE *f, bool all) { return !keep_nand() || ipod_fmss_keep_from(keep_nand(), f); }
static bool keep_gl_from(FILE *f, bool all)
{
    struct stat st;
    return !fstat(fileno(f), &st) && gles_snapshot_from(f, st.st_size);
}

/* Both are streamed and not in the devices' state, which would hold each in one piece and write all of the NAND's. */
static void keep_apart(bool apart)
{
    gles_snapshot_apart(apart);
    if (keep_nand()) {
        ipod_fmss_keep_apart(keep_nand(), apart);
    }
}

SpikeKept *spike_keep_save(const char *devices, bool all, uint32_t *count, Error **errp)
{
    ERRP_GUARD();
    uint32_t n = 0;

    /* The devices first: the GL bridge writes its picture to memory. */
    QIOChannelFile *ioc = qio_channel_file_new_path(devices, O_WRONLY | O_CREAT | O_TRUNC, 0600, errp);
    if (!ioc) {
        return NULL;
    }
    QEMUFile *f = qemu_file_new_output(QIO_CHANNEL(ioc));
    object_unref(OBJECT(ioc));
    keep_apart(true);
    int ret = qemu_save_device_state(f, errp);
    keep_apart(false);
    if (qemu_fclose(f) < 0 || ret < 0) {
        if (!*errp) {
            error_setg(errp, "the devices could not be saved");
        }
        return NULL;
    }
    if (!keep_part("/keep.gl", "wb", keep_gl_to, all, errp) || !keep_part("/keep.phys", "wb", keep_nand_to, all, errp)) {
        return NULL;
    }
    SpikeKept *changed = g_new(SpikeKept, keep_pages());
    KEEP_EACH_PAGE(at, where, index)
        KeepHash h = keep_hash(at);
        if (h.a != base[index].a || h.b != base[index].b) {
            changed[n++] = (SpikeKept){ where.block, where.page, (uint32_t)(uintptr_t)at };
        }
    KEEP_EACH_END
    *count = n;
    return changed;
}

bool spike_keep_load(const char *memory, const char *devices, Error **errp)
{
    uint32_t head[2], n, i = 0;
    g_autofree KeepPage *changed = NULL;
    g_autofree char *buffer = g_malloc(KEEP_BUFFER);
    FILE *in = fopen(memory, "rb");

    if (!in || setvbuf(in, buffer, _IOFBF, KEEP_BUFFER) || fread(head, sizeof(head), 1, in) != 1 || head[0] != KEEP_MAGIC || (n = head[1]) > keep_pages() ||
        fread(changed = g_new(KeepPage, n + 1), sizeof(KeepPage), n, in) != n) {
        error_setg(errp, "the kept iPod's memory is damaged");
        return false;
    }
    KEEP_EACH_PAGE(at, where, index)
        if (i < n && changed[i].block == where.block && changed[i].page == where.page && fread(at, KEEP_PAGE, 1, in) == 1) {
            i++;
        }
    KEEP_EACH_END
    fclose(in);
    if (i != n) {
        error_setg(errp, "the kept iPod's memory is another machine's");
        return false;
    }
    QIOChannelFile *ioc = qio_channel_file_new_path(devices, O_RDONLY, 0, errp);
    if (!ioc) {
        return false;
    }
    QEMUFile *f = qemu_file_new_input(QIO_CHANNEL(ioc));
    object_unref(OBJECT(ioc));
    cpu_synchronize_all_pre_loadvm();
    keep_apart(true);
    int ret = qemu_load_device_state(f, errp);
    keep_apart(false);
    qemu_fclose(f);
    return ret >= 0 && keep_part("/keep.gl", "rb", keep_gl_from, true, errp) && keep_part("/keep.phys", "rb", keep_nand_from, true, errp);
}
#endif
