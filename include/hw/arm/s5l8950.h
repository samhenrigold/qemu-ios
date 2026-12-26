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

#endif /* HW_ARM_S5L8950_H */
