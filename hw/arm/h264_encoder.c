/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A small H.264 baseline encoder for the video encoder models (s5l8920_venc.c, img_topaz.c). The application's
 * FFmpeg only decodes H.264, and what these blocks promise their drivers is easier kept here than asked of a library:
 * a quantizer per picture, the reference picture in the guest's memory, the same picture coded twice, one slice
 * behind four-byte start codes.
 *
 * CAVLC, one slice, 16-bit frame_num, I and P pictures only: a B picture's place in the order (reorder) is kept, but
 * it predicts from the past alone. Macroblocks are I16x16 (vertical,
 * horizontal, DC), P16x16 on one reference, P_Skip and I_PCM. No deblocking (the slice says so).
 * shortcut: whole-pixel motion and no 4x4 intra prediction, so a picture takes more bits than a real encoder's;
 * add those when a guest's bit rate leaves visible blocks.
 */
#include "qemu/osdep.h"
#include "h264_encoder.h"

/* ---- bits ------------------------------------------------------------------------------------------------ */

typedef struct Bits {
    uint8_t *buf;
    size_t pos;
    uint64_t acc;
    unsigned n;         /* bits in acc not yet in buf: under 8 */
} Bits;

static void put(Bits *b, unsigned len, uint32_t v)
{
    b->acc = b->acc << len | v;
    for (b->n += len; b->n >= 8; b->n -= 8) {
        b->buf[b->pos++] = b->acc >> (b->n - 8);
    }
}

static void put_ue(Bits *b, unsigned v)
{
    unsigned len = 32 - __builtin_clz(v + 1);

    put(b, len - 1, 0);
    put(b, len, v + 1);
}

static void put_se(Bits *b, int v)
{
    put_ue(b, v > 0 ? 2 * v - 1 : -2 * v);
}

static unsigned se_bits(int v)
{
    return 63 - 2 * __builtin_clz((v > 0 ? 2 * v - 1 : -2 * v) + 1);
}

static size_t bit_count(const Bits *b)
{
    return b->pos * 8 + b->n;
}

/* Ends the RBSP and appends it as a NAL unit. */
static void put_nal(Bits *b, GByteArray *out, uint8_t header, bool raw)
{
    static const uint8_t start[4] = { 0, 0, 0, 1 }, escape = 3;
    size_t from = 0;

    put(b, 1, 1);
    put(b, (8 - b->n) & 7, 0);
    g_byte_array_append(out, start, sizeof(start));
    g_byte_array_append(out, &header, 1);
    for (size_t i = 2; !raw && i < b->pos; i++) {
        if (i >= from + 2 && !b->buf[i - 1] && !b->buf[i - 2] && b->buf[i] <= 3) {
            g_byte_array_append(out, b->buf + from, i - from);
            g_byte_array_append(out, &escape, 1);
            from = i;
        }
    }
    g_byte_array_append(out, b->buf + from, b->pos - from);
}

/* ---- parameter sets -------------------------------------------------------------------------------------- */

void h264_encoder_sps(GByteArray *out, unsigned profile_idc, unsigned level_idc, unsigned width, unsigned height,
                      unsigned num_ref_frames, bool reorder)
{
    uint8_t buf[64];
    Bits b = { .buf = buf };
    unsigned mbw = DIV_ROUND_UP(width, 16), mbh = DIV_ROUND_UP(height, 16);
    bool crop = width % 16 || height % 16;

    put(&b, 8, profile_idc);
    put(&b, 8, profile_idc == 66 ? 0xc0 : 0);   /* constrained baseline */
    put(&b, 8, level_idc);
    put_ue(&b, 0);              /* seq_parameter_set_id */
    if (profile_idc == 100) {   /* High: 4:2:0, 8 bits, flat scaling */
        put_ue(&b, 1);
        put_ue(&b, 0);
        put_ue(&b, 0);
        put(&b, 2, 0);
    }
    put_ue(&b, 12);             /* log2_max_frame_num_minus4 */
    if (reorder) {
        put_ue(&b, 0);          /* pic_order_cnt_type: each slice says its place */
        put_ue(&b, 12);         /* log2_max_pic_order_cnt_lsb_minus4 */
    } else {
        put_ue(&b, 2);          /* pic_order_cnt_type: decoding order */
    }
    put_ue(&b, num_ref_frames);
    put(&b, 1, 0);
    put_ue(&b, mbw - 1);
    put_ue(&b, mbh - 1);
    put(&b, 2, 3);              /* frame_mbs_only, direct_8x8_inference */
    put(&b, 1, crop);
    if (crop) {
        put_ue(&b, 0);
        put_ue(&b, (mbw * 16 - width) / 2);
        put_ue(&b, 0);
        put_ue(&b, (mbh * 16 - height) / 2);
    }
    put(&b, 1, reorder);        /* VUI, for how far the reordering goes, or a decoder holds back all it can */
    if (reorder) {
        put(&b, 8, 0);          /* none of the parts before bitstream_restriction */
        put(&b, 2, 3);          /* ..., motion_vectors_over_pic_boundaries */
        put_ue(&b, 0);
        put_ue(&b, 0);
        put_ue(&b, 10);
        put_ue(&b, 10);
        put_ue(&b, 1);          /* max_num_reorder_frames */
        put_ue(&b, MAX(num_ref_frames, 2));
    }
    put_nal(&b, out, 0x67, false);
}

void h264_encoder_pps(GByteArray *out, unsigned id)
{
    uint8_t buf[16];
    Bits b = { .buf = buf };

    put_ue(&b, id);
    put_ue(&b, 0);              /* seq_parameter_set_id */
    put(&b, 2, 0);              /* CAVLC, no bottom_field_pic_order */
    put_ue(&b, 0);              /* one slice group */
    put_ue(&b, 0);              /* one active reference */
    put_ue(&b, 0);
    put(&b, 3, 0);              /* no weighted prediction */
    put_se(&b, 0);              /* pic_init_qp 26 */
    put_se(&b, 0);
    put_se(&b, 0);
    put(&b, 3, 4);              /* the slice header controls deblocking */
    put_nal(&b, out, 0x68, false);
}

/* ---- CAVLC (ITU-T H.264 9.2), codes as length and value ---------------------------------------------------- */

/* Table 9-5, by nC class and then total_coeff * 4 + trailing ones. */
static const uint8_t coeff_token_len[3][68] = {
    { 1, 0, 0, 0, 6, 2, 0, 0, 8, 6, 3, 0, 9, 8, 7, 5, 10, 9, 8, 6, 11, 10, 9, 7, 13, 11, 10, 8, 13, 13, 11, 9,
      13, 13, 13, 10, 14, 14, 13, 11, 14, 14, 14, 13, 15, 15, 14, 14, 15, 15, 15, 14, 16, 15, 15, 15,
      16, 16, 16, 15, 16, 16, 16, 16, 16, 16, 16, 16 },
    { 2, 0, 0, 0, 6, 2, 0, 0, 6, 5, 3, 0, 7, 6, 6, 4, 8, 6, 6, 4, 8, 7, 7, 5, 9, 8, 8, 6, 11, 9, 9, 6,
      11, 11, 11, 7, 12, 11, 11, 9, 12, 12, 12, 11, 12, 12, 12, 11, 13, 13, 13, 12, 13, 13, 13, 13,
      13, 14, 13, 13, 14, 14, 14, 13, 14, 14, 14, 14 },
    { 4, 0, 0, 0, 6, 4, 0, 0, 6, 5, 4, 0, 6, 5, 5, 4, 7, 5, 5, 4, 7, 5, 5, 4, 7, 6, 6, 4, 7, 6, 6, 4,
      8, 7, 7, 5, 8, 8, 7, 6, 9, 8, 8, 7, 9, 9, 8, 8, 9, 9, 9, 8, 10, 9, 9, 9,
      10, 10, 10, 10, 10, 10, 10, 10, 10, 10, 10, 10 },
};
static const uint8_t coeff_token_bits[3][68] = {
    { 1, 0, 0, 0, 5, 1, 0, 0, 7, 4, 1, 0, 7, 6, 5, 3, 7, 6, 5, 3, 7, 6, 5, 4, 15, 6, 5, 4, 11, 14, 5, 4,
      8, 10, 13, 4, 15, 14, 9, 4, 11, 10, 13, 12, 15, 14, 9, 12, 11, 10, 13, 8, 15, 1, 9, 12,
      11, 14, 13, 8, 7, 10, 9, 12, 4, 6, 5, 8 },
    { 3, 0, 0, 0, 11, 2, 0, 0, 7, 7, 3, 0, 7, 10, 9, 5, 7, 6, 5, 4, 4, 6, 5, 6, 7, 6, 5, 8, 15, 6, 5, 4,
      11, 14, 13, 4, 15, 10, 9, 4, 11, 14, 13, 12, 8, 10, 9, 8, 15, 14, 13, 12, 11, 10, 9, 12,
      7, 11, 6, 8, 9, 8, 10, 1, 7, 6, 5, 4 },
    { 15, 0, 0, 0, 15, 14, 0, 0, 11, 15, 13, 0, 8, 12, 14, 12, 15, 10, 11, 11, 11, 8, 9, 10, 9, 14, 13, 9,
      8, 10, 9, 8, 15, 14, 13, 13, 11, 14, 10, 12, 15, 10, 13, 12, 11, 14, 9, 12, 8, 10, 13, 8,
      13, 7, 9, 12, 9, 12, 11, 10, 5, 8, 7, 6, 1, 4, 3, 2 },
};
static const uint8_t chroma_dc_token_len[20] = { 2, 0, 0, 0, 6, 1, 0, 0, 6, 6, 3, 0, 6, 7, 7, 6, 6, 8, 8, 7 };
static const uint8_t chroma_dc_token_bits[20] = { 1, 0, 0, 0, 7, 1, 0, 0, 4, 6, 1, 0, 3, 3, 2, 5, 2, 3, 2, 0 };

/* Tables 9-7 and 9-8, by total_coeff - 1 and total_zeros. */
static const uint8_t total_zeros_len[15][16] = {
    { 1, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 9 }, { 3, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 6, 6, 6, 6 },
    { 4, 3, 3, 3, 4, 4, 3, 3, 4, 5, 5, 6, 5, 6 }, { 5, 3, 4, 4, 3, 3, 3, 4, 3, 4, 5, 5, 5 },
    { 4, 4, 4, 3, 3, 3, 3, 3, 4, 5, 4, 5 }, { 6, 5, 3, 3, 3, 3, 3, 3, 4, 3, 6 }, { 6, 5, 3, 3, 3, 2, 3, 4, 3, 6 },
    { 6, 4, 5, 3, 2, 2, 3, 3, 6 }, { 6, 6, 4, 2, 2, 3, 2, 5 }, { 5, 5, 3, 2, 2, 2, 4 }, { 4, 4, 3, 3, 1, 3 },
    { 4, 4, 2, 1, 3 }, { 3, 3, 1, 2 }, { 2, 2, 1 }, { 1, 1 },
};
static const uint8_t total_zeros_bits[15][16] = {
    { 1, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 1 }, { 7, 6, 5, 4, 3, 5, 4, 3, 2, 3, 2, 3, 2, 1, 0 },
    { 5, 7, 6, 5, 4, 3, 4, 3, 2, 3, 2, 1, 1, 0 }, { 3, 7, 5, 4, 6, 5, 4, 3, 3, 2, 2, 1, 0 },
    { 5, 4, 3, 7, 6, 5, 4, 3, 2, 1, 1, 0 }, { 1, 1, 7, 6, 5, 4, 3, 2, 1, 1, 0 }, { 1, 1, 5, 4, 3, 3, 2, 1, 1, 0 },
    { 1, 1, 1, 3, 3, 2, 2, 1, 0 }, { 1, 0, 1, 3, 2, 1, 1, 1 }, { 1, 0, 1, 3, 2, 1, 1 }, { 0, 1, 1, 2, 1, 3 },
    { 0, 1, 1, 1, 1 }, { 0, 1, 1, 1 }, { 0, 1, 1 }, { 0, 1 },
};
static const uint8_t chroma_dc_zeros_len[3][4] = { { 1, 2, 3, 3 }, { 1, 2, 2 }, { 1, 1 } };
static const uint8_t chroma_dc_zeros_bits[3][4] = { { 1, 1, 1, 0 }, { 1, 1, 0 }, { 1, 0 } };

/* Table 9-10, by the zeros left (7: more than 6) - 1 and run_before. */
static const uint8_t run_len[7][15] = {
    { 1, 1 }, { 1, 2, 2 }, { 2, 2, 2, 2 }, { 2, 2, 2, 3, 3 }, { 2, 2, 3, 3, 3, 3 }, { 2, 3, 3, 3, 3, 3, 3 },
    { 3, 3, 3, 3, 3, 3, 3, 4, 5, 6, 7, 8, 9, 10, 11 },
};
static const uint8_t run_bits[7][15] = {
    { 1, 0 }, { 1, 1, 0 }, { 3, 2, 1, 0 }, { 3, 2, 1, 1, 0 }, { 3, 2, 3, 2, 1, 0 }, { 3, 0, 1, 3, 2, 5, 4 },
    { 7, 6, 5, 4, 3, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1 },
};

/* residual_block_cavlc: n coefficients in scan order; nc -1 is a chroma DC block. Returns total_coeff. */
static unsigned put_residual(Bits *b, const int16_t *coef, unsigned n, int nc)
{
    int16_t level[16];
    uint8_t run[16];
    unsigned total = 0, ones = 0, zeros = 0, last = 0;
    unsigned suffix;

    for (unsigned i = n; i-- > 0;) {    /* the highest frequency first */
        if (!coef[i]) {
            continue;
        }
        if (total) {
            run[total - 1] = last - i - 1;
        } else {
            zeros = i + 1;
        }
        last = i;
        level[total++] = coef[i];
    }
    if (total) {
        run[total - 1] = last;
        zeros -= total;
    }
    while (ones < MIN(total, 3) && abs(level[ones]) == 1) {
        ones++;
    }
    if (nc < 0) {
        put(b, chroma_dc_token_len[total * 4 + ones], chroma_dc_token_bits[total * 4 + ones]);
    } else if (nc >= 8) {
        put(b, 6, total ? (total - 1) << 2 | ones : 3);
    } else {
        unsigned t = nc < 2 ? 0 : nc < 4 ? 1 : 2;
        put(b, coeff_token_len[t][total * 4 + ones], coeff_token_bits[t][total * 4 + ones]);
    }
    if (!total) {
        return 0;
    }
    for (unsigned i = 0; i < ones; i++) {
        put(b, 1, level[i] < 0);
    }
    suffix = total > 10 && ones < 3;
    for (unsigned i = ones; i < total; i++) {
        unsigned code = level[i] > 0 ? 2 * level[i] - 2 : -2 * level[i] - 1;
        unsigned escape = suffix ? 15u << suffix : 30;

        if (i == ones && ones < 3) {
            code -= 2;
        }
        if (code >= escape) {
            put(b, 16, 1);
            put(b, 12, code - escape);
        } else if (suffix) {
            put(b, (code >> suffix) + 1, 1);
            put(b, suffix, code & ((1u << suffix) - 1));
        } else if (code < 14) {
            put(b, code + 1, 1);
        } else {
            put(b, 15, 1);
            put(b, 4, code - 14);
        }
        if (!suffix) {
            suffix = 1;
        }
        if (abs(level[i]) > 3 << (suffix - 1) && suffix < 6) {
            suffix++;
        }
    }
    if (total < n) {
        if (nc < 0) {
            put(b, chroma_dc_zeros_len[total - 1][zeros], chroma_dc_zeros_bits[total - 1][zeros]);
        } else {
            put(b, total_zeros_len[total - 1][zeros], total_zeros_bits[total - 1][zeros]);
        }
    }
    for (unsigned i = 0; i + 1 < total && zeros; i++) {
        unsigned t = MIN(zeros, 7) - 1;
        put(b, run_len[t][run[i]], run_bits[t][run[i]]);
        zeros -= run[i];
    }
    return total;
}

/* ---- transform and quantizer (8.5) ------------------------------------------------------------------------- */

static const uint8_t zigzag[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const uint16_t quant[6][3] = {
    { 13107, 5243, 8066 }, { 11916, 4660, 7490 }, { 10082, 4194, 6554 },
    { 9362, 3647, 5825 }, { 8192, 3355, 5243 }, { 7282, 2893, 4559 },
};
static const uint8_t dequant[6][3] = {
    { 10, 16, 13 }, { 11, 18, 14 }, { 13, 20, 16 }, { 14, 23, 18 }, { 16, 25, 20 }, { 18, 29, 23 },
};

static unsigned coef_class(unsigned i)
{
    return (i & 1) && (i & 4) ? 1 : (i & 1) || (i & 4) ? 2 : 0;
}

static void forward(int *c, const uint8_t *src, const uint8_t *pred, unsigned pitch, unsigned step)
{
    int t[16];

    for (unsigned y = 0; y < 4; y++, src += pitch, pred += pitch) {
        int d[4];
        for (unsigned x = 0; x < 4; x++) {
            d[x] = src[x * step] - pred[x * step];
        }
        int a = d[0] + d[3], b = d[1] + d[2], e = d[1] - d[2], f = d[0] - d[3];
        t[y * 4] = a + b;
        t[y * 4 + 1] = 2 * f + e;
        t[y * 4 + 2] = a - b;
        t[y * 4 + 3] = f - 2 * e;
    }
    for (unsigned x = 0; x < 4; x++) {
        int a = t[x] + t[12 + x], b = t[4 + x] + t[8 + x], e = t[4 + x] - t[8 + x], f = t[x] - t[12 + x];
        c[x] = a + b;
        c[4 + x] = 2 * f + e;
        c[8 + x] = a - b;
        c[12 + x] = f - 2 * e;
    }
}

static int quantize(int c, unsigned mf, unsigned shift, bool intra)
{
    int v = ((unsigned)abs(c) * mf + (1u << shift) / (intra ? 3 : 6)) >> shift;

    return c < 0 ? -v : v;
}

/* Adds the inverse transform of c to pred. */
static void inverse(uint8_t *dst, const uint8_t *pred, int *c, unsigned pitch, unsigned step)
{
    for (unsigned i = 0; i < 16; i += 4) {
        int a = c[i] + c[i + 2], b = c[i] - c[i + 2];
        int e = (c[i + 1] >> 1) - c[i + 3], f = c[i + 1] + (c[i + 3] >> 1);
        c[i] = a + f;
        c[i + 1] = b + e;
        c[i + 2] = b - e;
        c[i + 3] = a - f;
    }
    for (unsigned x = 0; x < 4; x++) {
        int a = c[x] + c[x + 8], b = c[x] - c[x + 8];
        int e = (c[x + 4] >> 1) - c[x + 12], f = c[x + 4] + (c[x + 12] >> 1);
        int r[4] = { a + f, b + e, b - e, a - f };
        for (unsigned y = 0; y < 4; y++) {
            int v = pred[y * pitch + x * step] + ((r[y] + 32) >> 6);
            dst[y * pitch + x * step] = MIN(MAX(v, 0), 255);
        }
    }
}

static void hadamard4(int *d)
{
    for (unsigned pass = 0; pass < 2; pass++) {
        unsigned s = pass ? 4 : 1, o = pass ? 1 : 4;
        for (unsigned i = 0; i < 4; i++, d += o) {
            int a = d[0] + d[3 * s], b = d[s] + d[2 * s], e = d[s] - d[2 * s], f = d[0] - d[3 * s];
            d[0] = a + b;
            d[s] = f + e;
            d[2 * s] = a - b;
            d[3 * s] = f - e;
        }
        d -= 4 * o;
    }
}

/* ---- macroblocks ------------------------------------------------------------------------------------------- */

typedef struct Vector {
    int16_t x, y;       /* in whole pixels; coded in quarters */
} Vector;

typedef struct Encoder {
    H264EncoderPicture *p;
    Bits b;
    unsigned mbw, mbh, pitch, qp, chroma_qp, lambda;
    unsigned mx, my, skips;
    uint8_t *inter;     /* by macroblock */
    Vector *mv;
    uint8_t *nz[3];     /* total_coeff of every 4x4 block: luma, Cb, Cr */
    uint8_t pred[384];  /* the macroblock's prediction, pitch 16: luma, then interleaved chroma */
    int16_t level[2][27][16];
} Encoder;

/* The number of 4x4 blocks' coefficients around one, 9.2.1's nC. */
static int neighbors_nz(const Encoder *e, unsigned plane, unsigned x, unsigned y)
{
    unsigned stride = e->mbw * (plane ? 2 : 4);
    const uint8_t *nz = e->nz[plane] + y * stride + x;

    return x && y ? (nz[-1] + nz[-(int)stride] + 1) >> 1 : x ? nz[-1] : y ? nz[-(int)stride] : 0;
}

static void set_nz(Encoder *e, unsigned v)
{
    for (unsigned y = 0; y < 4; y++) {
        memset(e->nz[0] + (e->my * 4 + y) * e->mbw * 4 + e->mx * 4, v, 4);
    }
    for (unsigned y = 0; y < 2; y++) {
        memset(e->nz[1] + (e->my * 2 + y) * e->mbw * 2 + e->mx * 2, v, 2);
        memset(e->nz[2] + (e->my * 2 + y) * e->mbw * 2 + e->mx * 2, v, 2);
    }
}

static unsigned sad(const uint8_t *a, unsigned ap, const uint8_t *b, unsigned bp, unsigned w, unsigned h)
{
    unsigned sum = 0;

    for (unsigned y = 0; y < h; y++, a += ap, b += bp) {
        for (unsigned x = 0; x < w; x++) {
            sum += abs(a[x] - b[x]);
        }
    }
    return sum;
}

static const uint8_t *chroma_of(const Encoder *e, const uint8_t *picture)
{
    return picture + (size_t)e->pitch * e->p->height;
}

/* 8.3.3 and 8.3.4 for the modes used: 0 vertical, 1 horizontal, 2 DC of the 16x16 luma or 16x8 (NV12) chroma. */
static bool predict_intra(const Encoder *e, unsigned plane, unsigned mode, uint8_t *dst)
{
    const uint8_t *r = (plane ? chroma_of(e, e->p->recon) : e->p->recon) +
                       (size_t)e->my * (plane ? 8 : 16) * e->pitch + e->mx * 16;
    int rows = plane ? 8 : 16, step = plane + 1, pitch = e->pitch;

    if ((mode == 0 && !e->my) || (mode == 1 && !e->mx)) {
        return false;
    }
    for (int y = 0; y < rows && mode < 2; y++) {
        for (int x = 0; x < 16; x++) {
            dst[y * 16 + x] = mode ? r[y * pitch + x % step - step] : r[x - pitch];
        }
    }
    for (int c = 0; mode == 2 && c < step; c++) {
        /* Luma averages all it has. Chroma does that by 4x4 block, and off the diagonal takes one side alone. */
        int size = plane ? 4 : 16;
        for (int by = 0; by < rows; by += size) {
            for (int bx = 0; bx < 16 / step; bx += size) {
                bool top = e->my, left = e->mx;
                unsigned sum = 0, v;
                if (plane && bx && !by && top) {
                    left = false;
                } else if (plane && by && !bx && left) {
                    top = false;
                }
                for (int i = 0; i < size; i++) {
                    sum += top ? r[(bx + i) * step + c - pitch] : 0;
                    sum += left ? r[(by + i) * pitch + c - step] : 0;
                }
                v = top && left ? (sum + size) / (2 * size) : top || left ? (sum + size / 2) / size : 128;
                for (int y = 0; y < size; y++) {
                    for (int x = 0; x < size; x++) {
                        dst[(by + y) * 16 + (bx + x) * step + c] = v;
                    }
                }
            }
        }
    }
    return true;
}

/* The whole block lies in the picture (search), which puts chroma's half pixels inside it as well. */
static void predict_inter(Encoder *e, Vector mv)
{
    unsigned x0 = e->mx * 16 + mv.x, y0 = e->my * 16 + mv.y;
    const uint8_t *r = e->p->reference + (size_t)y0 * e->pitch + x0;
    unsigned dx = x0 % 2 * 2, dy = y0 % 2 * e->pitch;

    for (unsigned y = 0; y < 16; y++) {
        memcpy(e->pred + y * 16, r + y * e->pitch, 16);
    }
    r = chroma_of(e, e->p->reference) + (size_t)(y0 / 2) * e->pitch + x0 / 2 * 2;
    for (unsigned y = 0; y < 8; y++, r += e->pitch) {
        for (unsigned x = 0; x < 16; x++) {
            e->pred[256 + y * 16 + x] = (r[x] + r[x + dx] + r[x + dy] + r[x + dx + dy] + 2) >> 2;
        }
    }
}

/* 8.4.1.3: the median of the neighbors' vectors. Also gives P_Skip's (8.4.1.1). */
static Vector predict_vector(const Encoder *e, Vector *skip)
{
    unsigned i = e->my * e->mbw + e->mx, n = 0;
    Vector v[3] = { { 0 } }, one = { 0 }, m;
    bool a = e->mx, b = e->my, c = b && e->mx + 1 < e->mbw, d = a && b;
    int at[3] = { a ? (int)i - 1 : -1, b ? (int)(i - e->mbw) : -1,
                  c ? (int)(i - e->mbw + 1) : d ? (int)(i - e->mbw - 1) : -1 };

    for (unsigned k = 0; k < 3; k++) {
        if (at[k] >= 0 && e->inter[at[k]]) {
            v[k] = one = e->mv[at[k]];
            n++;
        }
    }
    if (n == 1 || (a && !b && !c && !d)) {
        m = a && !b ? v[0] : one;
    } else {
        m.x = MAX(MIN(v[0].x, v[1].x), MIN(MAX(v[0].x, v[1].x), v[2].x));
        m.y = MAX(MIN(v[0].y, v[1].y), MIN(MAX(v[0].y, v[1].y), v[2].y));
    }
    *skip = m;
    if (!a || !b || (e->inter[i - 1] && !v[0].x && !v[0].y) || (e->inter[i - e->mbw] && !v[1].x && !v[1].y)) {
        *skip = (Vector) { 0 };
    }
    return m;
}

/* The best whole-pixel vector whose block lies in the picture, and its SAD. */
static Vector search(const Encoder *e, const uint8_t *src, Vector pred, Vector skip, unsigned *best_sad)
{
    int x0 = e->mx * 16, y0 = e->my * 16, w = e->pitch - 16, h = e->p->height - 16;
    unsigned i = e->my * e->mbw + e->mx, best = UINT_MAX;
    Vector mv = { 0 }, start[5] = { skip, { 0 }, pred };

    if (e->mx) {
        start[3] = e->mv[i - 1];
    }
    if (e->my) {
        start[4] = e->mv[i - e->mbw];
    }
#define TRY(cx, cy) ({                                                                                              \
        int x_ = (cx), y_ = (cy);                                                                                   \
        bool better = false;                                                                                        \
        if (x0 + x_ >= 0 && x0 + x_ <= w && y0 + y_ >= 0 && y0 + y_ <= h && abs(x_) <= 120 && abs(y_) <= 60) {      \
            unsigned s_ = sad(src, e->pitch, e->p->reference + (size_t)(y0 + y_) * e->pitch + x0 + x_, e->pitch, 16, 16); \
            unsigned cost = s_ + (x_ == skip.x && y_ == skip.y ? 0 :                                                \
                                  e->lambda * (4 + se_bits((x_ - pred.x) * 4) + se_bits((y_ - pred.y) * 4)));       \
            better = cost < best;                                                                                   \
            if (better) {                                                                                           \
                best = cost;                                                                                        \
                *best_sad = s_;                                                                                     \
                mv = (Vector) { x_, y_ };                                                                           \
            }                                                                                                       \
        }                                                                                                           \
        better; })
    for (unsigned k = 0; k < ARRAY_SIZE(start); k++) {
        TRY(start[k].x, start[k].y);
    }
    for (int step = 8; step && *best_sad > 256; step /= 2) {
        for (unsigned turns = 0; turns < 16; turns++) {
            Vector c = mv;
            bool moved = TRY(c.x - step, c.y);
            moved |= TRY(c.x + step, c.y);
            moved |= TRY(c.x, c.y - step);
            moved |= TRY(c.x, c.y + step);
            if (!moved) {
                break;
            }
        }
    }
#undef TRY
    return mv;
}

/*
 * Quantizes the macroblock against e->pred, writes its recon, and returns coded_block_pattern. level[0] is luma
 * (0-15, 24 the 16x16 DC); level[1] chroma (0-3 Cb, 4-7 Cr, 24 and 25 their DC).
 */
static unsigned transform(Encoder *e, const uint8_t *sy, const uint8_t *sc, uint8_t *ry, uint8_t *rc, bool intra)
{
    unsigned cbp = 0, q = e->qp / 6, m = e->qp % 6, cq = e->chroma_qp / 6, cm = e->chroma_qp % 6;
    uint8_t src[384];
    int c[16][16], dc[16];

    for (unsigned y = 0; y < 16; y++) {
        memcpy(src + y * 16, sy + y * e->pitch, 16);
    }
    for (unsigned y = 0; y < 8; y++) {
        memcpy(src + 256 + y * 16, sc + y * e->pitch, 16);
    }
    for (unsigned i = 0; i < 16; i++) {     /* in coding order: four in each 8x8 */
        unsigned x = (i & 1) | (i >> 1 & 2), y = (i >> 1 & 1) | (i >> 2 & 2), at = y * 64 + x * 4;
        int16_t *level = e->level[0][i];

        forward(c[i], src + at, e->pred + at, 16, 1);
        if (intra) {
            dc[y * 4 + x] = c[i][0];
            c[i][0] = 0;
        }
        for (unsigned k = 0; k < 16; k++) {
            unsigned r = zigzag[k], cl = coef_class(r);
            level[k] = c[i][r] ? quantize(c[i][r], quant[m][cl], 15 + q, intra) : 0;
            c[i][r] = level[k] * (dequant[m][cl] << q);
            cbp |= level[k] ? (intra ? 15 : 1u << (i / 4)) : 0;
        }
    }
    if (intra) {
        hadamard4(dc);
        for (unsigned k = 0; k < 16; k++) {
            unsigned r = zigzag[k];
            e->level[0][24][k] = quantize(dc[r] / 2, quant[m][0], 16 + q, true);
            dc[r] = e->level[0][24][k];
        }
        hadamard4(dc);
    }
    for (unsigned i = 0; i < 16; i++) {
        unsigned x = (i & 1) | (i >> 1 & 2), y = (i >> 1 & 1) | (i >> 2 & 2);
        uint8_t out[4 * 16];
        if (intra) {
            c[i][0] = dc[y * 4 + x] * (dequant[m][0] << (q - 2));
        }
        inverse(out, e->pred + y * 64 + x * 4, c[i], 16, 1);
        for (unsigned r = 0; r < 4; r++) {
            memcpy(ry + (y * 4 + r) * e->pitch + x * 4, out + r * 16, 4);
        }
    }
    for (unsigned p = 0; p < 2; p++) {
        int16_t *level = e->level[1][24 + p];
        int d[4], s[4];
        for (unsigned i = 0; i < 4; i++) {
            unsigned at = 256 + (i >> 1) * 64 + (i & 1) * 8 + p;
            forward(c[i], src + at, e->pred + at, 16, 2);
            d[i] = c[i][0];
            c[i][0] = 0;
            for (unsigned k = 0; k < 16; k++) {
                unsigned r = zigzag[k], cl = coef_class(r);
                int v = c[i][r] ? quantize(c[i][r], quant[cm][cl], 15 + cq, intra) : 0;
                e->level[1][p * 4 + i][k] = v;
                c[i][r] = v * (dequant[cm][cl] << cq);
                cbp |= v ? 32 : 0;
            }
        }
        s[0] = d[0] + d[1] + d[2] + d[3];
        s[1] = d[0] - d[1] + d[2] - d[3];
        s[2] = d[0] + d[1] - d[2] - d[3];
        s[3] = d[0] - d[1] - d[2] + d[3];
        for (unsigned i = 0; i < 4; i++) {
            level[i] = d[i] = quantize(s[i], quant[cm][0], 16 + cq, intra);
            cbp |= level[i] && !(cbp & 32) ? 16 : 0;
        }
        s[0] = d[0] + d[1] + d[2] + d[3];
        s[1] = d[0] - d[1] + d[2] - d[3];
        s[2] = d[0] + d[1] - d[2] - d[3];
        s[3] = d[0] - d[1] - d[2] + d[3];
        for (unsigned i = 0; i < 4; i++) {
            unsigned at = (i >> 1) * 4 * e->pitch + (i & 1) * 8 + p;
            uint8_t out[4 * 16];
            c[i][0] = s[i] * (dequant[cm][0] << cq) >> 1;
            inverse(out, e->pred + 256 + (i >> 1) * 64 + (i & 1) * 8 + p, c[i], 16, 2);
            for (unsigned r = 0; r < 4; r++) {
                for (unsigned x = 0; x < 4; x++) {
                    rc[at + r * e->pitch + x * 2] = out[r * 16 + x * 2];
                }
            }
        }
    }
    return cbp & 32 ? cbp & ~16u : cbp;
}

/* Table 9-4, inter: coded_block_pattern by codeNum. */
static const uint8_t inter_cbp[48] = {
    0, 16, 1, 2, 4, 8, 32, 3, 5, 10, 12, 15, 47, 7, 11, 13, 14, 6, 9, 31, 35, 37, 42, 44,
    33, 34, 36, 40, 39, 43, 45, 46, 17, 18, 20, 24, 19, 21, 26, 28, 23, 27, 29, 30, 22, 25, 38, 41,
};

static void put_macroblock_residual(Encoder *e, unsigned cbp, bool intra)
{
    set_nz(e, 0);
    if (intra) {
        put_residual(&e->b, e->level[0][24], 16, neighbors_nz(e, 0, e->mx * 4, e->my * 4));
    }
    for (unsigned i = 0; i < 16; i++) {
        unsigned x = e->mx * 4 + ((i & 1) | (i >> 1 & 2)), y = e->my * 4 + ((i >> 1 & 1) | (i >> 2 & 2));
        if (cbp & 1u << (i / 4)) {
            e->nz[0][y * e->mbw * 4 + x] =
                put_residual(&e->b, e->level[0][i] + intra, 16 - intra, neighbors_nz(e, 0, x, y));
        }
    }
    for (unsigned p = 0; p < 2 && cbp >> 4; p++) {
        put_residual(&e->b, e->level[1][24 + p], 4, -1);
    }
    for (unsigned i = 0; i < 8 && cbp >> 4 == 2; i++) {
        unsigned x = e->mx * 2 + (i & 1), y = e->my * 2 + (i >> 1 & 1), plane = 1 + i / 4;
        e->nz[plane][y * e->mbw * 2 + x] =
            put_residual(&e->b, e->level[1][i] + 1, 15, neighbors_nz(e, plane, x, y));
    }
}

static void encode_macroblock(Encoder *e)
{
    H264EncoderPicture *p = e->p;
    size_t luma = (size_t)e->my * 16 * e->pitch + e->mx * 16;
    size_t chroma = (size_t)p->height * e->pitch + (size_t)e->my * 8 * e->pitch + e->mx * 16;
    const uint8_t *sy = p->source + luma, *sc = p->source + chroma;
    uint8_t *ry = p->recon + luma, *rc = p->recon + chroma, try[256];
    unsigned i = e->my * e->mbw + e->mx, cbp, mode = 2, chroma_mode = 2, inter_sad = 0;
    unsigned intra_type = p->reference ? 6 : 1;     /* mb_type of I_16x16_0_0_0 */
    unsigned best = UINT_MAX;
    Vector mv = { 0 }, skip, pred;
    Bits rewind;

    for (unsigned m = 0; m < 3; m++) {
        if (predict_intra(e, 0, m, try)) {
            unsigned s = sad(sy, e->pitch, try, 16, 16, 16);
            if (s < best) {
                best = s;
                mode = m;
            }
        }
    }
    e->inter[i] = false;
    if (p->reference) {
        pred = predict_vector(e, &skip);
        mv = search(e, sy, pred, skip, &inter_sad);
        e->inter[i] = inter_sad <= best + 24 * e->lambda;
        e->mv[i] = e->inter[i] ? mv : (Vector) { 0 };
    }

    p->intra_sad += best;
    p->sad += e->inter[i] ? inter_sad : best;
    if (e->inter[i]) {
        predict_inter(e, mv);
        cbp = transform(e, sy, sc, ry, rc, false);
        if (!cbp && mv.x == skip.x && mv.y == skip.y) {
            e->skips++;
            set_nz(e, 0);
            return;
        }
    } else {
        predict_intra(e, 0, mode, e->pred);
        best = UINT_MAX;
        for (unsigned m = 0; m < 3; m++) {
            if (predict_intra(e, 1, m, try)) {
                unsigned s = sad(sc, e->pitch, try, 16, 16, 8);
                if (s < best) {
                    best = s;
                    chroma_mode = m;
                    memcpy(e->pred + 256, try, 128);
                }
            }
        }
        cbp = transform(e, sy, sc, ry, rc, true);
    }

    if (p->reference) {
        put_ue(&e->b, e->skips);
        e->skips = 0;
    }
    rewind = e->b;
    if (e->inter[i]) {
        unsigned code = 0;
        p->inter++;
        put_ue(&e->b, 0);       /* P_L0_16x16 */
        put_se(&e->b, (mv.x - pred.x) * 4);
        put_se(&e->b, (mv.y - pred.y) * 4);
        while (inter_cbp[code] != cbp) {
            code++;
        }
        put_ue(&e->b, code);
        if (cbp) {
            put_se(&e->b, 0);
        }
    } else {
        static const uint8_t chroma_code[3] = { 2, 1, 0 };
        p->intra++;
        put_ue(&e->b, intra_type + mode + 4 * (cbp >> 4) + (cbp & 15 ? 12 : 0));
        put_ue(&e->b, chroma_code[chroma_mode]);
        put_se(&e->b, 0);
    }
    p->residual_bits -= bit_count(&e->b);
    put_macroblock_residual(e, cbp, !e->inter[i]);
    p->residual_bits += bit_count(&e->b);
    if (bit_count(&e->b) - bit_count(&rewind) > 3200) {     /* A.3.1: a macroblock's limit; I_PCM is within it */
        e->b = rewind;
        put_ue(&e->b, intra_type + 24);
        put(&e->b, (8 - e->b.n) & 7, 0);
        for (unsigned y = 0; y < 16; y++) {
            for (unsigned x = 0; x < 16; x++) {
                put(&e->b, 8, ry[y * e->pitch + x] = sy[y * e->pitch + x]);
            }
        }
        for (unsigned k = 0; k < 128; k++) {
            unsigned at = (k % 64 / 8) * e->pitch + k % 8 * 2 + k / 64;
            put(&e->b, 8, rc[at] = sc[at]);
        }
        set_nz(e, 16);
        p->inter -= e->inter[i];
        p->intra += e->inter[i];
        e->inter[i] = false;
        e->mv[i] = (Vector) { 0 };
    }
}

void h264_encoder_pad(uint8_t *dst, const uint8_t *src, unsigned width, unsigned height)
{
    unsigned pitch = ROUND_UP(width, 16);

    for (unsigned plane = 0; plane < 2; plane++, src += (size_t)width * height) {
        unsigned rows = height >> plane, step = plane + 1;
        for (unsigned y = 0; y < ROUND_UP(height, 16) >> plane; y++, dst += pitch) {
            const uint8_t *row = src + (size_t)MIN(y, rows - 1) * width;
            memcpy(dst, row, width);
            for (unsigned x = width; x < pitch; x++) {
                dst[x] = row[width - step + x % step];
            }
        }
    }
}

void h264_encoder_picture(H264EncoderPicture *p, GByteArray *out)
{
    static const uint8_t chroma_qp[22] = { 29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39 };
    Encoder e = {
        .p = p, .mbw = p->width / 16, .mbh = p->height / 16, .pitch = p->width,
        .qp = MIN(MAX(p->qp, H264_ENCODER_MIN_QP), 51),
    };
    unsigned mbs = e.mbw * e.mbh;
    /* At most 3200 bits and a skip run each, and room for one macroblock before it falls back to I_PCM. */
    g_autofree uint8_t *buf = g_malloc((size_t)mbs * 408 + 4096);
    g_autofree uint8_t *inter = g_malloc0(mbs), *nz = g_malloc0(mbs * 24);
    g_autofree Vector *mv = g_new0(Vector, mbs);

    assert(!(p->width % 16) && !(p->height % 16) && mbs);
    e.b.buf = buf;
    e.inter = inter;
    e.mv = mv;
    e.nz[0] = nz;
    e.nz[1] = nz + mbs * 16;
    e.nz[2] = nz + mbs * 20;
    e.chroma_qp = e.qp < 30 ? e.qp : chroma_qp[e.qp - 30];
    e.lambda = 1u << ((e.qp - 12) / 6);
    p->intra = p->inter = p->sad = p->intra_sad = p->residual_bits = 0;

    put_ue(&e.b, 0);                            /* first_mb_in_slice */
    put_ue(&e.b, p->reference ? 0 : 2);
    put_ue(&e.b, 0);                            /* pic_parameter_set_id */
    put(&e.b, 16, p->frame_num & 0xffff);
    if (p->idr) {
        put_ue(&e.b, p->idr_pic_id);
    }
    if (p->reorder) {
        put(&e.b, 16, p->poc & 0xffff);
    }
    if (p->reference) {
        put(&e.b, 2, 0);                        /* one active reference, in its own order */
    }
    if (!p->disposable) {
        put(&e.b, p->idr ? 2 : 1, 0);           /* a short-term reference */
    }
    put_se(&e.b, (int)e.qp - 26);
    put_ue(&e.b, 1);                            /* no deblocking */
    for (e.my = 0; e.my < e.mbh; e.my++) {
        for (e.mx = 0; e.mx < e.mbw; e.mx++) {
            encode_macroblock(&e);
        }
    }
    if (e.skips) {
        put_ue(&e.b, e.skips);
    }
    put_nal(&e.b, out, p->idr ? 0x65 : p->disposable ? 0x01 : 0x61, p->raw);
}

/* A step for a picture far from its share, and towards paying the debt back over a second. */
void h264_encoder_rate(H264EncoderRate *r, uint32_t share, unsigned rate, uint32_t bits, bool intra, unsigned least,
                       unsigned most)
{
    int64_t want, bound;
    int qp = r->qp;

    rate = MIN(MAX(rate, 1), 120);
    share = MIN(MAX(share, 1), INT32_MAX / 256);
    bound = (int64_t)share * 2 * rate;
    r->debt = MIN(MAX((int64_t)r->debt + bits - share, -bound), MIN(bound, INT32_MAX));
    want = MAX((int64_t)share - r->debt / (int)rate, share / 4);
    if (!intra) {
        qp += bits > 2 * want ? 3 : bits > want + want / 8 ? 1 : bits < want / 2 ? -2 : bits < want - want / 8 ? -1 : 0;
    }
    r->qp = MIN(MAX(qp, (int)MAX(least, H264_ENCODER_MIN_QP)), (int)(most ? MIN(most, 51) : 51));
}
