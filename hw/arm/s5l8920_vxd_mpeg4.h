/* VXD MPEG-4 Part 2 on the host (s5l8920_vxd_mpeg4.c). */
#ifndef HW_ARM_S5L8920_VXD_MPEG4_H
#define HW_ARM_S5L8920_VXD_MPEG4_H

#include "s5l8920_vxd_h264.h"

typedef struct VXDMPEG4 VXDMPEG4;

/* One video packet's macroblock data, and the registers that say what its headers did. */
typedef struct VXDPacket {
    const uint8_t *data;
    size_t len;
    unsigned sr_bit;         /* where the data starts in its first byte */
    unsigned width, height;
    uint32_t sps0, pps0, picsh0, slice0, vol, picture;
    uint32_t trb, trd;       /* a B picture's distance from the I or P picture before it, and those two's */
    bool last;               /* the picture's last packet */
} VXDPacket;

VXDMPEG4 *vxd_mpeg4_new(void);
void vxd_mpeg4_free(VXDMPEG4 *m);
/* 1: the picture is complete in *pic, valid until the next call; 0: not yet; -1: it can't be decoded. */
int vxd_mpeg4_decode(VXDMPEG4 *m, const VXDPacket *p, VXDPicture *pic);

#endif
