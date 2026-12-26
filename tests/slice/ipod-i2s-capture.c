/* The S5L8720/S5L8900 port's receive side, without a guest: while the block and RXCOM run, the FIFO fills at the frame
 * rate and its DMA request is up while it holds a frame, so the DMA (whose element reads drain it, and lower the
 * line) takes frames whole, in order and no faster than they come; a late tick's are made up; stopped, the line is
 * down, the microphone is off and a stray read gives silence. Unasked before this, the PL080 read a whole ring of
 * zeros in no time at all.
 *
 * SLICE include/hw/arm/ipod_touch_i2s.h define IT_I2S_(CMD_RUN)[[:space:]]
 * SLICE hw/arm/ipod_touch_i2s.c define IT_I2S_PACE_DEBT_MAX
 * SLICE hw/arm/ipod_touch_i2s.c fn it_i2s_rx_request it_i2s_rx_rate it_i2s_rx_update it_i2s_rx_fill it_i2s_rx_read
 * CFLAGS -Wall -Werror
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define QEMU_CLOCK_VIRTUAL 0
static int64_t now;
static int64_t qemu_clock_get_ns(int clock) { return now; }
typedef struct { unsigned rate; bool running; uint32_t frame; } I2SMic;
static void i2s_mic_run(I2SMic *m, unsigned rate, bool run) { m->rate = rate; m->running = run; }
static void i2s_mic_frame(I2SMic *m, uint8_t stereo[4]) { m->frame++; memcpy(stereo, &m->frame, 4); }
typedef struct {
    bool host_input, rx_running, rx_req;
    unsigned enable, rxcom, rx_pos;
    uint32_t rx_bytes;
    uint8_t rx_frame[4];
    int64_t rx_last_ns;
    uint64_t rx_fraction;
    struct { int freq; } as;
    uint32_t input_rate;
    I2SMic mic;
    int dma_rx_req_id;
    void *dmac;
} IPodTouchI2SState;
static void pl080_set_dma_request(void *dmac, int id, bool level);
#include "slice.h"

static IPodTouchI2SState s = {.host_input = true, .dma_rx_req_id = 11, .as.freq = 44100, .dmac = &s};
static bool line, dma = true;
static uint32_t taken;
static void pl080_set_dma_request(void *dmac, int id, bool level)
{
    assert(id == 11);
    line = level;
    while (line && dma) {           /* a halfword an element, as the driver programs it */
        uint32_t frame = it_i2s_rx_read(&s, 2);

        frame |= it_i2s_rx_read(&s, 2) << 16;
        assert(frame == ++taken);
    }
}

int main(void)
{
    assert(!it_i2s_rx_read(&s, 2) && !s.mic.frame);
    s.rxcom = IT_I2S_CMD_RUN;
    it_i2s_rx_update(&s);
    assert(!s.mic.running);         /* the block is off */
    s.enable = 1;
    it_i2s_rx_update(&s);
    assert(s.mic.running && s.mic.rate == 44100 && !line);
    for (int tick = 0; tick < 500; tick++) {
        now += 2000000;
        it_i2s_rx_fill(&s);
    }
    assert(taken == 44100 && !line);
    now += 100000000;               /* the host stalled */
    it_i2s_rx_fill(&s);
    assert(taken == 48510);
    dma = false;
    now += 10000000000;             /* the guest did: no more than half a lap waits */
    it_i2s_rx_fill(&s);
    assert(line && s.rx_bytes == IT_I2S_PACE_DEBT_MAX);
    s.rxcom = 0;
    it_i2s_rx_update(&s);
    assert(!line && !s.mic.running && !it_i2s_rx_read(&s, 2));

    s.input_rate = 8000;            /* the iPhone's modem: its own rate, not the speaker's */
    s.rxcom = IT_I2S_CMD_RUN;
    it_i2s_rx_update(&s);
    dma = true;
    uint32_t before = taken = s.mic.frame;
    now += 100000000;
    it_i2s_rx_fill(&s);
    assert(s.mic.rate == 8000 && taken == s.mic.frame && taken == before + 800);
    return 0;
}
