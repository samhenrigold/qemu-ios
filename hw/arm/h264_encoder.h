/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_H264_ENCODER_H
#define HW_ARM_H264_ENCODER_H
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * One picture to code. Every plane pointer is an NV12 picture of width x height, luma and then interleaved chroma,
 * without padding. The encoder keeps nothing between pictures: the reference is the recon of the picture before.
 */
typedef struct H264EncoderPicture {
    unsigned width, height;             /* coded: multiples of 16 */
    const uint8_t *source, *reference;  /* reference NULL: an intra picture */
    uint8_t *recon;                     /* out: what a decoder shows, the next picture's reference */
    unsigned qp, frame_num, idr_pic_id;
    bool idr;
    bool disposable;                    /* no reference: the next picture has this one's frame_num */
    bool reorder;                       /* the stream's SPS said so, and poc is the picture's place in display order */
    unsigned poc;
    bool raw;                           /* no emulation prevention bytes: the caller's guest inserts them */
    unsigned intra, inter;              /* out: macroblocks of each kind; the rest were skipped */
    uint32_t sad, intra_sad;            /* out: sums over the picture, of the chosen prediction and the best intra one */
    uint32_t residual_bits;             /* out */
} H264EncoderPicture;

/* The least quantizer used: below it a 16x16 block's DC no longer fits a baseline CAVLC level. */
#define H264_ENCODER_MIN_QP 12

/* Appends the picture as one slice behind a four-byte start code. */
void h264_encoder_picture(H264EncoderPicture *p, GByteArray *out);

/* Copies an NV12 picture of any even size into one of its coded size, the edges repeated. */
void h264_encoder_pad(uint8_t *dst, const uint8_t *src, unsigned width, unsigned height);

/*
 * Append a parameter set behind a four-byte start code; width x height is cropped out of the coded picture. reorder:
 * one picture may be coded ahead of another shown before it.
 */
void h264_encoder_sps(GByteArray *out, unsigned profile_idc, unsigned level_idc, unsigned width, unsigned height,
                      unsigned num_ref_frames, bool reorder);
void h264_encoder_pps(GByteArray *out, unsigned id);

/*
 * The quantizer for a stream whose driver leaves its rate to the block. share is what a picture may take in bits,
 * rate how many come in a second (over which a debt is paid back), bits what the last one took.
 */
typedef struct H264EncoderRate {
    uint32_t qp;
    int32_t debt;       /* bits spent over the rate */
} H264EncoderRate;
void h264_encoder_rate(H264EncoderRate *r, uint32_t share, unsigned rate, uint32_t bits, bool intra, unsigned least,
                       unsigned most);
#endif
