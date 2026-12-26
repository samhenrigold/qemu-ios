/* A WAV file in place of the microphone, without a guest: s5l8930.i2s's mic-file plays once from the moment it is
 * set, at the rate the guest records at, then silence; a file that isn't one, or is cut short, changes nothing the
 * guest hears and is never read past its end.
 *
 * SLICE hw/arm/s5l8930_i2s.c fn i2s_set_mic_file i2s_next_frame
 * CFLAGS -Wall -Werror
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#define TONE_AMPLITUDE 8000
#define I2S_RING 16
typedef struct Object Object;
typedef char Error;
typedef struct {
    uint32_t tone_hz;
    uint64_t tone_frame;
    char *mic_file, *mic;
    const uint8_t *mic_pcm;
    uint32_t mic_frames, mic_rate;
    unsigned mic_channels;
    uint64_t mic_frame;
    unsigned in_rate;
    uint8_t in_ring[I2S_RING], rx_frame[8];
    uint32_t in_tail, in_level;
} S5L8930I2SState;
static S5L8930I2SState i2s;
#define S5L8930_I2S(obj) (&i2s)
static int refused;
#define error_setg(errp, ...) refused++
static uint16_t lduw_le_p(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t ldl_le_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void stw_le_p(void *p, uint16_t v) { memcpy(p, &v, 2); }
static void stl_le_p(void *p, uint32_t v) { memcpy(p, &v, 4); }
static unsigned i2s_sample_bytes(S5L8930I2SState *s, bool input) { return 2; }
static unsigned i2s_channels(S5L8930I2SState *s, bool input) { return 2; }
#include "slice.h"

static char path[] = "mic.XXXXXX";
static void set(const uint8_t *wav, size_t size)
{
    refused = 0;
    assert(g_file_set_contents(path, (const char *)wav, size, NULL));
    i2s_set_mic_file(NULL, path, NULL);
}
static int16_t next(int channel)
{
    i2s_next_frame(&i2s);
    return lduw_le_p(i2s.rx_frame + 2 * channel);
}

int main(void)
{
    /* 22.05 kHz mono, an odd chunk before the samples */
    uint8_t wav[] = "RIFF\0\0\0\0WAVELIST\1\0\0\0x\0fmt \20\0\0\0\1\0\1\0\x22\x56\0\0\x44\xac\0\0\2\0\20\0data\6\0\0\0"
                    "\1\0\2\0\3\0";

    assert(close(g_mkstemp(path)) == 0);
    i2s.in_rate = 44100;
    assert(next(0) == 0);
    set(wav, sizeof(wav) - 1);
    assert(!refused && i2s.mic_frames == 3);
    assert(next(0) == 1 && next(1) == 1 && next(0) == 2 && next(1) == 2 && next(0) == 3 && next(0) == 3);
    assert(next(0) == 0 && next(0) == 0);
    set(wav, sizeof(wav) - 1);                  /* set again: heard again */
    assert(next(0) == 1);
    set(wav, sizeof(wav) - 3);                  /* its last sample missing */
    assert(!refused && i2s.mic_frames == 2 && next(0) == 1);
    for (size_t n = 0; n < sizeof(wav) - 7; n++) {
        set(wav, n);
        assert(refused == (n < 54) && i2s.mic_frames == (n < 54 ? 2 : 0));
        if (!refused) {
            break;
        }
    }
    i2s_set_mic_file(NULL, "", NULL);
    assert(!i2s.mic_file && next(0) == 0);
    unlink(path);
    return 0;
}
