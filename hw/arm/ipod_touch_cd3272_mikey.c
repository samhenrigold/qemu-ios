#include "hw/arm/ipod_touch_cd3272_mikey.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "trace.h"
#include "hw/trace-printf.h"

/*
 * "Mikey", the headset controller: what is in the headphone jack, and the microphone's bias and button on its fourth
 * ring. AppleCD3272Mikey (the iPod touch 2G, 7E18 c057b000) and AppleCD3282Mikey (the 3G, 7E18 c04dd000) turn the
 * detection on with the mode register's bit 7 once something is plugged in (the CD3272's jack switch is a PMU input,
 * the CD3282's its own), wait for the event that it is over and read from the status whether the plug has a
 * microphone. Without one, neither iPod has an audio input ("input available" 0, and Voice Memos asks for one).
 * Only what they read of a headset with one button is here: no button presses, no accessory tones, nothing of the
 * adaptive current source.
 */
typedef struct MikeyChip {
    uint8_t mode_reg, mask_reg, status_reg, pending_reg; /* a set mask bit silences its event */
    uint8_t mic, present;                           /* status bits: a microphone, anything at all */
    uint8_t detected, jack;                         /* event bits; jack: something went in or out */
} MikeyChip;
#define MIKEY_MODE_DETECT 0x80

static const MikeyChip cd3272 = {
    .mode_reg = 0, .mask_reg = 3, .status_reg = 4, .pending_reg = 6, .mic = 0x04, .detected = 0x10,
};
static const MikeyChip cd3282 = {
    .mode_reg = 0, .mask_reg = 9, .status_reg = 0xc, .pending_reg = 0xe,
    .mic = 0x02, .present = 0x08, .detected = 0x10, .jack = 0x03,
};

static const MikeyChip *mikey_chip(CD3272MikeyState *s)
{
    return s->is_cd3282 ? &cd3282 : &cd3272;
}

/* -trace cd3272_mikey_log logs every register read; it was unconditional. */
static bool mikey_trace(void)
{
    return trace_event_get_state_backends(TRACE_CD3272_MIKEY_LOG);
}

static void mikey_update(CD3272MikeyState *s)
{
    const MikeyChip *c = mikey_chip(s);

    /* bounded: a register of the chip's table */
    qemu_set_irq(s->interrupt, !(s->regs[c->pending_reg] & ~s->regs[c->mask_reg]));
}

static bool mikey_get_headset(Object *obj, Error **errp)
{
    return CD3272MIKEY(obj)->headset;
}

static void mikey_set_headset(Object *obj, bool headset, Error **errp)
{
    CD3272MikeyState *s = CD3272MIKEY(obj);

    if (s->headset == headset) {
        return;
    }
    s->headset = headset;
    /* bounded: a register of the chip's table */
    s->regs[mikey_chip(s)->pending_reg] = mikey_chip(s)->jack;
    mikey_update(s);
    s->codec->headphones = headset;
    qemu_set_irq(s->jack, headset);
}

void cd3272_mikey_connect(DeviceState *mikey, DeviceState *pmu, int interrupt, int jack, DeviceState *codec)
{
    CD3272MikeyState *s = CD3272MIKEY(mikey);

    s->interrupt = qdev_get_gpio_in_named(pmu, "gpio", interrupt);
    s->codec = CS42L58(codec);
    s->jack = jack >= 0 ? qdev_get_gpio_in_named(pmu, "gpio", jack) : NULL;
    mikey_update(s);
    object_property_add_alias(qdev_get_machine(), "headset", OBJECT(mikey), "headset");
}

static int cd3272_mikey_event(I2CSlave *i2c, enum i2c_event event)
{
    CD3272MikeyState *s = CD3272MIKEY(i2c);

    if (event == I2C_START_SEND) {
        s->addressing = true;
    }
    return 0;
}

static uint8_t cd3272_mikey_recv(I2CSlave *i2c)
{
    CD3272MikeyState *s = CD3272MIKEY(i2c);
    const MikeyChip *c = mikey_chip(s);
    uint8_t reg = s->cmd++ % sizeof(s->regs), value = s->regs[reg];

    if (reg == c->status_reg) {
        value = s->headset ? c->mic | c->present : 0;
    } else if (reg == c->pending_reg) {
        s->regs[reg] = 0;
        mikey_update(s);
    }
    if (mikey_trace()) {
        TRACE_PRINTF(trace_cd3272_mikey_log, "R %d -> %02x\n", reg, value);
    }
    return value;
}

static int cd3272_mikey_send(I2CSlave *i2c, uint8_t data)
{
    CD3272MikeyState *s = CD3272MIKEY(i2c);

    if (s->addressing) {
        s->addressing = false;
        s->cmd = data;
        return 0;
    }
    const MikeyChip *c = mikey_chip(s);
    uint8_t reg = s->cmd++ % sizeof(s->regs);

    if (mikey_trace()) {
        TRACE_PRINTF(trace_cd3272_mikey_log, "W %d <- %02x\n", reg, data);
    }
    s->regs[reg] = data;
    if (reg == c->mode_reg && (data & MIKEY_MODE_DETECT) && s->headset) {
        /* bounded: a register of the chip's table */
        s->regs[c->pending_reg] |= c->detected;
    }
    mikey_update(s);
    return 0;
}

static void cd3272_mikey_init(Object *obj)
{
    object_property_add_bool(obj, "headset", mikey_get_headset, mikey_set_headset);
}

static int cd3272_mikey_post_load(void *opaque, int version_id)
{
    CD3272MikeyState *s = opaque;

    if (s->codec) {
        s->codec->headphones = s->headset;
    }
    return 0;
}

static const VMStateDescription vmstate_cd3272mikey = {
    .name = "cd3272mikey",
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = cd3272_mikey_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(i2c, CD3272MikeyState),
        VMSTATE_UINT32(cmd, CD3272MikeyState),
        VMSTATE_BOOL_V(headset, CD3272MikeyState, 2),
        VMSTATE_UINT8_ARRAY_V(regs, CD3272MikeyState, 16, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property cd3272_mikey_properties[] = {
    DEFINE_PROP_BOOL("cd3282", CD3272MikeyState, is_cd3282, false),
};

static void cd3272_mikey_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_props(dc, cd3272_mikey_properties);

    dc->vmsd = &vmstate_cd3272mikey;
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = cd3272_mikey_event;
    k->recv = cd3272_mikey_recv;
    k->send = cd3272_mikey_send;
}

static const TypeInfo cd3272_mikey_info = {
    .name          = TYPE_CD3272MIKEY,
    .parent        = TYPE_I2C_SLAVE,
    .instance_init = cd3272_mikey_init,
    .instance_size = sizeof(CD3272MikeyState),
    .class_init    = cd3272_mikey_class_init,
};

static void cd3272_mikey_register_types(void)
{
    type_register_static(&cd3272_mikey_info);
}

type_init(cd3272_mikey_register_types)
