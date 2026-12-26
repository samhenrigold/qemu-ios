/*
 * The I2C controller of Apple's S5L8940 and S5L8950 (A5, A6): three ports at
 * 0x33200000, IRQs 18 to 20.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/arm/s5l8950.h"
#include "hw/core/irq.h"

static void a6_i2c_irq(A6I2C *s)
{
    uint32_t status = s->status | (s->pos < s->count ? 1u << 20 : 0);
    qemu_set_irq(s->irq, !!(status & s->imask));
}
static uint64_t a6_i2c_read(void *opaque, hwaddr off, unsigned size)
{
    A6I2C *s = opaque;
    switch (off) {
    case 4: {
        uint32_t data = s->pos < s->count ? s->rx[s->pos++] : 0x100;
        a6_i2c_irq(s);
        return data;
    }
    case 8:
        return (s->count - s->pos) << 16;
    case 0xc:
        return (s->count - s->pos) << 16;
    case 0x10:
        return s->timing;
    case 0x14:
        return s->status | (1u << 16) |
               (s->pos < s->count ? (1u << 19) | (1u << 20) : 0);
    case 0x18:
        return s->imask;
    case 0x1c:
        return s->ctl;
    case 0x28:
        return 4;
    default:
        return 0;
    }
}
static void a6_i2c_write(void *opaque, hwaddr off, uint64_t value,
                         unsigned size)
{
    A6I2C *s = opaque;
    switch (off) {
    case 0:
        if (value & 0x100) {
            s->nack =
                i2c_start_transfer(s->bus, (value & 0xff) >> 1, value & 1);
        } else if (value & 0x400) {
            s->pos = s->count = 0;
            if (!s->nack) {
                s->count = value & 0xff;
                for (unsigned i = 0; i < s->count; i++)
                    s->rx[i] = i2c_recv(s->bus);
            }
        } else if (!s->nack) {
            s->nack = i2c_send(s->bus, value & 0xff);
        }
        if (value & 0x200) {
            i2c_end_transfer(s->bus);
            s->status |= (1u << 27) | (s->nack ? 1u << 21 : 0);
        }
        break;
    case 0x10:
        s->timing = value;
        break;
    case 0x14:
        s->status &= ~value;
        break;
    case 0x18:
        s->imask = value;
        break;
    case 0x1c:
        s->ctl = value;
        if (value & 4) {
            s->pos = s->count = 0;
            s->nack = false;
        }
        break;
    }
    a6_i2c_irq(s);
}
static const MemoryRegionOps a6_i2c_ops = {
    .read = a6_i2c_read,
    .write = a6_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {.min_access_size = 4, .max_access_size = 4},
};

static void a6_i2c_init(Object *obj)
{
    A6I2C *s = (A6I2C *)obj;
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
    memory_region_init_io(&s->mmio, obj, &a6_i2c_ops, s, "a6.i2c", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}
static const TypeInfo a6_i2c_type = {
    .name = "a6.i2c",
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6I2C),
    .instance_init = a6_i2c_init,
};

static void a6_i2c_register_types(void)
{
    type_register_static(&a6_i2c_type);
}
type_init(a6_i2c_register_types)
