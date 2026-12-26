/* What an I2S port's capture side hears, without a guest: the host's input is open only while the guest records and
 * nothing else is in its place, and its sound comes out whole, after a lead; mic-file plays once from the moment it
 * is set, at the rate the guest records at, then silence; a file that isn't one, or is cut short, changes nothing the
 * guest hears and is never read past its end.
 *
 * SLICE hw/arm/i2s_mic.c define I2S_MIC_LEAD
 * SLICE hw/arm/i2s_mic.c fn i2s_mic_in_cb i2s_mic_update i2s_mic_run i2s_mic_frame i2s_mic_load
 * CFLAGS -Wall -Werror
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#define I2S_MIC_RING (64 * 1024)
typedef char Error;
typedef struct AudioBackend AudioBackend;
typedef struct SWVoiceIn SWVoiceIn;
struct audsettings { int freq, nchannels, fmt; bool big_endian; };
enum { AUDIO_FORMAT_S16 = 3 };
typedef struct {
    AudioBackend *audio_be;
    SWVoiceIn *voice;
    unsigned voice_rate, rate;
    bool running, primed;
    uint8_t ring[I2S_MIC_RING];
    uint32_t tail, level;
    char *file, *wav;
    const uint8_t *pcm;
    uint32_t frames, file_rate;
    unsigned channels;
    uint64_t frame;
} I2SMic;
static int refused;
#define error_setg(errp, ...) refused++
static uint16_t lduw_le_p(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t ldl_le_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static bool refuses, active;        /* the host's input */
static int opened, opened_rate;
static uint16_t host_sample = 1;
static SWVoiceIn *audio_be_open_in(AudioBackend *be, SWVoiceIn *sw, const char *name, void *opaque,
                                   void (*cb)(void *, int), struct audsettings *as)
{
    opened++;
    opened_rate = as->freq;
    return refuses ? NULL : (SWVoiceIn *)&opened;
}
static void audio_be_set_active_in(AudioBackend *be, SWVoiceIn *sw, bool on) { active = on; }
static size_t audio_be_read(AudioBackend *be, SWVoiceIn *sw, void *buf, size_t size)
{
    for (size_t i = 0; i < size / 4; i++, host_sample++) {
        ((uint16_t *)buf)[2 * i] = ((uint16_t *)buf)[2 * i + 1] = host_sample;
    }
    return size & ~3;
}
#include "slice.h"

static I2SMic mic;
static char path[] = "mic.XXXXXX";
static void set(const uint8_t *wav, size_t size)
{
    refused = 0;
    assert(g_file_set_contents(path, (const char *)wav, size, NULL));
    assert(i2s_mic_load(&mic, path, NULL) == !refused);
    i2s_mic_update(&mic);
}
static uint16_t next(int channel)
{
    uint8_t stereo[4];

    i2s_mic_frame(&mic, stereo);
    return lduw_le_p(stereo + 2 * channel);
}

static void host(void)
{
    mic.audio_be = (AudioBackend *)&mic;
    assert(!active && !opened && !next(0));             /* not recording: the device was never asked for */
    i2s_mic_run(&mic, 44100, true);
    assert(active && opened == 1 && opened_rate == 44100);
    i2s_mic_in_cb(&mic, 512 * 4);
    assert(!next(0));                                   /* less than the lead: silence, nothing lost */
    for (int block = 0; block < 4; block++) {
        i2s_mic_in_cb(&mic, 512 * 4);
    }
    for (int frame = 1; frame <= 200 * 512; frame++) {  /* round the ring, every frame once and in order */
        assert(next(frame & 1) == (uint16_t)frame);
        if (frame % 512 == 0) {
            i2s_mic_in_cb(&mic, 512 * 4);
        }
    }
    while (next(0)) {
    }
    i2s_mic_in_cb(&mic, 512 * 4);
    assert(!next(0));                                   /* the host fell behind: the lead again */
    i2s_mic_run(&mic, 22050, true);
    assert(opened == 2 && opened_rate == 22050 && active);
    i2s_mic_run(&mic, 22050, true);
    assert(opened == 2);
    i2s_mic_run(&mic, 22050, false);
    assert(!active && !mic.level && !next(0));          /* closed, and what it had said is gone */
    i2s_mic_run(&mic, 22050, true);
    assert(active && opened == 2 && !next(0));
    i2s_mic_run(&mic, 22050, false);

    mic.voice = NULL;                                   /* a host without an input: asked once a recording */
    refuses = true;
    mic.voice_rate = opened = 0;
    for (int i = 0; i < 3; i++) {
        i2s_mic_run(&mic, 44100, true);
    }
    assert(opened == 1 && !next(0));
    i2s_mic_run(&mic, 44100, false);
    i2s_mic_run(&mic, 44100, true);
    assert(opened == 2);
    refuses = false;
    i2s_mic_run(&mic, 44100, false);
    i2s_mic_run(&mic, 44100, true);
    assert(active);
}

int main(void)
{
    /* 22.05 kHz mono, an odd chunk before the samples */
    uint8_t wav[] = "RIFF\0\0\0\0WAVELIST\1\0\0\0x\0fmt \20\0\0\0\1\0\1\0\x22\x56\0\0\x44\xac\0\0\2\0\20\0data\6\0\0\0"
                    "\1\0\2\0\3\0";

    host();
    assert(close(g_mkstemp(path)) == 0);
    set(wav, sizeof(wav) - 1);
    assert(!refused && mic.frames == 3 && !active);     /* the file, not the host's input */
    assert(next(0) == 1 && next(1) == 1 && next(0) == 2 && next(1) == 2 && next(0) == 3 && next(0) == 3);
    assert(next(0) == 0 && next(0) == 0);
    set(wav, sizeof(wav) - 1);                          /* set again: heard again */
    assert(next(0) == 1);
    set(wav, sizeof(wav) - 3);                          /* its last sample missing */
    assert(!refused && mic.frames == 2 && next(0) == 1);
    for (size_t n = 0; n < sizeof(wav) - 7; n++) {
        set(wav, n);
        assert(refused == (n < 54) && mic.frames == (n < 54 ? 2 : 0));
        if (!refused) {
            break;
        }
    }
    assert(i2s_mic_load(&mic, "", NULL));
    i2s_mic_update(&mic);
    assert(!mic.file && active && next(0) == 0);
    unlink(path);
    return 0;
}
