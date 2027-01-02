/* Guard iOS 4.3 PPN H2FMI behavior:
 * 1. MODE_ID must only return the PPN signature for CEs present in ce_mask
 *    (iOS 4.3 AppleIOPFMI probes CE0..CE15 per bus).
 * 2. PPN boot writes must multiply sector bytes by sector count from FMI_FORMAT
 *    so both iOS 5+ (0x20001 = 512 B) and iOS 4.3 (0x20003 = 1536 B) complete
 *    and signal CDMA sink_done.
 *
 * SLICE hw/arm/s5l8930_h2fmi.c define H2FMI_BUSES|H2FMI_WINDOW|H2FMI_BUF|H2FMI_QUEUE|FMI_|FMC_|ECC_|META_BYTES
 * SLICE hw/arm/s5l8930_h2fmi.c range typedef enum { MODE_NONE | #define PPN_READY
 * SLICE hw/arm/s5l8930_h2fmi.c fn h2fmi_format h2fmi_raw_read h2fmi_read_bytes h2fmi_transfer h2fmi_meta_per_page h2fmi_write_check
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define LOG_UNIMP 0
#define LOG_GUEST_ERROR 0
#define qemu_log_mask(...) ((void)0)
#define HT(...) ((void)0)

typedef uint64_t hwaddr;
typedef struct DeviceState DeviceState;
struct S5L8930H2FMIState;

static void stl_le_p(void *ptr, uint32_t v) { memcpy(ptr, &v, sizeof(v)); }
static uint32_t le32_to_cpu(uint32_t v) { return v; }

typedef struct H2FMIBus {
    struct S5L8930H2FMIState *s;
    int n;
    uint32_t fmi[0x40 / 4];
    uint32_t fmc[0x50 / 4];
    uint32_t ecc_summary;
    uint32_t ecc_q[64];
    uint32_t ecc_n;
    uint32_t mode;
    uint32_t ppn_features[0x10000];
    uint8_t ppn_opcode;
    uint32_t ppn_aux_off;
    unsigned ppn_queries;
    uint32_t row;
    bool read_pending;
    uint8_t unread;
    bool write_armed;
    uint32_t read_format;
    bool page_ok[8];
    uint32_t page_row[8];
    uint8_t page[8][0x8800];
    uint32_t stride;
    uint8_t data[64 * 0x8800], meta[64 * 64];
    uint32_t data_len, meta_len;
    uint32_t data_off, meta_off;
    uint8_t wdata[0x8800], wmeta[8 * 64];
    uint32_t wdata_len, wmeta_len;
    uint8_t wpage[8][0x8800], wpmeta[8][10];
    uint32_t wpage_len[8];
    int8_t pending_ce[256];
    uint32_t pending_n;
} H2FMIBus;

typedef struct S5L8930H2FMIState {
    DeviceState *iop;
    DeviceState *cdma;
    uint32_t fmc_off, ecc_off;
    uint64_t mmio_base;
    bool ppn;
    uint32_t ecc_blank_summary;
    bool cfg_v0;
    H2FMIBus bus[2];
} S5L8930H2FMIState;

static uint8_t test_ce_mask = 0x03;
static uint32_t test_page_bytes = 8192;
static int test_active_ce = 0;
static int irq_updates, cdma_kicks, sink_done_data, sink_done_meta;

static void s5l8930_iop_nand_info(DeviceState *iop, uint32_t *id,
                                  uint8_t *ce_mask, uint32_t *page_bytes)
{
    (void)iop;
    *id = 0xb614d5ad;
    *ce_mask = test_ce_mask;
    *page_bytes = test_page_bytes;
}
static bool h2fmi_busy(H2FMIBus *b, int ce) { (void)b; (void)ce; return false; }
static bool h2fmi_room(H2FMIBus *b, uint32_t n) { (void)b; (void)n; return true; }
static void h2fmi_update_irq(H2FMIBus *b) { (void)b; irq_updates++; }
static void h2fmi_seq_run(H2FMIBus *b) { (void)b; }
static int h2fmi_ce(H2FMIBus *b) { (void)b; return test_active_ce; }
static void s5l8930_cdma_kick(DeviceState *cdma) { (void)cdma; cdma_kicks++; }
static void s5l8930_cdma_sink_done(DeviceState *cdma, hwaddr addr, unsigned sz)
{
    (void)cdma;
    assert(sz == 4);
    if ((addr & 0xff) == 0x14) {
        sink_done_data++;
    } else if ((addr & 0xff) == 0x18) {
        sink_done_meta++;
    }
}

#include "slice.h"

int main(void)
{
    static S5L8930H2FMIState s;
    static const uint8_t ppn_id[8] = {0x50, 0x50, 0x4e, 1, 5, 5, 0, 0};
    static const uint8_t zeros[8] = {0};

    memset(&s, 0, sizeof(s));
    s.iop = (DeviceState *)1;
    s.cdma = (DeviceState *)2;
    s.ppn = true;
    s.mmio_base = 0x8f900000ULL;
    H2FMIBus *b = &s.bus[0];
    b->s = &s;
    b->n = 0;

    /* 1. PPN MODE_ID: populated CEs return PPN ID, unpopulated CEs (including
     *    CE8..CE15 probed by iOS 4.3 AppleIOPFMI) return all zeros. */
    test_ce_mask = 0x03; /* CE0 and CE1 populated */
    b->mode = MODE_ID;
    for (int ce = 0; ce < 16; ce++) {
        b->fmi[FMI_STATUS / 4] = 0;
        h2fmi_transfer(b, ce, false);
        assert(b->data_len == 8 && b->data_off == 0);
        if (ce < 2) {
            assert(memcmp(b->data, ppn_id, 8) == 0);
        } else {
            assert(memcmp(b->data, zeros, 8) == 0);
        }
    }

    /* 2. PPN boot write with iOS 4.3 FORMAT=0x20003 (3 x 512 = 1536 bytes in
     *    one transfer): must wait for all 1536 bytes, consume all of them, and
     *    signal CDMA sink_done on FMI_DATA. */
    b->mode = MODE_PAGE;
    b->fmi[FMI_CONTROL / 4] = 5;
    b->fmi[FMI_STATUS / 4] = 0;
    b->fmi[FMI_FORMAT / 4] = 0x00020003; /* 512 bytes/sector x 3 sectors */
    b->write_armed = true;
    test_active_ce = 0;
    sink_done_data = 0;

    uint8_t expected[1536];
    for (uint32_t i = 0; i < 1536; i++) {
        expected[i] = (uint8_t)(i & 0xff);
        b->wdata[i] = expected[i];
    }
    /* Only 512 bytes arrived so far: must NOT complete early. */
    b->wdata_len = 512;
    h2fmi_write_check(b);
    assert(b->write_armed == true);
    assert(b->wdata_len == 512);
    assert(sink_done_data == 0);

    /* All 1536 bytes arrived: must complete in one transfer and drain wdata. */
    b->wdata_len = 1536;
    h2fmi_write_check(b);
    assert(b->write_armed == false);
    assert(b->wdata_len == 0);
    assert(b->wpage_len[0] == 1536);
    assert(memcmp(b->wpage[0], expected, 1536) == 0);
    assert(b->fmi[FMI_STATUS / 4] & FMI_ST_DONE);
    assert(sink_done_data == 1);

    /* 3. iOS 5+ single-sector PPN boot phase (FORMAT=0x20001 = 512 bytes) still works. */
    b->wpage_len[0] = 0;
    b->fmi[FMI_STATUS / 4] = 0;
    b->fmi[FMI_FORMAT / 4] = 0x00020001;
    b->write_armed = true;
    b->wdata_len = 512;
    h2fmi_write_check(b);
    assert(b->write_armed == false);
    assert(b->wdata_len == 0);
    assert(b->wpage_len[0] == 512);
    assert(sink_done_data == 2);

    puts("PASS: PPN MODE_ID respects ce_mask (CE0..15) and ppn_boot handles 0x20003 (1536 B) and 0x20001 (512 B)");
    return 0;
}
