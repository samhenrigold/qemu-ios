/* Siri's Speex, decoded for the application: a packet iOS sent (200 ms, ten frames) gives its 3200 samples, one after
 * another; the size of each is held to what came and the samples to the room there is; what isn't Speex gives none.
 *
 * SLICE contrib/macos-app/qemu-macos-extras.c fn qemu_ios_speex_decode
 * PKG libavcodec libavutil
 */
#include <assert.h>
#include <libavcodec/avcodec.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define IT_HAVE_AVCODEC 1
static int lduw_be_p(const uint8_t *p) { return p[0] << 8 | p[1]; }
#include "slice.h"

static const uint8_t packet[] = {
    0x0e, 0x9d, 0x66, 0x00, 0x01, 0xf2, 0x76, 0xc0, 0x00, 0x00, 0x1d, 0x3a, 0xcc, 0x00, 0x03, 0xe4,
    0xed, 0x80, 0x00, 0x00, 0x3a, 0x75, 0x98, 0x00, 0x07, 0xc9, 0xdb, 0x00, 0x00, 0x00, 0x74, 0xeb,
    0x30, 0x00, 0x0f, 0x93, 0xb6, 0x00, 0x00, 0x00, 0xe9, 0xd6, 0x60, 0x00, 0x1f, 0x27, 0x6c, 0x00,
    0x00, 0x01, 0xd3, 0xac, 0xc0, 0x00, 0x3e, 0x4e, 0xd8, 0x00, 0x00, 0x03, 0xa7, 0x59, 0x80, 0x00,
    0x7c, 0x9d, 0xb0, 0x00, 0x00, 0x07, 0x4e, 0xb3, 0x00, 0x00, 0xf9, 0x3b, 0x60, 0x00, 0x00, 0x0e,
    0x9d, 0x66, 0x00, 0x01, 0xf2, 0x76, 0xc0, 0x00, 0x00, 0x1d, 0x3a, 0xcc, 0x00, 0x03, 0xe4, 0xed,
    0x80, 0x00, 0x01,
};

int main(void)
{
    enum { SIZE = sizeof packet + 2 };
    uint8_t in[3 * SIZE], noise[1024];
    int16_t out[9600];

    if (!avcodec_find_decoder(AV_CODEC_ID_SPEEX)) {
        assert(qemu_ios_speex_decode(16000, packet, sizeof packet, out, 9600) == -1);
        puts("siri-speex: this libavcodec has no Speex decoder; only that is checked");
        return 0;
    }
    for (int i = 0; i < 3; i++) {
        in[i * SIZE] = sizeof packet >> 8;
        in[i * SIZE + 1] = (uint8_t)sizeof packet;
        memcpy(in + i * SIZE + 2, packet, sizeof packet);
    }
    assert(qemu_ios_speex_decode(16000, in, SIZE, out, 9600) == 3200);
    assert(qemu_ios_speex_decode(16000, in, 3 * SIZE, out, 9600) == 9600);
    assert(qemu_ios_speex_decode(16000, in, 3 * SIZE, out, 5000) == 5000);
    assert(qemu_ios_speex_decode(16000, in, 2 * SIZE - 1, out, 9600) == 3200);   /* the second is cut short */
    assert(qemu_ios_speex_decode(16000, in, 1, out, 9600) == 0);
    srand(1);
    for (int i = 0; i < 2000; i++) {
        for (size_t j = 0; j < sizeof noise; j++) {
            noise[j] = rand();
        }
        noise[0] = 0;
        int n = qemu_ios_speex_decode(i & 1 ? 8000 : 16000, noise, sizeof noise, out, 9600);
        assert(n >= 0 && n <= 9600);
    }
    puts("siri-speex: decoded, bounded, and quiet about noise");
    return 0;
}
