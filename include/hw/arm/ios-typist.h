/* The Mac's keys as taps on the guest's on-screen keyboard (hw/arm/ios-typist.c). */
#ifndef HW_ARM_IOS_TYPIST_H
#define HW_ARM_IOS_TYPIST_H

#include "qemu/timer.h"

typedef struct IosTap {
    int x, y;                   /* pixels of the upright 320x480 screen */
} IosTap;

typedef struct IosTypist {
    QEMUTimer *timer;
    void (*touch)(void *opaque, int x, int y, bool down);
    void *opaque;
    uint16_t pending[64];       /* characters still to type */
    unsigned head, tail;
    IosTap tap[4];              /* the current one's: at most two pages turned, shift and the key */
    int taps, next, phase, board, page, doubts;
} IosTypist;

void ios_typist_init(IosTypist *t, void (*touch)(void *opaque, int x, int y, bool down), void *opaque);
void ios_typist_type(IosTypist *t, uint16_t ch);
void ios_typist_stop(void);
/* The character a key types on a US keyboard, 0 for none (Q_KEY_CODE_*). */
uint16_t ios_typist_char(int qcode, bool shift);

#endif
