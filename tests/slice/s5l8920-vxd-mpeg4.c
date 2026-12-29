/* VXD MPEG-4 on the host: every picture of three streams, given as the guest gives them (each video packet's macroblock
 * data from the byte its first bit is in, what its headers said in registers), must come out byte-identical to the
 * stream's own decode. A picture whose first packet never came, and one with no I picture before it, are refused.
 *
 * SLICE hw/arm/s5l8920_vxd_h264.h range typedef struct VXDPicture | VXDH264 *vxd_h264_new
 * SLICE hw/arm/s5l8920_vxd_mpeg4.h range typedef struct VXDMPEG4 | #endif
 * SLICE hw/arm/s5l8920_vxd_mpeg4.c range #include <libavcodec/avcodec.h> | #else
 * PKG glib-2.0 $ROOT/build/ffmpeg-pkgconfig/libavcodec.pc $ROOT/build/ffmpeg-pkgconfig/libavutil.pc
 * CFLAGS -Xlinker -rpath -Xlinker
 * PKG --variable=libdir $ROOT/build/ffmpeg-pkgconfig/libavcodec.pc
 */
#define IT_HAVE_AVCODEC 1
#include <glib.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static inline int clz32(uint32_t v) { return v ? __builtin_clz(v) : 32; }
#include "slice.h"
#include "s5l8920-vxd-mpeg4-streams.h"

typedef struct { const uint8_t *p; size_t pos; } R;
static unsigned u(R *r, unsigned n) { unsigned v = 0; while (n--) { v = v << 1 | ((r->p[r->pos / 8] >> (7 - r->pos % 8)) & 1); r->pos++; } return v; }

static size_t next_start(const uint8_t *d, size_t at, size_t size)
{
    while (at + 3 < size && (d[at] || d[at + 1] || d[at + 2] != 1)) at++;
    return at + 3 < size ? at : size;
}

static void same(const VXDPicture *a, const AVFrame *b)
{
    assert(a->width == b->width && a->height == b->height);
    for (int c = 0; c < 3; c++)
        for (int y = 0; y < a->height >> !!c; y++)
            assert(!memcmp(a->plane[c] + y * a->stride[c], b->data[c] + y * b->linesize[c], a->width >> !!c));
}

static void run(const char *name, uint8_t *d, size_t size)
{
    AVCodecContext *ref = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_MPEG4));
    ref->flags |= AV_CODEC_FLAG_LOW_DELAY;
    assert(avcodec_open2(ref, ref->codec, NULL) == 0);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    VXDMPEG4 *m = vxd_mpeg4_new();
    unsigned w = 0, h = 0, res = 0, time_bits = 0, version = 1, vol = 0, pictures = 0, packets = 0;
    unsigned seconds = 0, last_seconds = 0, time = 0, last_time = 0;
    size_t unit = 0;

    for (size_t s = next_start(d, 0, size); s < size;) {
        size_t e = next_start(d, s + 4, size);
        R r = { d, (s + 4) * 8 };
        if (d[s + 3] == 0x20) {
            u(&r, 9);
            if (u(&r, 1)) { version = u(&r, 4); u(&r, 3); }
            assert(u(&r, 4) != 15);
            if (u(&r, 1)) {
                u(&r, 2);
                d[r.pos / 8] |= 0x80 >> r.pos % 8;      /* low_delay: the reference gives its pictures in decode order too */
                u(&r, 1);
                assert(!u(&r, 1));
            }
            u(&r, 3);
            res = u(&r, 16);
            time_bits = 32 - clz32(res - 1);
            u(&r, 1);
            if (u(&r, 1)) u(&r, time_bits);
            u(&r, 1); w = u(&r, 13); u(&r, 1); h = u(&r, 13);
            u(&r, 3 + (version > 1 ? 2 : 1) + 1);
            vol = 2 | u(&r, 1) << 2;
            if (vol & 4) assert(!u(&r, 2));
            if (version > 1) vol |= u(&r, 1);

        } else if (d[s + 3] == 0xb6) {
            unsigned type = u(&r, 2), rounding = 0, fcode = 0, bcode = 0, ones = 0;
            while (u(&r, 1)) ones++;
            u(&r, 1);
            unsigned ticks = u(&r, time_bits), at;
            u(&r, 1);
            if (type == 2) {
                at = (last_seconds + ones) * res + ticks;
            } else {
                last_seconds = seconds; seconds += ones;
                last_time = time; at = time = seconds * res + ticks;
            }
            assert(type < 3 && u(&r, 1));
            if (type == 1) rounding = u(&r, 1);
            unsigned thr = u(&r, 3), quant = u(&r, 5), mbw = (w + 15) / 16, mbs = mbw * ((h + 15) / 16), mb = 0;
            if (type) fcode = u(&r, 3);
            if (type == 2) bcode = u(&r, 3);

            av_new_packet(pkt, e - unit);
            memcpy(pkt->data, d + unit, e - unit);
            assert(avcodec_send_packet(ref, pkt) == 0 && avcodec_receive_frame(ref, f) == 0);
            av_packet_unref(pkt);
            unit = e;

            unsigned zeros = 15 + (type == 2 ? MAX(MAX(fcode, bcode), 2) : type ? fcode : 1);
            for (bool last = false; !last; packets++) {
                size_t from = r.pos / 8, to = from + 1;
                while (to < e) {                         /* the next resync marker, on a byte */
                    R n = { d, to * 8 };
                    if (to + 4 < e && !u(&n, zeros) && u(&n, 1)) break;
                    to++;
                }
                last = to == e;
                g_autofree uint8_t *data = g_memdup2(d + from, to - from);
                VXDPacket p = {
                    .data = data, .len = to - from, .sr_bit = r.pos % 8, .width = w, .height = h,
                    .sps0 = mbw - 1, .pps0 = 0x1ca0, .picsh0 = type << 16 | thr << 18 | fcode << 21 | bcode << 24 | !!type << 27,
                    .slice0 = quant << 14 | mb / mbw << 7 | mb % mbw, .vol = vol,
                    .picture = type | rounding << 2 | fcode << 5 | bcode << 8, .last = last,
                    .trb = type == 2 ? (at - last_time) * 30 / res : 0, .trd = type == 2 ? (time - last_time) * 30 / res : 0,
                };
                VXDPicture pic;
                if (!pictures && !packets) {             /* as if the stream had been joined here */
                    VXDMPEG4 *late = vxd_mpeg4_new();
                    VXDPacket q = p;
                    q.slice0 |= 1;
                    assert(vxd_mpeg4_decode(late, &q, &pic) < 0);
                    q = p;
                    q.picsh0 = 1 << 16 | 1 << 21;
                    q.last = true;
                    assert(vxd_mpeg4_decode(late, &q, &pic) < 0);
                    vxd_mpeg4_free(late);
                }
                int got = vxd_mpeg4_decode(m, &p, &pic);
                assert(got == last);
                if (last) same(&pic, f);
                if (!last) {
                    r.pos = to * 8 + zeros + 1;
                    mb = u(&r, 32 - clz32(mbs - 1));
                    quant = u(&r, 5);
                    assert(!u(&r, 1));                   /* header_extension_code */
                }
            }
            pictures++;
        }
        s = e;
    }
    assert(pictures);
    printf("%s: %u packets, %u pictures identical\n", name, packets, pictures);
    vxd_mpeg4_free(m);
    avcodec_free_context(&ref);
    av_packet_free(&pkt);
    av_frame_free(&f);
}

int main(void)
{
    run("a", stream_a, sizeof(stream_a));
    run("b", stream_b, sizeof(stream_b));
    run("c", stream_c, sizeof(stream_c));
    return 0;
}
