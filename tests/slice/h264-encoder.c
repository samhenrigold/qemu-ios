/* The encoder's pictures decode, in an independent decoder, to exactly what it says a decoder shows: gradients that
 * move by whole pixels, noise (I_PCM, a macroblock's 3200 bits), flat pictures (P_Skip), at quantizers from end to
 * end, and a picture coded a second time in its predecessor's place. The parameter sets crop, and the pictures the
 * H2 takes without emulation prevention bytes are the same pictures.
 * SLICE hw/arm/h264_encoder.c range typedef struct Bits { | void h264_encoder_picture(
 * SLICE hw/arm/h264_encoder.c fn h264_encoder_picture h264_encoder_rate
 * CFLAGS -I$ROOT/hw/arm
 * PKG glib-2.0 libavcodec libavutil
 */
#include <assert.h>
#include <glib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#define ROUND_UP(n, d) (((n) + (d) - 1) / (d) * (d))
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "h264_encoder.h"
#include "slice.h"

enum { W = 64, H = 48, SIZE = W * H * 3 / 2 };

static void paint(uint8_t *p, unsigned kind, unsigned t)
{
    for (unsigned i = 0; i < SIZE; i++) {
        unsigned x = i % W + 3 * t, y = i / W + t;
        p[i] = kind == 0 ? 60 + (x * x / 40 + y * 2) % 120 : kind == 1 ? g_random_int() : 90 + (kind == 3) * (t & 1) * 80;
    }
}

static void check(AVCodecContext *d, const GByteArray *nal, const uint8_t *recon, unsigned width, unsigned height)
{
    AVPacket *packet = av_packet_alloc();
    AVFrame *f = av_frame_alloc();

    assert(av_new_packet(packet, nal->len) == 0);
    memcpy(packet->data, nal->data, nal->len);
    assert(avcodec_send_packet(d, packet) == 0 && avcodec_receive_frame(d, f) == 0);
    assert(f->width == (int)width && f->height == (int)height && !f->decode_error_flags);
    for (unsigned y = 0; y < height; y++) {
        assert(!memcmp(f->data[0] + y * f->linesize[0], recon + y * W, width));
    }
    for (unsigned y = 0; y < height / 2; y++) {
        for (unsigned x = 0; x < width / 2; x++) {
            assert(f->data[1][y * f->linesize[1] + x] == recon[W * H + y * W + 2 * x]);
            assert(f->data[2][y * f->linesize[2] + x] == recon[W * H + y * W + 2 * x + 1]);
        }
    }
    av_packet_free(&packet);
    av_frame_free(&f);
}

static unsigned slices(const GByteArray *a)
{
    unsigned n = 0;
    for (unsigned i = 0; i + 3 < a->len; i++) {
        bool start = !memcmp(a->data + i, "\0\0\1", 3);
        assert(!start || (i && !a->data[i - 1]));   /* every prefix has four bytes */
        n += start;
    }
    return n;
}

/* I0 P2 b1 P4 b3: coded in that order, shown in theirs, each b a picture nothing refers to. */
static void reordered(void)
{
    static uint8_t source[SIZE], reference[SIZE], recon[SIZE], shown[5][SIZE];
    static const uint8_t order[5] = { 0, 2, 1, 4, 3 };
    AVCodecContext *d = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    AVPacket *packet = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    unsigned refs = 0, out = 0;

    d->thread_count = 1;
    d->err_recognition = AV_EF_EXPLODE;
    assert(avcodec_open2(d, d->codec, NULL) == 0);
    for (unsigned i = 0; i <= 5; i++) {
        g_autoptr(GByteArray) a = g_byte_array_new();
        if (i < 5) {
            unsigned t = order[i];
            H264EncoderPicture p = {
                .width = W, .height = H, .source = source, .reference = i ? reference : NULL, .recon = recon, .qp = 20,
                .frame_num = refs, .idr = !i, .reorder = true, .poc = 2 * t, .disposable = t % 2,
            };
            paint(source, 0, t);
            if (!i) {
                h264_encoder_sps(a, 77, 30, W, H, 1, true);
                h264_encoder_pps(a, 0);
            }
            h264_encoder_picture(&p, a);
            memcpy(shown[t], recon, SIZE);
            if (!p.disposable) {
                memcpy(reference, recon, SIZE);
                refs++;
            }
            assert(av_new_packet(packet, a->len) == 0);
            memcpy(packet->data, a->data, a->len);
        }
        assert(avcodec_send_packet(d, i < 5 ? packet : NULL) == 0);
        av_packet_unref(packet);
        while (avcodec_receive_frame(d, f) == 0) {
            assert(out < 5 && !f->decode_error_flags);
            for (unsigned y = 0; y < H; y++) {
                assert(!memcmp(f->data[0] + y * f->linesize[0], shown[out] + y * W, W));
            }
            out++;
        }
        assert(out + 1 >= i);       /* no more than one held back */
    }
    assert(out == 5);
    av_packet_free(&packet);
    av_frame_free(&f);
    avcodec_free_context(&d);
}

/* Whatever the pictures cost, the quantizer settles where they cost what they may, within its bounds. */
static void rates(void)
{
    for (unsigned complexity = 100; complexity <= 1000000; complexity *= 10) {
        H264EncoderRate r = { .qp = 26 };
        uint64_t spent = 0;
        for (unsigned i = 0; i < 300; i++) {
            uint32_t bits = complexity * 64ull >> (r.qp / 6);     /* half as many for each six */
            spent += i >= 60 ? bits : 0;
            h264_encoder_rate(&r, 20000, 30, bits, !i, 10, 45);
            assert(r.qp >= H264_ENCODER_MIN_QP && r.qp <= 45);
        }
        spent /= 240;
        assert(r.qp == H264_ENCODER_MIN_QP || r.qp == 45 || (spent > 14000 && spent < 26000));
    }
}

int main(void)
{
    static uint8_t source[SIZE], frame[3][SIZE];
    unsigned coded = 0, inter = 0, skipped = 0, pcm = 0;

    av_log_set_level(AV_LOG_ERROR);
    g_random_set_seed(1);
    for (unsigned kind = 0; kind < 4; kind++) {
        for (unsigned qp = 0; qp <= 51; qp += 3) {
            AVCodecContext *d = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
            unsigned last = 0, height = qp % 2 ? H : H - 6;
            d->thread_count = 1;
            d->flags |= AV_CODEC_FLAG_LOW_DELAY;
            d->err_recognition = AV_EF_EXPLODE;
            assert(avcodec_open2(d, d->codec, NULL) == 0);
            for (unsigned t = 0; t < 5; t++) {
                g_autoptr(GByteArray) a = g_byte_array_new(), raw = g_byte_array_new();
                bool intra = !t || t == 3;
                H264EncoderPicture p = {
                    .width = W, .height = H, .source = source, .reference = intra ? NULL : frame[last],
                    .recon = frame[last ^ 1], .qp = qp, .frame_num = t, .idr = !t, .idr_pic_id = 1,
                };
                paint(source, kind, t);
                if (!t) {
                    h264_encoder_sps(a, kind == 3 ? 77 : 66, 30, W, height, 1, false);
                    h264_encoder_pps(a, 0);
                    h264_encoder_pps(a, 1);
                    assert(slices(a) == 3);
                }
                if (t == 2) {                       /* coded once for nothing: the reference is still the one before */
                    g_autoptr(GByteArray) lost = g_byte_array_new();
                    H264EncoderPicture q = p;
                    q.recon = frame[2];
                    q.qp = qp / 2;
                    h264_encoder_picture(&q, lost);
                }
                unsigned before = a->len;
                h264_encoder_picture(&p, a);
                assert(slices(a) == (t ? 1 : 4));
                check(d, a, frame[last ^ 1], W, height);
                H264EncoderPicture r = p;
                r.raw = true;
                r.recon = frame[2];
                h264_encoder_picture(&r, raw);
                unsigned n = 0, zeros = 0;
                for (unsigned i = before + 4; i < a->len; i++) {        /* unescape and compare */
                    if (zeros >= 2 && a->data[i] == 3) {
                        zeros = 0;
                        continue;
                    }
                    assert(a->data[i] == raw->data[4 + n++]);
                    zeros = a->data[i] ? 0 : zeros + 1;
                }
                assert(n == raw->len - 4);
                coded++;
                inter += p.inter;
                skipped += W * H / 256 - p.inter - p.intra;
                pcm += a->len - before > W * H / 256 * 380;
                assert(intra ? p.intra == W * H / 256 : true);
                last ^= 1;
            }
            avcodec_free_context(&d);
        }
    }
    assert(inter && skipped && pcm);
    reordered();
    rates();
    /* The edges a picture of any even size is padded with. */
    uint8_t small[18 * 34 * 3 / 2], padded[32 * 48 * 3 / 2];
    memset(small, 91, 18 * 34);
    for (unsigned i = 18 * 34; i < sizeof(small); i++) {
        small[i] = i & 1 ? 151 : 77;
    }
    h264_encoder_pad(padded, small, 18, 34);
    for (unsigned i = 0; i < sizeof(padded); i++) {
        assert(padded[i] == (i < 32 * 48 ? 91 : i & 1 ? 151 : 77));
    }
    printf("ok: %u pictures, %u inter, %u skipped macroblocks\n", coded, inter, skipped);
    return 0;
}
