#ifndef IPOD_TOUCH_FMSS_H
#define IPOD_TOUCH_FMSS_H

#include <math.h>
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/notify.h"
#include "hw/core/sysbus.h"
#include "hw/core/hw-error.h"
#include "hw/core/irq.h"
#include "hw/arm/nand-image.h"

bool ipod_touch_fmss_io_failed(void);

#define TYPE_IPOD_TOUCH_FMSS                "ipodtouch.fmss"
OBJECT_DECLARE_SIMPLE_TYPE(IPodTouchFMSSState, IPOD_TOUCH_FMSS)

#define NAND_BYTES_PER_PAGE 4096
#define NAND_BYTES_PER_SPARE 64
/* Block geometry. The plane stride the driver uses is 0x80 pages, and every
 * populated run in the reference NAND image starts on a 0x80 boundary. */
#define NAND_PAGES_PER_BLOCK 128

#define FMSS__FMCTRL1             0x4
#define FMSS__CS_SCRIPT           0xC04
#define FMSS__CS_IRQ              0xC0C
#define FMSS__CS_IRQMASK          0xC10
#define FMSS__CS_BUF_RST_OK       0xC64
#define FMSS_CS_STATUS            0xC30
#define FMSS_STATUS_DONE          0x1         /* what every completed operation reported before */
#define FMSS_STATUS_CLEAN         (1u << 29)  /* the pages read were erased */
#define FMSS_CINFO_TARGET_ADDR    0xD08
#define FMSS_PAGES_IN_ADDR        0xD0C
#define FMSS_CS_BUF_ADDR          0xD10
#define FMSS_NUM_PAGES            0xD18
#define FMSS_PAGE_SPARE_OUT_ADDR  0xD1C
#define FMSS_PAGES_OUT_ADDR       0xD20
#define FMSS_CHUNKS_PER_PAGE      0xD28
#define FMSS_CSGENRC              0xD30
#define FMSS_SCRIPT_PARAM_D34     0xD34
#define FMSS_SCRIPT_PARAM_D38     0xD38
#define FMSS_SCRIPT_PARAM_D48     0xD48
#define FMSS_SCRIPT_PARAM_D4C     0xD4C
#define FMSS_SCRIPT_CSGENR15      0xD54
#define FMSS_SCRIPT_SCRATCH_D3C    0xD3C
#define FMSS_SCRIPT_SCRATCH_D7C    0xD7C

typedef struct IPodTouchFMSSState
{
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    NotifierList before_read; /* Observers; the controller never edits firmware. */
    qemu_irq irq;

    uint8_t *page_buffer;
    uint8_t *page_spare_buffer;

    uint32_t reg_cs_irq_bit;
    uint32_t reg_cs_ctrl;
    uint32_t reg_cs_irq_mask;
    uint32_t reg_cs_script;   /* guest PA of the sequencer program (0xC04) */
    QEMUTimer *completion_timer;
    uint32_t reg_cinfo_target_addr;
    uint32_t reg_pages_in_addr;
    uint32_t reg_cs_buf_addr;
    uint32_t reg_num_pages;
    uint32_t reg_page_spare_out_addr;
    uint32_t reg_pages_out_addr;
    uint32_t reg_csgenrc;
    uint32_t reg_chunks_per_page; /* Guest-supplied 2048-byte chunks/page. */
    uint32_t reg_script_param_d34; /* CPU-supplied sequencer parameter. */
    uint32_t reg_script_param_d38; /* CPU-supplied sequencer parameter. */
    uint32_t reg_script_param_d48; /* CPU-supplied sequencer parameter. */
    uint32_t reg_script_param_d4c; /* CPU-supplied sequencer parameter. */
    uint32_t reg_script_scratch_d3c; /* Sequencer-initialized result accumulator. */
    uint32_t reg_script_scratch_d7c; /* Saved sequencer auxiliary result. */
    uint32_t reg_script_csgenr15; /* Sequencer-owned chunk-loop state. */
    uint32_t reg_cs_status;       /* CSSTATUS (0xC30) of the last program run. */
    bool read_clean;              /* the read moved before the next run found only erased pages */
    /* A page transfer in its coroutine (fmss_transfer), the one written meanwhile, and a go waiting for it;
     * transient, never migrated. */
    bool transferring, go_pending;
    bool waits;                   /* the browser: the transfer begins when its pages are there */
    QEMUTimer *wait_timer;
    uint32_t transfer_op, transfer_next;
    char *nand_path;
    char *nand_overlay;   /* writable COW overlay dir, or NULL to discard writes */
    /* nand_path as a NAND image store (nand-image.h), written in place: no overlay, no packed base. */
    NANDImage *image;

    /*
     * Packed base image (see imgtools/pack_nand.py), mapped once at realize.
     * When this is set the base NAND is served from memory and nand_path is
     * never opened per page -- which is the difference between one memcpy and
     * an fopen/fread/fclose for every 4 KB the guest reads. NULL means the base
     * is still a directory of .page files.
     */
    const uint8_t *packed;
    size_t packed_size;
    const uint32_t *packed_index;   /* num_cs * pages_per_cs, 1-based, 0 = absent */
    const uint8_t *packed_records;
    size_t packed_record_count;   /* bounds the index's slot numbers */
    uint32_t packed_num_cs;
    uint32_t packed_pages_per_cs;
    uint32_t snapshot_mode; /* startup read/write semantics, checked on migration */
    GTree *erased_blocks; /* (cs << 24) | block, with owned one-byte markers */

    /*
     * Which pages the overlay actually holds, so a read that the overlay does
     * NOT have costs a hash lookup instead of a failed open().
     *
     * The overlay was consulted with fopen() on every single page read, on the
     * vCPU thread. That is invisible on a clean device -- almost every probe
     * misses -- but it is why a device with accumulated writes booted 2.5x
     * slower than a fresh one: the base image is mmap'd and free to read,
     * while every overlay probe was a syscall.
     */
    GHashTable *overlay_pages;
    bool overlay_indexed;
    /* Allocation blocks the volume in the base image covers; 0 until read out
     * of the image's GPT on first use. See fmss_total_blocks(). */
    uint32_t total_blocks;
    bool total_blocks_from_gpt;

    /*
     * Pages programmed since power-on, keyed by the *physical* (cs, page) the
     * guest addressed, holding page data followed by the guest's own spare.
     * The overlay on disk is written at the page's logical home instead (see
     * fmss_generated_layout), which is right for the persisted image but leaves
     * the physical page the FTL just programmed reading back as whatever the
     * base image had there. Flash does not work that way: a program makes that
     * page read back. This memory is serialized in VMState but not written to
     * disk: the mapping holds until the FTL is rebuilt at the next cold boot.
     *
     * It is keyed by physical page (4 chip selects of 4096 x 128 pages, checked
     * where a write script is read), so it is bounded by the size of the flash
     * rather than by how much the guest writes over the life of the session:
     * 4160 bytes a page, about 8.7 GB if every page were rewritten. A smaller
     * cap would lose pages the FTL reads back.
     * ponytail: held in RAM; spill it to a file beside the overlay if a session
     * that rewrites most of the flash ever matters.
     */
    GTree *phys_pages;
} IPodTouchFMSSState;

/* The pages it holds, for hw/arm/spike-keep.c: out of its state while that is saved or loaded, and as records in a file. */
void ipod_fmss_keep_apart(IPodTouchFMSSState *s, bool apart);
void ipod_fmss_keep_to(IPodTouchFMSSState *s, FILE *out, bool all);
bool ipod_fmss_keep_from(IPodTouchFMSSState *s, FILE *in);

#endif
