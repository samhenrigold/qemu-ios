/* Where the JPEG block of an A5 or later puts a decode's pixels and finds an encode's: the driver of a block whose
 * version (0x8c) it knows names the pitches, the Cb/Cr plane and the rectangle's corner, and the picture is written
 * at its own size and in the layout asked for, whatever its stream's subsampling. iOS 10.0's wallpaper is a 4:4:4
 * picture asked for as '420f'. Without a pitch (the A4's driver) the rows are tight and as wide as the whole MCUs.
 *
 * SLICE hw/arm/s5l8920_jpeg.c define R_[A-Z_]*
 * SLICE hw/arm/s5l8920_jpeg.c define INT_[A-Z_]*
 * SLICE hw/arm/s5l8920_jpeg.c range static const uint8_t zigzag | /* ---- the block
 * SLICE:block hw/arm/s5l8920_jpeg.c fn jpeg_stream jpeg_decode_start jpeg_source
 * PKG glib-2.0 libjpeg
 */
#include <glib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include <assert.h>
#include <jpeglib.h>
#include "slice.h"

#define MiB (1024 * 1024)
#define ROUND_UP(n, d) (((n) + (d) - 1) / (d) * (d))
#define extract32(v, at, n) (((v) >> (at)) & ((1u << (n)) - 1))

typedef struct S5L8920JPEGState {
    uint32_t regs[0x400];
    uint32_t done;
    FILE *trace;
} S5L8920JPEGState;

enum { W = 60, H = 44, STREAM = 0x8000, OUT = 0x100, CHROMA = 0x4000, PITCH = 192, LUMA = 90, CB = 60, CR = 200 };
static uint8_t memory[0x10000];

static bool jpeg_dma(S5L8920JPEGState *s, uint32_t va, uint8_t *buf, size_t len, bool write)
{
    assert(va + len <= sizeof(memory));
    memcpy(write ? memory + va : buf, write ? buf : memory + va, len);
    return true;
}
static void jpeg_finish(S5L8920JPEGState *s, uint32_t status) { s->done = status; }
#include "block.h"

/* One flat color, 4:4:4: the wallpaper's subsampling. */
static unsigned long stream(void)
{
    struct jpeg_compress_struct c;
    struct jpeg_error_mgr err;
    unsigned char *out = NULL, row[W * 3];
    JSAMPROW r = row;
    unsigned long len = 0;

    for (unsigned x = 0; x < W; x++) {
        row[x * 3] = LUMA; row[x * 3 + 1] = CB; row[x * 3 + 2] = CR;
    }
    c.err = jpeg_std_error(&err);
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &out, &len);
    c.image_width = W;
    c.image_height = H;
    c.input_components = 3;
    c.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, 100, TRUE);
    c.comp_info[0].h_samp_factor = c.comp_info[0].v_samp_factor = 1;
    jpeg_start_compress(&c, TRUE);
    while (c.next_scanline < H) {
        jpeg_write_scanlines(&c, &r, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    memcpy(memory + STREAM, out, len);
    free(out);
    return len;
}

/* The rectangle at `at` holds the samples `want` names in turn, and the bytes around it are untouched. */
static void check(unsigned at, unsigned pitch, unsigned bytes, unsigned rows, const uint8_t want[4])
{
    for (unsigned y = 0; y < rows; y++) {
        for (unsigned x = 0; x < bytes; x++) {
            assert(abs(memory[at + y * pitch + x] - want[x % 4]) <= 1);
        }
        for (unsigned x = bytes; x < pitch; x++) {
            assert(memory[at + y * pitch + x] == 0xee);
        }
    }
    for (unsigned x = 0; x < bytes; x++) {
        assert(memory[at + rows * pitch + x] == 0xee);
    }
}

static void decode(S5L8920JPEGState *s, unsigned long len, uint32_t pitch, uint32_t chroma, uint32_t format,
                   uint32_t origin)
{
    memset(memory, 0xee, STREAM);
    memset(s, 0, sizeof(*s));
    s->regs[R_DEC_STREAM / 4] = STREAM;
    s->regs[R_DEC_LENGTH / 4] = len;
    s->regs[R_DEC_OUT / 4] = OUT;
    s->regs[R_DEC_PITCH / 4] = s->regs[R_DEC_CPITCH / 4] = pitch;
    s->regs[R_DEC_CHROMA / 4] = chroma;
    s->regs[R_DEC_FORMAT / 4] = format;
    s->regs[R_ORIGIN / 4] = origin;
    jpeg_decode_start(s);
    assert(s->done == INT_DEC_DONE);
}

int main(void)
{
    static const uint8_t luma[4] = { LUMA, LUMA, LUMA, LUMA }, cbcr[4] = { CB, CR, CB, CR };
    static const uint8_t yuvs[4] = { LUMA, CB, LUMA, CR }, uyvy[4] = { CB, LUMA, CR, LUMA };
    S5L8920JPEGState s;
    unsigned long len = stream();
    uint8_t row[W * H * 2];

    decode(&s, len, PITCH, CHROMA, 0, 0);                       /* '420f' */
    check(OUT, PITCH, W, H, luma);
    check(CHROMA, PITCH, W, H / 2, cbcr);
    assert(jpeg_source(&s, row, W, H));                         /* the same planes as an encode's source */
    for (unsigned i = 0; i < sizeof(row); i++) {
        assert(abs(row[i] - yuvs[i % 4]) <= 1);
    }
    decode(&s, len, PITCH, 0, 1, 0);                            /* 'yuvs' */
    check(OUT, PITCH, W * 2, H, yuvs);
    decode(&s, len, PITCH, 0, 3, 0);                            /* '2vuy' */
    check(OUT, PITCH, W * 2, H, uyvy);
    s.regs[R_COMP_MODE / 4] = 0x60;
    assert(jpeg_source(&s, row, W, H));
    for (unsigned i = 0; i < sizeof(row); i++) {
        assert(abs(row[i] - yuvs[i % 4]) <= 1);
    }
    decode(&s, len, PITCH, CHROMA, 0, 8 << 2 | 2 << 18);        /* at (8, 2) of the surface */
    check(OUT + 2 * PITCH + 8, PITCH, W, H, luma);
    check(CHROMA + PITCH + 8, PITCH, W, H / 2, cbcr);
    decode(&s, len, 0, 0, 0, 0);                                /* no pitch: whole MCUs, tight */
    assert(abs(memory[OUT + 64 * 48 - 1] - LUMA) <= 1);
    check(OUT + 64 * 48, 64, 64, 24, cbcr);
    puts("PASS: the JPEG block's pixels are where the driver says, in the layout it asks for");
    return 0;
}
