#ifndef IPOD_TOUCH_I2S_H
#define IPOD_TOUCH_I2S_H

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/hw-error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/arm/i2s_mic.h"
#include "qemu/audio.h"
#include "qemu/timer.h"
#include "hw/arm/ipod_touch_sysic.h"
#include "hw/dma/pl080.h"
#include "hw/core/qdev-clock.h"
#include "hw/arm/ipod_touch_cs42l58.h"
#include "hw/arm/ipod_touch_lm48821.h"

/*
 * S5L8720 I2S controller (AppleS5L8900XI2SController).
 *
 * Register window is 0x1000; the driver only ever touches nine offsets, all
 * through two trivial accessors, and polls only at power-off:
 *
 *   0x00  block/clock enable (bit 0); bit 1 read-only "stopped" (4.x power-off waits on it)
 *   0x04  TX config           (opaque, computed in software)
 *   0x08  TX command          (6 = run, 0 = halt)
 *   0x10  TX FIFO             (DMA target - PCM lands here)
 *   0x30  RX config           (opaque)
 *   0x34  RX command
 *   0x38  RX FIFO
 *   0x3C  TX FIFO/status ctrl (writes 1)
 *   0x40  clock divider / format (opaque)
 *
 * The config words are all computed in software, so the model honors only the
 * enable bit, the TX command values, and the TX FIFO; everything else is stored
 * and echoed back.
 */

#define IT_I2S_ENABLE   0x00
#define IT_I2S_ENABLE_IDLE (1u << 1)   /* read-only: block stopped */
#define IT_I2S_TXCON    0x04
#define IT_I2S_TXCOM    0x08
#define IT_I2S_TXFIFO   0x10
#define IT_I2S_RXCON    0x30
#define IT_I2S_RXCOM    0x34
#define IT_I2S_RXFIFO   0x38
#define IT_I2S_TXFCTL   0x3C
#define IT_I2S_CLKDIV   0x40

#define IT_I2S_CMD_RUN  6
#define IT_I2S_CMD_HALT 0

/*
 * i2s0's `interrupts` property is <0x2c> and its interrupt-parent is the GPIO
 * interrupt controller, not the VIC -- the same numbering the multi-touch
 * (0x6d -> group 3, bit 13) uses. 0x2c is therefore GPIO group 1, bit 12.
 *
 * AppleS5L8720X's channel start (c0565928 in the 3.1.3 kernel) enables this source and sleeps on it for up to
 * 10 s before it programs a PL080 channel; without it no sound plays (see it_i2s_ready_cb).
 */
#define IT_I2S_GPIO_INT_GROUP 1
#define IT_I2S_GPIO_INT_BIT   12

/* PCM ring in bytes. ~6 s at 44.1 kHz/16-bit/stereo; the DMA free-runs into it
 * in per-buffer bursts and the audio backend drains it, so this only needs to
 * absorb scheduling jitter, not a whole clip. */
#define IT_I2S_RING_SIZE (1 << 20)

/*
 * The modeled TX FIFO (see it_i2s_pace_drain). The real one is a handful of samples, too tight for a host timer.
 *
 * The depth is audible: it is how far the DMA's read head runs ahead of the sound, and the guest's audio engine
 * refills its ring just behind that head. At 8192 (two of its 4096-byte periods) the head reads pages the engine
 * is still writing, and plays pages of a clip twice. The floor is one tick of the pace timer (352 bytes).
 */
#define IT_I2S_FIFO_BYTES     2048
#define IT_I2S_PACE_PERIOD_NS (2 * 1000 * 1000)

/*
 * Bytes held back before the host voice starts, 185.8 ms: a lead for the host's sink, not the guest's clock (see
 * it_i2s_prefill_ready). It fills the backend's own buffer, which is what a stall of the main loop eats, so a host
 * run with sound also needs `-audio driver=coreaudio,out.buffer-count=16`.
 */
#define IT_I2S_PREBUFFER_BYTES 32768

/* Never let the prebuffer be the reason a sound does not play. */
#define IT_I2S_PREFILL_DEADLINE_NS (250 * 1000 * 1000)

#define TYPE_IPOD_TOUCH_I2S "ipodtouch.i2s"
OBJECT_DECLARE_SIMPLE_TYPE(IPodTouchI2SState, IPOD_TOUCH_I2S)

typedef struct IPodTouchI2SState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;

    /* The GPIO interrupt controller this device's interrupt is routed through;
     * see IT_I2S_GPIO_INT_GROUP. Set by the machine at init. */
    IPodTouchSYSICState *sysic;
    QEMUTimer *ready_timer;
    uint64_t ready_irqs;  /* how many ready interrupts we have asserted */
    uint32_t ready_ticks; /* ticks left in the current ready-interrupt burst */
    uint32_t ready_group, ready_bit; /* "ready-gpio-group"/"-bit" properties */

    uint32_t enable;
    uint32_t txcon;
    uint32_t txcom;
    uint32_t rxcon;
    uint32_t rxcom;
    uint32_t txfctl;
    uint32_t clkdiv;

    AudioBackend *audio_be;
    SWVoiceOut *voice;
    struct audsettings as;
    Clock *lrclk;
    LM48821State *amplifier;
    CS42L58State *codec;      /* whose headphone volume the host hears; NULL: none has one */
    DeviceState *wm8758;      /* the same on the S5L8900 boards */

    uint8_t ring[IT_I2S_RING_SIZE];
    /* Rate and amplifier control when each stereo frame entered the FIFO.
     * Fixed metadata keeps allocation bounded even with rapid control writes. */
    uint32_t ring_format[IT_I2S_RING_SIZE / 4];
    unsigned voice_rate;
    uint32_t ring_head;   /* write cursor */
    uint32_t ring_tail;   /* read cursor  */
    uint32_t ring_level;  /* bytes queued */

    bool card_ok;         /* audio_be_check succeeded */
    bool active;          /* SWVoiceOut is active */
    bool running;         /* TX command == run */

    /* TX FIFO pacing: the DMA request line back to the PL080 that feeds us. */
    struct PL080State *dmac;  /* dmac0, set by the machine at init */
    int dma_req_id;           /* peripheral request line on it (10) */
    bool dma_req;             /* current level of that line */
    QEMUTimer *pace_timer;
    uint32_t fifo_bytes;      /* modeled TX FIFO occupancy */
    uint32_t fifo_depth;      /* IT_I2S_FIFO_BYTES */
    uint32_t prebuffer;       /* IT_I2S_PREBUFFER_BYTES */
    bool prefilled;           /* the current sound has passed the prebuffer */
    int64_t prefill_start_ns; /* when this sound's prebuffer began filling */
    int64_t pace_last_ns;     /* when we last drained the modeled FIFO */
    uint64_t pace_fraction;   /* fractional bytes, denominator 1e9 */
    uint32_t pace_debt;       /* bytes the drain still owes after a host stall */
    bool pushed_since_tick;   /* any PL080 delivery since the last pace tick */
    int64_t last_push_ns;     /* ipod_touch_i2s_stall_log: when the FIFO last saw data */

    /* The RX FIFO, where the guest records from ("host-input"): the TX side's clock, filling. */
    bool host_input;          /* "host-input" property */
    uint32_t input_rate;      /* "input-rate" property: the RX side's own frame rate; 0: the TX side's */
    I2SMic mic;
    int dma_rx_req_id;        /* its peripheral request line on dmac */
    bool rx_running, rx_req;
    uint32_t rx_bytes;        /* what the FIFO holds */
    uint8_t rx_frame[4];
    unsigned rx_pos;          /* bytes of rx_frame already read */
    int64_t rx_last_ns;
    uint64_t rx_fraction;     /* fractional frames, denominator 1e9 */

    uint64_t total_bytes; /* lifetime PCM bytes seen at the FIFO (debug) */
    uint64_t dropped;     /* bytes dropped on ring overflow (debug) */
} IPodTouchI2SState;

double wm8758_output_gain(DeviceState *codec, unsigned channel);

#endif
