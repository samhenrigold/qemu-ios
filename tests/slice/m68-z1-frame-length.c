/* The original iPhone's Zephyr1 answers a frame-length read where each driver looks: 0x46's length at +1 (1.0), 0x64's
 * and 0x65's at +4 (AppleMultitouchSPI from 2.0, deviceGetResultLength), each followed by its byte sum. With the 1.0
 * layout for all three, 2.0's driver counted six errors and reloaded the chip's firmware at every touch.
 *
 * SLICE hw/arm/s5l8900_multitouch_z1.c fn z1_put16 z1_prepare
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define MT_INTERFACE_VERSION 1
#define Z1_MAX_PACKET 0x294
#define FAMILY 0x51
typedef struct { int unused; } IPodTouchMultitouchState;
typedef struct {
    IPodTouchMultitouchState parent_obj;
    uint8_t cmd, in[16], out[0x300], *frame;
    uint32_t out_len, upload_sum, frame_len;
} S5L8900MultitouchZ1State;
static uint32_t z1_report(IPodTouchMultitouchState *mt, uint8_t id, uint8_t *d) { d[0] = FAMILY; return 1; }
static void z1_take_frame(S5L8900MultitouchZ1State *s) {}
#include "slice.h"

int main(void)
{
    static uint8_t frame[0x134];
    S5L8900MultitouchZ1State s = { .frame = frame, .frame_len = sizeof(frame) };
    const uint8_t want[4] = { 0x01, 0x36, 0x00, 0x37 };     /* frame + its sum: 0x136 bytes, 0x01 + 0x36 */
    const struct { uint8_t cmd, at; } reads[] = { { 0x46, 1 }, { 0x64, 4 }, { 0x65, 4 } };

    for (int i = 0; i < 3; i++) {
        s.cmd = reads[i].cmd;
        z1_prepare(&s);
        assert(s.out_len == 8 && s.out[0] == 0xAA && !memcmp(s.out + reads[i].at, want, 4));
    }
    s.frame = NULL;                                          /* none waiting */
    z1_prepare(&s);
    assert(!s.out[4] && !s.out[5] && !s.out[6] && !s.out[7]);
    puts("PASS: a frame's length at +1 for 1.0's driver and at +4 for 2.0's");
}
