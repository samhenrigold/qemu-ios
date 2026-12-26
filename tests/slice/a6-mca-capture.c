/* What the microphone hears must reach native MCA DMA slots without changing
 * frame rate or losing the legacy stereo byte ordering.
 * SLICE hw/arm/s5l8930_i2s.c fn i2s_channels i2s_sample_bytes i2s_next_frame i2s_rx_read
 * CFLAGS -Wall -Wextra -Werror
 */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#define MAX(a, b) ((a) > (b) ? (a) : (b))
static unsigned ctpop32(uint32_t x)
{
    return __builtin_popcount(x);
}
static uint16_t lduw_le_p(const void *ptr)
{
    const uint8_t *p = ptr;
    return p[0] | p[1] << 8;
}
static void stw_le_p(void *ptr, uint16_t v)
{
    uint8_t *p = ptr;
    p[0] = v;
    p[1] = v >> 8;
}
static void stl_le_p(void *ptr, uint32_t v)
{
    uint8_t *p = ptr;
    for (int i = 0; i < 4; i++)
        p[i] = v >> (i * 8);
}
typedef struct {
    uint32_t frames[2], used;
} I2SMic;
typedef struct S5L8930I2SState {
    bool mca;
    uint32_t regs[1024];
    I2SMic mic;
    struct S5L8930I2SState *mic_port;
    unsigned rx_pos;
    uint8_t rx_frame[128];
} S5L8930I2SState;
/* two known frames, then silence (its own source: tests/slice/i2s-mic-file.c) */
static void i2s_mic_frame(I2SMic *m, uint8_t stereo[4])
{
    stl_le_p(stereo, m->used < 2 ? m->frames[m->used] : 0);
    m->used++;
}
#include "slice.h"
int main(void)
{
    S5L8930I2SState s = {0};
    s.mic.frames[0] = 0xfedc1234;
    assert(i2s_rx_read(&s, 1) == 0x34);
    assert(i2s_rx_read(&s, 1) == 0x12);
    assert(i2s_rx_read(&s, 2) == 0xfedc && !s.rx_pos && s.mic.used == 1);
    s.mca = true;
    s.regs[8 >> 2] = 0x1010;
    s.regs[0x38 >> 2] = 15;
    s.mic.used = 0;
    assert(i2s_rx_read(&s, 4) == 0xfedc1234);
    assert(i2s_rx_read(&s, 4) == 0xfedc1234 && !s.rx_pos && s.mic.used == 1);
    /* Native Codec signed S16 stays right-aligned in a four-byte word, once per frame, across slots. */
    s.regs[8 >> 2] = 0;
    s.mic.used = 0;
    assert(i2s_rx_read(&s, 4) == 0x00001234);
    assert(i2s_rx_read(&s, 4) == 0xfffffedc);
    assert(i2s_rx_read(&s, 4) == 0x00001234);
    assert(i2s_rx_read(&s, 4) == 0xfffffedc && !s.rx_pos);
    /* Every programmable channel mask fits; underrun is a whole silent frame. */
    s.regs[0x38 >> 2] = 0xffffffff;
    for (int i = 0; i < 32; i++)
        assert(!i2s_rx_read(&s, 4));
    assert(!s.rx_pos);
    /* Four slots must not advance the source clock four times as fast. */
    s.regs[0x38 >> 2] = 15;
    s.regs[8 >> 2] = 0x1010;
    s.mic = (I2SMic) {{0x00020001, 0x00040003}, 0};
    for (int slot = 0; slot < 8; slot++)
        assert(i2s_rx_read(&s, 2) == 1u + slot % 2 + slot / 4 * 2);
    assert(s.mic.used == 2 && !s.rx_pos);
    puts(
        "PASS: legacy stereo, MCA S16/S32 slots, underrun and maximum frame");
}
