/* The I2S pacing timer stops when a guest leaves the block on without a sound,
 * and what comes next starts it again, in time with the sound. While there is
 * sound, no time is lost.
 *
 * SLICE hw/arm/ipod_touch_i2s.c define IT_I2S_IDLE_TICKS
 * SLICE hw/arm/ipod_touch_i2s.c fn it_i2s_pace_cb it_i2s_pace_again it_i2s_push
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define IT_I2S_PACE_PERIOD_NS 2000000
#define IT_I2S_RING_SIZE 64
#define QEMU_CLOCK_VIRTUAL 1
#define TRACE_IPOD_TOUCH_I2S_STALL_LOG 0
typedef struct { bool pending; int64_t when; } QEMUTimer;
typedef struct {
    bool enable, dma_req, pushed_since_tick;
    void *dmac, *dump;
    int dma_req_id;
    unsigned fifo_bytes, ring_level, ring_head, pace_debt, idle_ticks;
    int64_t pace_last_ns, last_push_ns;
    uint64_t total_bytes, dropped;
    struct { unsigned freq; } as;
    struct { unsigned control; } *amplifier;
    uint8_t ring[IT_I2S_RING_SIZE];
    uint32_t ring_format[IT_I2S_RING_SIZE / 4];
    QEMUTimer *pace_timer;
} IPodTouchI2SState;

static int64_t now;
static int64_t qemu_clock_get_ns(int c) { (void)c; return now; }
static bool timer_pending(QEMUTimer *t) { return t->pending; }
static void timer_mod(QEMUTimer *t, int64_t when) { t->pending = true; t->when = when; }
static bool trace_event_get_state_backends(int e) { (void)e; return false; }
static bool it_i2s_pace_enabled(void) { return true; }
static void pl080_set_dma_request(void *d, int id, bool level) { (void)d; (void)id; (void)level; }
static void it_i2s_update_voice(IPodTouchI2SState *s) { (void)s; }
static void it_i2s_push(IPodTouchI2SState *s, const uint8_t *buf, unsigned len);
static bool dma_answers;
static void it_i2s_update_dma_req(IPodTouchI2SState *s)
{
    static const uint8_t pcm[4];

    s->dma_req = s->enable && s->fifo_bytes < 32;
    if (dma_answers && !s->pushed_since_tick) {
        now += 1000; /* it takes its time */
        it_i2s_push(s, pcm, sizeof(pcm));
    }
}
static void it_i2s_stall_debug(IPodTouchI2SState *s) { (void)s; }
static void it_i2s_activate(IPodTouchI2SState *s) { (void)s; }
static void it_i2s_trace(IPodTouchI2SState *s, unsigned len) { (void)s; (void)len; }
static void it_i2s_pace_drain(IPodTouchI2SState *s)
{
    s->pushed_since_tick = false;
    s->fifo_bytes = s->ring_level = 0;
    s->pace_last_ns = now;
}
#include "slice.h"

static QEMUTimer timer;

static int ticks_until_it_stops(IPodTouchI2SState *s)
{
    for (int n = 0; n < 1000; n++) {
        if (!timer.pending) {
            return n;
        }
        timer.pending = false;
        now = timer.when;
        it_i2s_pace_cb(s);
    }
    return 1000;
}

int main(void)
{
    static const uint8_t pcm[4];
    IPodTouchI2SState s = { .enable = true, .pace_timer = &timer };

    timer_mod(&timer, now);
    int n = ticks_until_it_stops(&s);
    assert(n >= IT_I2S_IDLE_TICKS && n < 1000);

    now += 5000000000LL;
    it_i2s_push(&s, pcm, sizeof(pcm));
    assert(timer.pending && timer.when == now + IT_I2S_PACE_PERIOD_NS && s.pace_last_ns == now);

    /* A sound that pauses for less than that is paced all through. */
    for (int i = 0; i < 20; i++) {
        for (int j = 0; j < IT_I2S_IDLE_TICKS / 2; j++) {
            assert(timer.pending);
            timer.pending = false;
            now = timer.when;
            it_i2s_pace_cb(&s);
        }
        it_i2s_push(&s, pcm, sizeof(pcm));
    }

    /* The DMA answers within the tick, and the time that took still counts. */
    dma_answers = true;
    for (int i = 0; i < 100; i++) {
        int64_t tick = timer.when;

        assert(timer.pending);
        timer.pending = false;
        now = tick;
        it_i2s_pace_cb(&s);
        assert(s.pace_last_ns == tick);
    }
    puts("PASS: I2S pacing stops without a sound and goes on with the next");
    return 0;
}
