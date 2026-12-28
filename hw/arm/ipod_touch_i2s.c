/*
 * S5L8720 I2S controller for the iPod touch 2G.
 *
 * The guest never writes PCM itself: it points a PL080 channel at the TX FIFO (0x3CA00010), and hw/dma/pl080.c
 * hands over what the FIFO has room for. We queue those bytes and feed them to a SWVoiceOut.
 *
 * Use `-audio driver=wav,path=...`, NOT `-audiodev`. A sound card created in C
 * resolves its backend through the DEFAULT audiodev list, and only `-audio`
 * populates that; with `-audiodev` alone the device is silent.
 *
 * Sample format: 16-bit stereo little-endian, clocked by the codec's LRCLK (the N72's CS42L58, the M68's and
 * N45's WM8758), which masters the frame clock on every board this model serves (TX config bit 20: see
 * hw/arm/s5l8930_i2s.c).
 * System sounds use 44100 Hz, but movie playback can change the codec clock
 * (for example register 05: cb -> d3 selects 22050 Hz). QEMU's audio mixer converts to the host output rate.
 */

#include "qemu/osdep.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod_touch_i2s.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "hw/core/cpu.h"
#include "cpu.h"

#include <math.h>
#include "trace.h"
#include "hw/trace-printf.h"

static bool it_i2s_debug(void)
{
    return trace_event_get_state_backends(TRACE_IPOD_TOUCH_I2S_LOG);
}

#define IT_I2S_DPRINTF(fmt, ...) \
    do { if (it_i2s_debug()) { \
        TRACE_PRINTF(trace_ipod_touch_i2s_log, "[i2s] " fmt, ## __VA_ARGS__); } } while (0)

/*
 * The controller-ready interrupt (GPIO group 1, bit 12 -- see the header).
 *
 * AppleS5L8720X programs no PL080 channel until it has seen this interrupt: its channel start enables the
 * source on the i2s0 nub and sleeps up to 10 s, and a timeout there is "AppleARMIISAudioDevice: could not
 * start DMA: device is not ready".
 *
 * It comes a while after the setup writes, because the driver enables the source only after them and a latch
 * set earlier may not be redelivered. And it repeats: the handler (c0565c2c, 3.1.3) wakes nobody on the first
 * interrupt if the wait state is still 1, it only records 2; the next one wakes the sleeper.
 */
#define IT_I2S_READY_DELAY_NS  (2 * 1000 * 1000)
#define IT_I2S_READY_PERIOD_NS (2 * 1000 * 1000)
/* 64 x 2 ms = 128 ms of interrupts per start: two orders of magnitude more than
 * the handshake needs, three orders inside the driver's 10 s deadline, and it
 * leaves nothing ticking once a sound is over. */
#define IT_I2S_READY_TICKS     64

static void it_i2s_ready_cb(void *opaque)
{
    IPodTouchI2SState *s = (IPodTouchI2SState *)opaque;
    uint32_t bit = 1u << s->ready_bit;

    if (!s->sysic || !s->enable || s->ready_ticks == 0) {
        return;         /* block powered down, or the burst is spent */
    }
    s->ready_ticks--;
    /* The driver masks the source once its handshake completes. The tick budget, not the mask, ends the burst:
     * the driver unmasks only after the register writes that arm us. */
    if (s->sysic->gpio_int_enabled[s->ready_group] & bit) {
        s->sysic->gpio_int_status[s->ready_group] |= bit;
        qemu_irq_raise(s->sysic->gpio_irqs[s->ready_group]);
        s->ready_irqs++;
        if (s->ready_irqs <= 8) {
            IT_I2S_DPRINTF("ready irq #%" PRIu64 ": gpio group %d bit %d\n",
                           s->ready_irqs, s->ready_group, s->ready_bit);
        }
    }
    timer_mod(s->ready_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + IT_I2S_READY_PERIOD_NS);
}

static void it_i2s_arm_ready(IPodTouchI2SState *s)
{
    if (!s->ready_timer || !s->sysic) {
        return;
    }
    s->ready_ticks = IT_I2S_READY_TICKS;
    timer_mod(s->ready_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + IT_I2S_READY_DELAY_NS);
}

/*
 * TX FIFO pacing.
 *
 * The guest's IOAudio engine fills its ring in real time, just ahead of the play position, on the DMA's
 * per-period interrupts. So the DMA needs a clock, or it copies the whole ring while it is still silence: the
 * block drains its TX FIFO at the sample rate and asserts its DMA request while the FIFO has room.
 *
 * The drain is computed from the virtual clock rather than counted in ticks, so
 * a late or coalesced timer callback cannot inflate the rate.
 */
static void it_i2s_update_dma_req(IPodTouchI2SState *s)
{
    bool want;

    if (!s->dmac) {
        return;
    }
    want = s->enable && s->fifo_bytes < s->fifo_depth;
    if (want == s->dma_req) {
        return;
    }
    s->dma_req = want;
    /* Raising re-enters the DMA controller, which will write PCM back into this
     * device; lowering never does. it_i2s_push() only ever raises fifo_bytes,
     * so it can only lower the line, and the recursion terminates. */
    pl080_set_dma_request(s->dmac, s->dma_req_id, want);
}

/*
 * Advance the modeled FIFO by however much time has passed.
 *
 * What a host stall longer than the FIFO's 11.6 ms leaves undrained is carried as a debt, never dropped: a
 * sample clock that falls behind makes the guest's engine resync its mix cursor forward, over pages that then
 * play as silence. The debt is bounded, and cleared at every stream boundary so that an idle gap can't
 * fast-forward the next sound.
 */
#define IT_I2S_PACE_DEBT_MAX 32768u     /* bytes; ~186 ms, half a ring lap */

static void it_i2s_pace_drain(IPodTouchI2SState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t elapsed;
    uint64_t bytes;
    unsigned frame = 2 * s->as.nchannels;   /* 16-bit samples */

    if (s->pace_last_ns == 0) {
        s->pace_last_ns = now;
        return;
    }
    elapsed = now - s->pace_last_ns;
    if (elapsed <= 0) {
        return;
    }
    s->pace_last_ns = now;

    /*
     * Debt chases host stalls only. If the tick is on time, the request line is up and the PL080 still gave us
     * nothing, the guest's descriptor chain is the limiter, and catching up would read pages the mixer has not
     * written yet: forgive the debt.
     */
    if (elapsed < 3 * IT_I2S_PACE_PERIOD_NS &&
        s->fifo_bytes == 0 && s->dma_req && !s->pushed_since_tick) {
        s->pace_debt = 0;
        return;
    }
    s->pushed_since_tick = false;

    /* Preserve fractional bytes across ticks: e.g. 44.1 kHz stereo drains
     * 352.8 bytes per 2 ms, not 352. Dropping the fraction causes clock drift. */
    bytes = (uint64_t)s->as.freq * frame * (uint64_t)elapsed + s->pace_fraction;
    s->pace_fraction = bytes % 1000000000ULL;
    bytes /= 1000000000ULL;
    /* Repay debt gradually, at most 25% over the real rate: after a stall of the whole process the guest's mixer
     * is as far behind as the DMA, and an instant burst would read pages it has not rewritten. */
    uint64_t due = bytes + s->pace_debt;
    uint64_t budget = bytes + bytes / 4;
    uint64_t apply = MIN(due, budget);

    s->pace_debt = MIN(due - apply, (uint64_t)IT_I2S_PACE_DEBT_MAX);
    bytes = apply;
    if (bytes >= s->fifo_bytes) {
        /* Whatever the FIFO could not supply is still owed, not forgotten. */
        s->pace_debt = MIN(s->pace_debt + (bytes - s->fifo_bytes),
                           (uint64_t)IT_I2S_PACE_DEBT_MAX);
        s->fifo_bytes = 0;
    } else {
        s->fifo_bytes -= bytes;
    }
}

/*
 * -trace ipod_touch_i2s_stall_log: once per pause of >10 ms in a running stream, the FIFO model, the request
 * line and the PL080 channel-5 registers, which name what holds the DMA back.
 */
static void it_i2s_stall_debug(IPodTouchI2SState *s)
{
    static int64_t episode_reported;
    int64_t now;

    if (!trace_event_get_state_backends(TRACE_IPOD_TOUCH_I2S_STALL_LOG) || !s->running || !s->dmac || s->last_push_ns == 0) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (now - s->last_push_ns < 10 * 1000 * 1000) {
        episode_reported = 0;
        return;
    }
    if (episode_reported) {
        return;
    }
    episode_reported = 1;
    TRACE_PRINTF(trace_ipod_touch_i2s_stall_log, "[i2s-stall] t=%" PRId64 " no push for %.1f ms: "
            "fifo=%u/%u debt=%u req=%d req_single=%08x running=%d | "
            "ch5 src=%08x dest=%08x lli=%08x ctrl=%08x conf=%08x\n",
            now, (now - s->last_push_ns) / 1e6,
            s->fifo_bytes, s->fifo_depth, s->pace_debt, s->dma_req,
            s->dmac->req_single, s->dmac->running,
            s->dmac->chan[5].src, s->dmac->chan[5].dest,
            s->dmac->chan[5].lli, s->dmac->chan[5].ctrl,
            s->dmac->chan[5].conf);
}

static void it_i2s_update_voice(IPodTouchI2SState *s);

/* The DMA is asked while the RX FIFO holds a frame. Raising the line runs the DMA, whose reads lower it. */
static void it_i2s_rx_request(IPodTouchI2SState *s)
{
    bool want = s->rx_bytes >= sizeof(s->rx_frame);

    if (want != s->rx_req && s->dmac) {
        s->rx_req = want;
        pl080_set_dma_request(s->dmac, s->dma_rx_req_id, want);
    }
}

static unsigned it_i2s_rx_rate(IPodTouchI2SState *s)
{
    return s->input_rate ? s->input_rate : s->as.freq;
}

/* Whether the guest records, and at what rate, for the microphone (hw/arm/i2s_mic.c). */
static void it_i2s_rx_update(IPodTouchI2SState *s)
{
    bool run = s->host_input && s->enable && (s->rxcom & 0x7) == IT_I2S_CMD_RUN;

    if (run != s->rx_running) {
        s->rx_running = run;
        s->rx_bytes = s->rx_pos = 0;
        s->rx_fraction = 0;
        s->rx_last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        it_i2s_rx_request(s);
    }
    i2s_mic_run(&s->mic, it_i2s_rx_rate(s), run);
}

/* The FIFO fills at the frame rate. What a late tick owes comes at once, up to half a lap of the guest's ring. */
static void it_i2s_rx_fill(IPodTouchI2SState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t frames = it_i2s_rx_rate(s) * (uint64_t)(now - s->rx_last_ns) + s->rx_fraction;

    s->rx_last_ns = now;
    s->rx_fraction = frames % 1000000000ULL;
    s->rx_bytes = MIN(s->rx_bytes + frames / 1000000000ULL * sizeof(s->rx_frame), IT_I2S_PACE_DEBT_MAX);
    it_i2s_rx_request(s);
}

static uint32_t it_i2s_rx_read(IPodTouchI2SState *s, unsigned size)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < size && s->rx_bytes; i++, s->rx_bytes--) {
        if (!s->rx_pos) {
            i2s_mic_frame(&s->mic, s->rx_frame);
        }
        v |= (uint32_t)s->rx_frame[s->rx_pos] << (8 * i);
        s->rx_pos = (s->rx_pos + 1) % sizeof(s->rx_frame);
    }
    it_i2s_rx_request(s);
    return v;
}

static void it_i2s_pace_cb(void *opaque)
{
    IPodTouchI2SState *s = (IPodTouchI2SState *)opaque;

    it_i2s_update_voice(s);
    if (!s->enable) {
        s->dma_req = false;
        if (s->dmac) {
            pl080_set_dma_request(s->dmac, s->dma_req_id, false);
        }
        return;         /* block powered down: stop the timer */
    }
    it_i2s_pace_drain(s);
    it_i2s_update_dma_req(s);
    if (s->rx_running) {
        it_i2s_rx_fill(s);
    }
    it_i2s_stall_debug(s);
    timer_mod(s->pace_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + IT_I2S_PACE_PERIOD_NS);
}

static void it_i2s_pace_start(IPodTouchI2SState *s)
{
    if (!s->pace_timer) {
        return;
    }
    s->pace_last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->pace_fraction = 0;
    /* A new stream starts on real time, owing nothing. */
    s->pace_debt = 0;
    it_i2s_update_dma_req(s);
    timer_mod(s->pace_timer, s->pace_last_ns + IT_I2S_PACE_PERIOD_NS);
}

/* Drain the PCM ring into the audio backend, up to `free_bytes` of headroom. */
static void it_i2s_drain(IPodTouchI2SState *s, int free_bytes)
{
    uint8_t amplified[4096];
    while (free_bytes > 0 && s->ring_level >= 4) {
        uint32_t format = s->ring_format[s->ring_tail / 4];
        if ((format >> 9) != s->voice_rate) {
            /* Reopening a voice inside its callback can invalidate the audio
             * iterator. The existing device timer runs outside that callback. */
            timer_mod(s->pace_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            break;
        }
        double out = s->codec ? cs42l58_output_gain(s->codec) : 1.0;
        double gain[2] = { out, out };
        if (format & 0x100) {
            gain[0] *= lm48821_gain(format & 0xff, 0);
            gain[1] *= lm48821_gain(format & 0xff, 1);
        }
        uint32_t contig = IT_I2S_RING_SIZE - s->ring_tail; /* bytes to buffer end */
        uint32_t chunk = s->ring_level;
        if (chunk > (uint32_t)free_bytes) {
            chunk = free_bytes;
        }
        if (chunk > contig) {
            chunk = contig;
        }
        /* Whole stereo frames only: a callback can end on a partial DMA element. */
        chunk = MIN(chunk, sizeof(amplified)) & ~3u;
        if (!chunk) {
            break;
        }
        for (unsigned i = 4; i < chunk; i += 4) {
            if (s->ring_format[(s->ring_tail + i) / 4] != format) {
                chunk = i;
                break;
            }
        }
        for (unsigned i = 0; i < chunk; i += 2) {
            int16_t sample = lduw_le_p(s->ring + s->ring_tail + i);
            long value = lrint(sample * gain[(i / 2) & 1]);
            stw_le_p(amplified + i, CLAMP(value, INT16_MIN, INT16_MAX));
        }
        size_t written = audio_be_write(s->audio_be, s->voice, amplified, chunk);
        if (written == 0) {
            break;
        }
        s->ring_tail = (s->ring_tail + written) % IT_I2S_RING_SIZE;
        s->ring_level -= written;
        free_bytes -= written;
    }
}

/* SWVoiceOut wants more data. */
static void it_i2s_out_cb(void *opaque, int free_bytes)
{
    IPodTouchI2SState *s = (IPodTouchI2SState *)opaque;
    if (s->ring_level) {
        IT_I2S_DPRINTF("out_cb free=%d level=%u\n", free_bytes, s->ring_level);
    }
    it_i2s_drain(s, free_bytes);

    /* When the guest has halted TX and we've flushed everything, park the
     * voice so the backend stops pulling silence. */
    if (!s->running && s->ring_level == 0 && s->active) {
        audio_be_set_active_out(s->audio_be, s->voice, 0);
        s->active = 0;
        /* Next sound prebuffers again from scratch. */
        s->prefilled = false;
        s->prefill_start_ns = 0;
    }
}

static void it_i2s_update_voice(IPodTouchI2SState *s)
{
    if (!s->card_ok || s->ring_level < 4) return;
    unsigned rate = s->ring_format[s->ring_tail / 4] >> 9;
    if (rate == s->voice_rate) return;
    struct audsettings as = s->as;
    as.freq = rate;
    s->voice = audio_be_open_out(s->audio_be, s->voice, "ipod-i2s.out", s,
                           it_i2s_out_cb, &as);
    if (!s->voice) {
        warn_report("ipod i2s: could not change output rate to %u", rate);
        s->active = false;
        return;
    }
    s->voice_rate = rate;
    audio_be_set_volume_out_lr(s->audio_be, s->voice, 0, 255, 255);
    audio_be_set_active_out(s->audio_be, s->voice, s->active);
}

static void it_i2s_clock_update(void *opaque, ClockEvent event)
{
    IPodTouchI2SState *s = opaque;
    unsigned rate = clock_get_hz(s->lrclk);

    if (!rate || rate == s->as.freq) {
        return;
    }
    /* The codec derives LRCLK from guest register bits; a host voice and the
     * pacing arithmetic only make sense for an audio rate (post_load's range). */
    if (rate < 8000 || rate > 192000) {
        qemu_log_mask(LOG_GUEST_ERROR, "ipod i2s: codec LRCLK %u Hz ignored\n", rate);
        return;
    }
    /* Account for the elapsed interval using the old clock first. */
    if (s->enable) {
        it_i2s_pace_drain(s);
    }
    s->as.freq = rate;
    s->pace_debt = 0;
    s->pace_fraction = 0;
    it_i2s_rx_update(s);
    IT_I2S_DPRINTF("codec LRCLK <- %u Hz\n", rate);
}

/*
 * Host-side prebuffer.
 *
 * CoreAudio plays nothing in a period where less than one device buffer (512 frames) is queued, and the TX FIFO
 * delivers just in time. So hold the first IT_I2S_PREBUFFER_BYTES back before starting the voice: from then on
 * both sides run in real time and the lead persists. A deeper FIFO is no substitute: see IT_I2S_FIFO_BYTES.
 *
 * At the deadline the voice starts anyway, so a short or stalled stream still plays.
 */
static bool it_i2s_prefill_ready(IPodTouchI2SState *s)
{
    int64_t now;

    if (s->prefilled || s->ring_level >= s->prebuffer) {
        return true;
    }
    /* No early start while TX is stopped: it_i2s_align_frame() pushes pad bytes during setup, and they would
     * start the voice before the stream. The TXCOM halt starts a clip shorter than the prebuffer. */
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (s->prefill_start_ns == 0) {
        s->prefill_start_ns = now;
        return false;
    }
    return now - s->prefill_start_ns >= IT_I2S_PREFILL_DEADLINE_NS;
}

static void it_i2s_activate(IPodTouchI2SState *s)
{
    if (!s->card_ok || !s->voice || s->active) {
        return;
    }
    if (!it_i2s_prefill_ready(s)) {
        return;
    }
    s->prefilled = true;
    audio_be_set_active_out(s->audio_be, s->voice, 1);
    s->active = 1;
}

static void it_i2s_push(IPodTouchI2SState *s, const uint8_t *buf, unsigned len)
{
    unsigned i;

    s->total_bytes += len;
    /* The bytes just clocked into the TX FIFO. Charge them before anything
     * else: this runs inside the DMA controller's own transfer loop, and the
     * request line we lower here is what ends the burst. */
    s->fifo_bytes += len;
    s->pushed_since_tick = true;
    /* Only the stall log reads it, and this runs for every 4-byte element:
     * the clock read was a fifth of the main loop's time under the BQL. */
    if (trace_event_get_state_backends(TRACE_IPOD_TOUCH_I2S_STALL_LOG)) {
        s->last_push_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }

    for (i = 0; i < len; i++) {
        if (s->ring_level >= IT_I2S_RING_SIZE) {
            s->dropped += (len - i);
            break;
        }
        if (!(s->ring_head & 3)) {
            s->ring_format[s->ring_head / 4] = ((uint32_t)s->as.freq << 9) |
                (s->amplifier && !(s->codec && s->codec->headphones) ? 0x100 | s->amplifier->control : 0);
        }
        s->ring[s->ring_head] = buf[i];
        s->ring_head = (s->ring_head + 1) % IT_I2S_RING_SIZE;
        s->ring_level++;
    }

    it_i2s_activate(s);
    it_i2s_update_dma_req(s);
}

/*
 * Put the stream back on a left-channel boundary.
 *
 * A DMA channel stops at an arbitrary element, so a stream can end on an odd 16-bit sample. The real serializer
 * takes the channel from LRCLK and starts each stream on the left after the FIFO reset this register does; our
 * byte stream would swap left and right for every stream that follows. Pad the frame with silence.
 */
static void it_i2s_align_frame(IPodTouchI2SState *s)
{
    unsigned frame = 2 * s->as.nchannels;
    /* Of the ring, not total_bytes, which includes what a reset or an overflow discarded. */
    unsigned rem = s->ring_head % frame;
    uint8_t pad[8] = { 0 };

    if (rem) {
        it_i2s_push(s, pad, frame - rem);
    }
}

/* -trace ipod_touch_i2s_dmac_log: register accesses in the same ordered log as pl080_dmac_log. */
static void it_i2s_dmac_mark(hwaddr offset, uint32_t val, bool write)
{
    uint32_t pc = 0;

    if (!trace_event_get_state_backends(TRACE_IPOD_TOUCH_I2S_DMAC_LOG) ||
        offset == IT_I2S_TXFIFO) {
        return;
    }
    if (current_cpu) {
        pc = ARM_CPU(current_cpu)->env.regs[15];
    }
    TRACE_PRINTF(trace_ipod_touch_i2s_dmac_log, "[i2s  ] %c %03x                %08x  pc=%08x\n",
            write ? 'W' : 'R', (unsigned)offset, val, pc);
}

static uint64_t ipod_touch_i2s_read(void *opaque, hwaddr offset, unsigned size)
{
    IPodTouchI2SState *s = (IPodTouchI2SState *)opaque;

    uint32_t val;

    switch (offset) {
    case IT_I2S_ENABLE:
        /* Bit 1 is read-only status: the block has stopped (bit 0 clear). The iOS 4.0 betas 1-3 spin on it
         * at power-off with no timeout, so an echo of the write hangs their shutdown. */
        val = (s->enable & ~IT_I2S_ENABLE_IDLE) | (s->enable & 1 ? 0 : IT_I2S_ENABLE_IDLE);
        break;
    case IT_I2S_TXCON:  val = s->txcon;  break;
    case IT_I2S_TXCOM:  val = s->txcom;  break;
    case IT_I2S_RXCON:  val = s->rxcon;  break;
    case IT_I2S_RXCOM:  val = s->rxcom;  break;
    case IT_I2S_TXFCTL: val = s->txfctl; break;
    case IT_I2S_CLKDIV: val = s->clkdiv; break;
    case IT_I2S_RXFIFO: val = it_i2s_rx_read(s, size); break;
    default:            val = 0;         break;
    }

    IT_I2S_DPRINTF("R %02x -> %08x\n", (unsigned)offset, val);
    it_i2s_dmac_mark(offset, val, false);
    return val;
}

static void ipod_touch_i2s_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    IPodTouchI2SState *s = (IPodTouchI2SState *)opaque;

    it_i2s_dmac_mark(offset, (uint32_t)value, true);
    if (offset != IT_I2S_TXFIFO) {
        IT_I2S_DPRINTF("W %02x <- %08x\n", (unsigned)offset, (uint32_t)value);
    }

    if (offset == IT_I2S_TXFIFO) {
        /* PCM element, native (little) endian; store raw bytes in order. */
        uint8_t bytes[8];
        unsigned n = size > sizeof(bytes) ? sizeof(bytes) : size;
        for (unsigned i = 0; i < n; i++) {
            bytes[i] = (value >> (8 * i)) & 0xff;
        }
        it_i2s_push(s, bytes, n);
        return;
    }

    switch (offset) {
    case IT_I2S_ENABLE:
        s->enable = value;
        IT_I2S_DPRINTF("enable <- 0x%" PRIx64 "\n", value);
        /* The block's clock. While it is running the TX FIFO empties at the
         * sample rate, which is the only thing that paces the DMA. */
        if (s->enable) {
            s->fifo_bytes = 0;
            it_i2s_pace_start(s);
        } else {
            it_i2s_update_dma_req(s);
        }
        it_i2s_rx_update(s);
        break;
    case IT_I2S_TXCON:
        s->txcon = value;
        break;
    case IT_I2S_TXCOM:
        s->txcom = value;
        if ((value & 0x7) == IT_I2S_CMD_RUN) {
            s->running = true;
            s->pace_debt = 0;   /* stream boundary: start on real time */
            /* The prebuffer deadline runs from here, not from a pad byte pushed during setup. */
            if (!s->prefilled) {
                s->prefill_start_ns = 0;
            }
            it_i2s_activate(s);
            IT_I2S_DPRINTF("TX run (total=%" PRIu64 " dropped=%" PRIu64 ")\n",
                           s->total_bytes, s->dropped);
        } else if (value == IT_I2S_CMD_HALT) {
            s->running = false;
            s->pace_debt = 0;   /* stream boundary: nothing owed across a halt */
            /* A clip shorter than the prebuffer has only this chance to start the voice. The driver also halts
             * TX during setup, with an empty ring: starting then would leave the stream no prebuffer. */
            if (s->ring_level) {
                it_i2s_activate(s);
            }
            IT_I2S_DPRINTF("TX halt (total=%" PRIu64 " dropped=%" PRIu64 ")\n",
                           s->total_bytes, s->dropped);
        }
        break;
    case IT_I2S_RXCON:
        s->rxcon = value;
        break;
    case IT_I2S_RXCOM:
        s->rxcom = value;
        it_i2s_rx_update(s);
        break;
    case IT_I2S_TXFCTL:
        s->txfctl = value;
        it_i2s_align_frame(s);
        /* Last register of the driver's setup sequence (enable, clkdiv, txcon,
         * rxcon, txcom, rxcom, txfctl), so the block is fully configured here.
         * Tell the driver the controller is ready. */
        it_i2s_arm_ready(s);
        break;
    case IT_I2S_CLKDIV:
        s->clkdiv = value;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps ipod_touch_i2s_ops = {
    .read = ipod_touch_i2s_read,
    .write = ipod_touch_i2s_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void ipod_touch_i2s_reset(DeviceState *dev)
{
    IPodTouchI2SState *s = IPOD_TOUCH_I2S(dev);

    s->enable = 0;
    s->txcon = s->txcom = 0;
    s->rxcon = s->rxcom = 0;
    s->txfctl = s->clkdiv = 0;
    s->ring_head = s->ring_tail = s->ring_level = 0;
    s->running = false;
    if (s->active && s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, 0);
    }
    s->active = false;
    s->ready_ticks = 0;
    s->ready_irqs = 0;
    if (s->ready_timer) {
        timer_del(s->ready_timer);
    }
    s->fifo_bytes = 0;
    s->prefilled = false;
    s->prefill_start_ns = 0;
    s->pace_last_ns = 0;
    s->pace_fraction = 0;
    if (s->pace_timer) {
        timer_del(s->pace_timer);
    }
    if (s->dma_req && s->dmac) {
        pl080_set_dma_request(s->dmac, s->dma_req_id, false);
    }
    s->dma_req = false;
    it_i2s_rx_update(s);
}

/* pl080_attach_paced_fifo: what the TX FIFO takes before the request drops, and a run of it. */
static unsigned it_i2s_fifo_space(void *opaque)
{
    IPodTouchI2SState *s = opaque;

    return s->enable && s->fifo_bytes < s->fifo_depth ? s->fifo_depth - s->fifo_bytes : 0;
}

static void it_i2s_fifo_push(void *opaque, const uint8_t *buf, unsigned len)
{
    it_i2s_push(opaque, buf, len);
}

static void ipod_touch_i2s_realize(DeviceState *dev, Error **errp)
{
    IPodTouchI2SState *s = IPOD_TOUCH_I2S(dev);
    if (s->ready_group >= GPIO_NUMINTGROUPS || s->ready_bit >= 32) {
        error_setg(errp, "ready-gpio-group/bit out of range");
        return;
    }
    if (s->dmac) {
        pl080_attach_paced_fifo(s->dmac, s->dma_req_id, &s->iomem, IT_I2S_TXFIFO,
                                it_i2s_fifo_space, it_i2s_fifo_push, s);
    }

    s->as.freq = 44100;
    s->as.nchannels = 2;
    s->as.fmt = AUDIO_FORMAT_S16;
    s->as.big_endian = false;

    s->prebuffer = IT_I2S_PREBUFFER_BYTES;
    s->fifo_depth = IT_I2S_FIFO_BYTES;

    /* A silent sink still has a defined logical sample rate. */
    s->voice_rate = s->as.freq;
    if (!s->host_output && !s->host_input) {
        return;     /* the DMA and its pacing run; the PCM goes nowhere */
    }
    s->card_ok = audio_be_check(&s->audio_be, errp);
    if (s->host_input) {
        i2s_mic_realize(OBJECT(s), &s->mic, s->audio_be);
        if (s->dmac) {
            pl080_attach_paced_peripheral(s->dmac, s->dma_rx_req_id);
        }
    }
    if (!s->host_output) {
        s->card_ok = false;
        return;
    }
    if (!s->card_ok) {
        /* No audio backend registered: run silent but keep the machine alive. */
        warn_report("ipod i2s: no audio card; output will be dropped");
        return;
    }

    s->voice = audio_be_open_out(s->audio_be, s->voice, "ipod-i2s.out", s,
                            it_i2s_out_cb, &s->as);
    if (!s->voice) {
        warn_report("ipod i2s: could not open output voice");
        s->card_ok = false;
        return;
    }
    audio_be_set_volume_out_lr(s->audio_be, s->voice, 0, 255, 255);
    audio_be_set_active_out(s->audio_be, s->voice, 0);
}

static void ipod_touch_i2s_init(Object *obj)
{
    IPodTouchI2SState *s = IPOD_TOUCH_I2S(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    s->lrclk = qdev_init_clock_in(DEVICE(obj), "lrclk", it_i2s_clock_update,
                                  s, ClockUpdate);

    memory_region_init_io(&s->iomem, obj, &ipod_touch_i2s_ops, s,
                          "ipod_touch_i2s", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    i2s_mic_init(obj, &s->mic);
    s->ready_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, it_i2s_ready_cb, s);
    s->pace_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, it_i2s_pace_cb, s);
}

static int i2s_post_load(void *opaque, int version_id)
{
    IPodTouchI2SState *s = opaque;
    /* Legacy silent streams never opened a host voice. Its missing rate is
     * host sink bookkeeping, not a restriction on guest TX/DMA activity.
     * Never repair a realized/active host voice or a nonzero invalid rate. */
    bool missing_voice_rate = !s->voice_rate && !s->card_ok &&
        !s->voice && !s->active;
    unsigned voice_rate = missing_voice_rate ? s->as.freq : s->voice_rate;
    if (s->ring_head >= IT_I2S_RING_SIZE || s->ring_tail >= IT_I2S_RING_SIZE ||
        s->ring_level > IT_I2S_RING_SIZE ||
        /* The consumer drains complete frames, but DMA may stop after any
         * byte of the next frame. Preserve that partial producer frame. */
        (s->ring_tail & 3) ||
        (s->ring_tail + s->ring_level) % IT_I2S_RING_SIZE != s->ring_head ||
        !s->fifo_depth ||
        s->pace_fraction >= 1000000000 ||
        voice_rate < 8000 || voice_rate > 192000 ||
        s->as.freq < 8000 || s->as.freq > 192000) {
        return -EINVAL;
    }
    for (unsigned off = 0; off < s->ring_level; off += 4) {
        unsigned rate = s->ring_format[((s->ring_tail + off) % IT_I2S_RING_SIZE) / 4] >> 9;
        if (rate < 8000 || rate > 192000) return -EINVAL;
    }
    /* Normalize only after the complete stream has passed validation. */
    s->voice_rate = voice_rate;
    if (s->card_ok) {
        struct audsettings as = s->as;
        as.freq = s->voice_rate;
        s->voice = audio_be_open_out(s->audio_be, s->voice, "ipod-i2s.out", s,
                               it_i2s_out_cb, &as);
        if (!s->voice) return -EIO;
        audio_be_set_volume_out_lr(s->audio_be, s->voice, 0, 255, 255);
        audio_be_set_active_out(s->audio_be, s->voice, s->active);
    }
    if (s->dmac) pl080_set_dma_request(s->dmac, s->dma_req_id, s->dma_req);
    s->rx_running = s->rx_req = false;
    it_i2s_rx_update(s);
    return 0;
}

static const VMStateDescription vmstate_ipod_touch_i2s = {
    .name = TYPE_IPOD_TOUCH_I2S,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = i2s_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(enable, IPodTouchI2SState),
        VMSTATE_UINT32(txcon, IPodTouchI2SState),
        VMSTATE_UINT32(txcom, IPodTouchI2SState),
        VMSTATE_UINT32(rxcon, IPodTouchI2SState),
        VMSTATE_UINT32(rxcom, IPodTouchI2SState),
        VMSTATE_UINT32(txfctl, IPodTouchI2SState),
        VMSTATE_UINT32(clkdiv, IPodTouchI2SState),
        VMSTATE_UINT32(voice_rate, IPodTouchI2SState),
        VMSTATE_UINT32(ring_head, IPodTouchI2SState),
        VMSTATE_UINT32(ring_tail, IPodTouchI2SState),
        VMSTATE_UINT32(ring_level, IPodTouchI2SState),
        VMSTATE_UINT32(fifo_bytes, IPodTouchI2SState),
        VMSTATE_UINT32(fifo_depth, IPodTouchI2SState),
        VMSTATE_UINT32(prebuffer, IPodTouchI2SState),
        VMSTATE_UINT32(pace_debt, IPodTouchI2SState),
        VMSTATE_UINT32(ready_ticks, IPodTouchI2SState),
        VMSTATE_BOOL(active, IPodTouchI2SState),
        VMSTATE_BOOL(running, IPodTouchI2SState),
        VMSTATE_BOOL(dma_req, IPodTouchI2SState),
        VMSTATE_BOOL(prefilled, IPodTouchI2SState),
        VMSTATE_BOOL(pushed_since_tick, IPodTouchI2SState),
        VMSTATE_INT64(prefill_start_ns, IPodTouchI2SState),
        VMSTATE_INT64(pace_last_ns, IPodTouchI2SState),
        VMSTATE_INT64(last_push_ns, IPodTouchI2SState),
        VMSTATE_UINT64(pace_fraction, IPodTouchI2SState),
        VMSTATE_UINT64(ready_irqs, IPodTouchI2SState),
        VMSTATE_INT32(as.freq, IPodTouchI2SState),
        VMSTATE_UINT8_ARRAY(ring, IPodTouchI2SState, IT_I2S_RING_SIZE),
        VMSTATE_UINT32_ARRAY(ring_format, IPodTouchI2SState, IT_I2S_RING_SIZE / 4),
        VMSTATE_TIMER_PTR(ready_timer, IPodTouchI2SState),
        VMSTATE_TIMER_PTR(pace_timer, IPodTouchI2SState),
        VMSTATE_CLOCK(lrclk, IPodTouchI2SState),
        VMSTATE_END_OF_LIST()
    },
};

/* The ready interrupt's GPIO-IC source: the DT's `interrupts` over the gpio
 * interrupt-parent, i.e. group = n / 32, bit = n % 32 (N72 i2s0 0x2c, N45 i2s1
 * 0xaa). */
static const Property ipod_touch_i2s_properties[] = {
    DEFINE_PROP_UINT32("ready-gpio-group", IPodTouchI2SState, ready_group, IT_I2S_GPIO_INT_GROUP),
    DEFINE_PROP_UINT32("ready-gpio-bit", IPodTouchI2SState, ready_bit, IT_I2S_GPIO_INT_BIT),
    /* Whether the PCM reaches a host voice: off where the codec's analog side
     * is not modeled (N45's WM8758 drives only the headphone jack). */
    DEFINE_PROP_BOOL("host-output", IPodTouchI2SState, host_output, true),
    /* Whether the guest records from this port; its dma_rx_req_id is then set too. */
    DEFINE_PROP_BOOL("host-input", IPodTouchI2SState, host_input, false),
    DEFINE_PROP_UINT32("input-rate", IPodTouchI2SState, input_rate, 0),
};

static void ipod_touch_i2s_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    device_class_set_props(dc, ipod_touch_i2s_properties);
    dc->vmsd = &vmstate_ipod_touch_i2s;
    dc->realize = ipod_touch_i2s_realize;
    device_class_set_legacy_reset(dc, ipod_touch_i2s_reset);
}

static const TypeInfo ipod_touch_i2s_type_info = {
    .name = TYPE_IPOD_TOUCH_I2S,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodTouchI2SState),
    .instance_init = ipod_touch_i2s_init,
    .class_init = ipod_touch_i2s_class_init,
};

static void ipod_touch_i2s_register_types(void)
{
    type_register_static(&ipod_touch_i2s_type_info);
}

type_init(ipod_touch_i2s_register_types)
