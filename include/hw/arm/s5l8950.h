/*
 * Devices of Apple's S5L8940 and S5L8950 (A5, A6) boards.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_S5L8950_H
#define HW_ARM_S5L8950_H

#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"

/* A5/A6 use the PA Semi command-FIFO I2C block, rather than A4's block.
 * Register/command definitions are cross-checked against Linux's
 * drivers/i2c/busses/i2c-pasemi-core.c and the original N42 driver traffic. */
typedef struct A6I2C {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    I2CBus *bus;
    qemu_irq irq;
    uint32_t status, imask, ctl, timing;
    uint8_t rx[256];
    unsigned count, pos;
    bool nack;
} A6I2C;

/* The D1972 PMU (hw/arm/s5l8950_i2c.c), as the machine drives it. */
void a6_pmu_button(DeviceState *dev, bool hold);
bool a6_pmu_take_suspend(DeviceState *dev);
void a6_pmu_cancel_resume(DeviceState *dev);
void a6_pmu_reassert(DeviceState *dev);
bool dialog_rtc_alarm_due(QEMUTimer *timer, const uint8_t *alarm, uint32_t now);

/* The guest's PMU cut the power: ends the emulator, confirmed (s5l8950_guest_shutdown_confirmed). */
void s5l8950_guest_shutdown(void);

/* The A5's PMU, a Dialog D1881 (hw/arm/s5l8940_d1881.c), on i2c0 at 0x74. gpio-out 0 is its
 * interrupt, 1 while an event is pending; gpio-in "button" 0 and 1 are Home and Hold. */
#define TYPE_S5L8940_D1881 "s5l8940.d1881"

#endif /* HW_ARM_S5L8950_H */
