/*
 * Realtek ALC5658 (RT5658/RT5659 family) audio codec, I2C control interface.
 *
 * 16-bit register addresses and 16-bit values, both big-endian on the wire.
 * The chip identifies itself through VENDOR_ID (0xfe, 0x10ec) and DEVICE_ID
 * (0xff, 0x6311), as Linux's rt5659 driver checks; writing register 0 resets
 * the register file. Other registers hold what is written to them.
 *
 * Set T239_TRACE_CODEC=1 to log every register access.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define TYPE_RT5658 "rt5658"
OBJECT_DECLARE_SIMPLE_TYPE(RT5658State, RT5658)

#define RT5658_NUM_REGS   0x400
#define RT5658_RESET      0x0000
#define RT5658_VENDOR_ID  0x00fe
#define RT5658_DEVICE_ID  0x00ff

struct RT5658State {
    I2CSlave parent_obj;

    uint16_t regs[RT5658_NUM_REGS];
    uint16_t reg;       /* current register */
    uint8_t phase;      /* bytes received since START (send) */
    uint8_t rd_byte;    /* bytes returned since START (recv) */
    uint16_t wval;
    bool trace;
};

static void rt5658_reset_regs(RT5658State *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[RT5658_VENDOR_ID] = 0x10ec;
    s->regs[RT5658_DEVICE_ID] = 0x6311;
}

static int rt5658_send(I2CSlave *i2c, uint8_t data)
{
    RT5658State *s = RT5658(i2c);

    switch (s->phase++) {
    case 0:
        s->reg = data << 8;
        break;
    case 1:
        s->reg |= data;
        s->rd_byte = 0;
        break;
    default:
        if (!(s->phase & 1)) {
            s->wval = data << 8;
            break;
        }
        s->wval |= data;
        if (s->trace) {
            qemu_log("rt5658: write 0x%04x = 0x%04x\n", s->reg, s->wval);
        }
        if (s->reg == RT5658_RESET) {
            rt5658_reset_regs(s);
        } else if (s->reg < RT5658_NUM_REGS && s->reg != RT5658_VENDOR_ID &&
                   s->reg != RT5658_DEVICE_ID) {
            s->regs[s->reg] = s->wval;
        }
        s->reg++;
        break;
    }
    return 0;
}

static uint8_t rt5658_recv(I2CSlave *i2c)
{
    RT5658State *s = RT5658(i2c);
    uint16_t val = s->reg < RT5658_NUM_REGS ? s->regs[s->reg] : 0;
    uint8_t byte;

    if (!(s->rd_byte & 1)) {
        byte = val >> 8;
    } else {
        byte = val;
        if (s->trace) {
            qemu_log("rt5658: read  0x%04x = 0x%04x\n", s->reg, val);
        }
        s->reg++;
    }
    s->rd_byte++;
    return byte;
}

static int rt5658_event(I2CSlave *i2c, enum i2c_event event)
{
    RT5658State *s = RT5658(i2c);

    if (event == I2C_START_SEND || event == I2C_START_SEND_ASYNC) {
        s->phase = 0;
    } else if (event == I2C_START_RECV) {
        s->rd_byte = 0;
    }
    return 0;
}

static void rt5658_realize(DeviceState *dev, Error **errp)
{
    RT5658State *s = RT5658(dev);

    s->trace = getenv("T239_TRACE_CODEC") != NULL;
    rt5658_reset_regs(s);
}

static const VMStateDescription vmstate_rt5658 = {
    .name = "t239-rt5658",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, RT5658State),
        VMSTATE_UINT16_ARRAY(regs, RT5658State, RT5658_NUM_REGS),
        VMSTATE_UINT16(reg, RT5658State),
        VMSTATE_UINT8(phase, RT5658State),
        VMSTATE_UINT8(rd_byte, RT5658State),
        VMSTATE_UINT16(wval, RT5658State),
        VMSTATE_END_OF_LIST()
    }
};

static void rt5658_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->realize = rt5658_realize;
    dc->vmsd = &vmstate_rt5658;
    sc->send = rt5658_send;
    sc->recv = rt5658_recv;
    sc->event = rt5658_event;
}

static const TypeInfo rt5658_info = {
    .name          = TYPE_RT5658,
    .parent        = TYPE_I2C_SLAVE,
    .instance_size = sizeof(RT5658State),
    .class_init    = rt5658_class_init,
};

static void rt5658_register_types(void)
{
    type_register_static(&rt5658_info);
}

type_init(rt5658_register_types)
