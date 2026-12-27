#ifndef HW_CD3272_MIKEY_H
#define HW_CD3272_MIKEY_H

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "hw/core/irq.h"
#include "time.h"

#include "hw/arm/ipod_touch_cs42l58.h"

#define TYPE_CD3272MIKEY                 "cd3272mikey"
OBJECT_DECLARE_SIMPLE_TYPE(CD3272MikeyState, CD3272MIKEY)

typedef struct CD3272MikeyState {
	I2CSlave i2c;
	uint32_t cmd;
	bool addressing;
	bool headset;
	bool is_cd3282;       /* the CD3282's registers ("cd3282") */
	uint8_t regs[16];
	qemu_irq interrupt;   /* active low */
	qemu_irq jack;        /* something is in it */
	CS42L58State *codec;  /* which plays into it then */
} CD3272MikeyState;

/* Wires the chip's interrupt and the jack's switch (-1: none) to these inputs of the PMU, and gives the machine its
 * "headset": one with a one-button microphone is in the jack, where the codec then plays. */
void cd3272_mikey_connect(DeviceState *mikey, DeviceState *pmu, int interrupt, int jack, DeviceState *codec);

#endif