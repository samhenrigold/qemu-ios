/*
 * VXD MPEG-4 Part 2 (Simple and Advanced Simple Profile): decode the guest's pictures on the host.
 *
 * AppleVXD375Framework parses every header on the CPU and gives the decoder the macroblock data alone, a video
 * packet to a render, with what the headers said in registers. The host decoder wants the headers back, so each is
 * written again in front of its data: the VOL and VOP for a picture's first packet, a resync marker for the others.
 * A header's length is made to end where the data starts within its first byte (sr_bit), so the data keeps its byte
 * alignment, which its stuffing and the next marker depend on.
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "s5l8920_vxd_mpeg4.h"

#ifdef IT_HAVE_AVCODEC
#include <libavcodec/avcodec.h>

/* The registers, matched against the headers of movies whose settings were known. */
#define SPS0_WIDTH_MBS(r)    (((r) & 0x7f) + 1)
#define PPS0_FLAGS(r)        ((r) & 0x1ff)
#define   PPS0_PROGRESSIVE   0xa0       /* and no data partitioning */
#define PICSH0_TYPE(r)       (((r) >> 16) & 3)
#define PICSH0_DC_THR(r)     (((r) >> 18) & 7)
#define PICSH0_FCODE(r)      (((r) >> 21) & 7)
#define PICSH0_BCODE(r)      (((r) >> 24) & 7)
#define SLICE0_MB_X(r)       ((r) & 0x7f)
#define SLICE0_MB_Y(r)       (((r) >> 7) & 0x7f)
#define SLICE0_QUANT(r)      (((r) >> 14) & 0x1f)
#define VOL_QPEL(r)          ((r) & 1)
#define VOL_MPEG_QUANT(r)    (((r) >> 2) & 1)
#define PICTURE_ROUNDING(r)  (((r) >> 2) & 1)

enum { I_VOP, P_VOP, B_VOP };

/*
 * The time a P picture takes: a B picture's share of it, trb of trd, is then exact for any trd to 12.
 * FFmpeg keeps the distances in 16 bits, so at 65535 ticks a second a header can say more whole seconds, a bit each,
 * and take them back with as many ticks: what pads it to end at sr_bit.
 */
#define P_TICKS              27720
#define TICKS_A_SECOND       65535
#define TIME_BITS            16
#define PICTURE_BYTES        (4u << 20)

struct VXDMPEG4 {
    AVCodecContext *codec;
    AVFrame *frame;
    GByteArray *picture;     /* the headers and data so far of the picture being sent */
    unsigned bit;            /* bits used in its last byte, 0 when it's full */
    bool started;            /* an I picture has been decoded */
    uint16_t time;           /* the last I or P picture's */
    uint16_t seconds, last_seconds;   /* whole ones, up to that picture and to the one before it */
};

static void put(VXDMPEG4 *m, unsigned n, unsigned v)
{
    while (n--) {
        if (!m->bit) {
            g_byte_array_append(m->picture, (const uint8_t[]) { 0 }, 1);
        }
        m->picture->data[m->picture->len - 1] |= ((v >> n) & 1) << (7 - m->bit);
        m->bit = (m->bit + 1) % 8;
    }
}

static void put_time(VXDMPEG4 *m, unsigned seconds, uint16_t ticks)
{
    while (seconds--) {
        put(m, 1, 1);
    }
    put(m, 2, 1);            /* modulo_time_base's end, marker */
    put(m, TIME_BITS, ticks);
    put(m, 1, 1);            /* marker */
}

static void put_vol(VXDMPEG4 *m, const VXDPacket *p)
{
    put(m, 32, 0x120);
    put(m, 1, 0);            /* random_accessible_vol */
    put(m, 8, 17);           /* Advanced Simple */
    put(m, 1, 1);            /* is_object_layer_identifier: version 5 has the quarter_sample bit */
    put(m, 4, 5);
    put(m, 3, 1);
    put(m, 4, 1);            /* square pixels */
    put(m, 1, 1);            /* vol_control_parameters: 4:2:0, low_delay (pictures out in decode order), no vbv */
    put(m, 2, 1);
    put(m, 1, 1);
    put(m, 1, 0);
    put(m, 2, 0);            /* rectangular */
    put(m, 1, 1);
    put(m, 16, TICKS_A_SECOND);
    put(m, 1, 1);
    put(m, 1, 0);            /* fixed_vop_rate */
    put(m, 1, 1);
    put(m, 13, p->width);
    put(m, 1, 1);
    put(m, 13, p->height);
    put(m, 1, 1);
    put(m, 1, 0);            /* interlaced */
    put(m, 1, 1);            /* obmc_disable */
    put(m, 2, 0);            /* sprite_enable */
    put(m, 1, 0);            /* not_8_bit */
    put(m, 1, VOL_MPEG_QUANT(p->vol));
    if (VOL_MPEG_QUANT(p->vol)) {
        put(m, 2, 0);        /* shortcut: the default matrices; a movie with its own needs the render's */
    }
    put(m, 1, VOL_QPEL(p->vol));
    put(m, 1, 1);            /* complexity_estimation_disable */
    put(m, 1, 0);            /* resync_marker_disable */
    put(m, 1, 0);            /* data_partitioned */
    put(m, 2, 0);            /* newpred_enable, reduced_resolution_vop_enable */
    put(m, 1, 0);            /* scalability */
    put(m, 1, 0);            /* stuffing to the byte: a 0, then 1s */
    while (m->bit) {
        put(m, 1, 1);
    }
}

VXDMPEG4 *vxd_mpeg4_new(void)
{
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MPEG4);
    VXDMPEG4 *m = g_new0(VXDMPEG4, 1);

    m->picture = g_byte_array_new();
    m->frame = av_frame_alloc();
    m->codec = codec ? avcodec_alloc_context3(codec) : NULL;
    if (m->codec) {
        m->codec->thread_count = 1;
        m->codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
        if (avcodec_open2(m->codec, codec, NULL) < 0) {
            avcodec_free_context(&m->codec);
        }
    }
    return m;
}

void vxd_mpeg4_free(VXDMPEG4 *m)
{
    if (m) {
        avcodec_free_context(&m->codec);
        av_frame_free(&m->frame);
        g_byte_array_unref(m->picture);
        g_free(m);
    }
}

/* The VOP header, `bits` past its start code but for the padding. */
static void put_vop(VXDMPEG4 *m, const VXDPacket *p, unsigned type, unsigned bits)
{
    unsigned pad = (p->sr_bit + 8 - bits % 8) % 8;
    uint16_t seconds = (type == B_VOP ? m->last_seconds : m->seconds) + pad, time;

    if (type == B_VOP) {
        time = m->time - P_TICKS + P_TICKS * p->trb / p->trd;
    } else {
        time = m->time += P_TICKS;
        m->last_seconds = m->seconds;
        m->seconds = seconds;
    }
    put(m, 32, 0x1b6);
    put(m, 2, type);
    put_time(m, pad, time + seconds);
    put(m, 1, 1);            /* vop_coded */
    if (type == P_VOP) {
        put(m, 1, PICTURE_ROUNDING(p->picture));
    }
    put(m, 3, PICSH0_DC_THR(p->picsh0));
    put(m, 5, SLICE0_QUANT(p->slice0));
}

int vxd_mpeg4_decode(VXDMPEG4 *m, const VXDPacket *p, VXDPicture *pic)
{
    unsigned type = PICSH0_TYPE(p->picsh0), fcode = PICSH0_FCODE(p->picsh0), bcode = PICSH0_BCODE(p->picsh0);
    unsigned mbs = SPS0_WIDTH_MBS(p->sps0) * ((p->height + 15) / 16);
    unsigned mb = SLICE0_MB_Y(p->slice0) * SPS0_WIDTH_MBS(p->sps0) + SLICE0_MB_X(p->slice0);
    unsigned fcodes = 3 * type;      /* their bits: none, forward, both */
    bool bad = !m->codec || !m->frame || type > B_VOP || (type && !fcode) || !SLICE0_QUANT(p->slice0) || !p->len ||
               p->sr_bit > 7 || PPS0_FLAGS(p->pps0) != PPS0_PROGRESSIVE || mb >= mbs ||
               SPS0_WIDTH_MBS(p->sps0) != (p->width + 15) / 16 ||
               (type == B_VOP && (!bcode || !p->trb || p->trb >= p->trd));

    if (bad || !mb) {
        g_byte_array_set_size(m->picture, 0);
        m->bit = 0;
    }
    if (bad) {
        return -1;
    }
    if (!mb) {
        if (type == I_VOP) {
            put_vol(m, p);
        }
        put_vop(m, p, type, 2 + 2 + TIME_BITS + 1 + 1 + (type == P_VOP) + 3 + 5 + fcodes);
    } else {
        unsigned number = 32 - clz32(mbs - 1);
        unsigned marker = type == I_VOP ? 17 : type == P_VOP ? 16 + fcode : 16 + MAX(MAX(fcode, bcode), 2);
        unsigned bits = marker + number + 5 + 1;
        if (!m->picture->len || m->picture->len + p->len > PICTURE_BYTES) {
            return -1;               /* its picture's start was refused */
        }
        put(m, marker, 1);
        put(m, number, mb);
        put(m, 5, SLICE0_QUANT(p->slice0));
        if (bits % 8 == p->sr_bit) {
            put(m, 1, 0);
            fcodes = 0;
        } else {                     /* header_extension_code: the VOP's again, its time not read */
            put(m, 1, 1);
            bits += 2 + TIME_BITS + 1 + 2 + 3 + fcodes;
            put_time(m, (p->sr_bit + 8 - bits % 8) % 8, 0);
            put(m, 2, type);
            put(m, 3, PICSH0_DC_THR(p->picsh0));
        }
    }
    if (fcodes) {
        put(m, 3, fcode);
    }
    if (fcodes > 3) {
        put(m, 3, bcode);
    }
    size_t skip = 0;
    if (p->sr_bit) {
        m->picture->data[m->picture->len - 1] |= p->data[0] & (0xff >> p->sr_bit);
        skip = 1;
    }
    m->bit = 0;
    g_byte_array_append(m->picture, p->data + skip, p->len - skip);
    if (!p->last) {
        return 0;
    }
    AVPacket *pkt = av_packet_alloc();
    int err = -1;
    if (pkt && (type == I_VOP || m->started) && av_new_packet(pkt, m->picture->len) == 0) {
        memcpy(pkt->data, m->picture->data, m->picture->len);
        err = avcodec_send_packet(m->codec, pkt);
    }
    av_packet_free(&pkt);
    g_byte_array_set_size(m->picture, 0);
    if (err < 0 || avcodec_receive_frame(m->codec, m->frame) < 0 || m->frame->format != AV_PIX_FMT_YUV420P) {
        return -1;
    }
    m->started = true;
    for (int i = 0; i < 3; i++) {
        pic->plane[i] = m->frame->data[i];
        pic->stride[i] = m->frame->linesize[i];
    }
    pic->width = m->frame->width;
    pic->height = m->frame->height;
    return 1;
}

#else

VXDMPEG4 *vxd_mpeg4_new(void) { return NULL; }
void vxd_mpeg4_free(VXDMPEG4 *m) { }
int vxd_mpeg4_decode(VXDMPEG4 *m, const VXDPacket *p, VXDPicture *pic) { return -1; }

#endif
