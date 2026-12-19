/*
 * ROHM BH1730FVC ambient light sensor, polling mode.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"

#define TYPE_BH1730 "bh1730fvc"
OBJECT_DECLARE_SIMPLE_TYPE(BH1730State, BH1730)

struct BH1730State {
    I2CSlave parent_obj;
    uint8_t reg[32];
    uint8_t ptr;
    bool command;
    int64_t ready_ns;
};

enum {
    CONTROL = 0, TIMING = 1, GAIN = 7, ID = 0x12, DATA = 0x14,
    POWER = 1, ADC_EN = 2, ONE_TIME = 8, ADC_VALID = 16,
};

static void bh_reset(DeviceState *dev)
{
    BH1730State *s = BH1730(dev);

    memset(s->reg, 0, sizeof(s->reg));
    s->reg[TIMING] = 0xda;
    s->reg[ID] = 0x70;
    s->ptr = 0;
    s->command = true;
    s->ready_ns = 0;
}

static void bh_start(BH1730State *s)
{
    s->reg[CONTROL] &= ~ADC_VALID;
    s->ready_ns = 0;
    if ((s->reg[CONTROL] & (POWER | ADC_EN)) == (POWER | ADC_EN) &&
        s->reg[TIMING]) {
        s->ready_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (256 - s->reg[TIMING]) * 2800000LL;
    }
}

static int bh_send(I2CSlave *dev, uint8_t data)
{
    BH1730State *s = BH1730(dev);

    if (s->command) {
        s->command = false;
        if (data == 0xe4) {
            bh_reset(DEVICE(dev));
        } else {
            s->ptr = data & 31;
        }
    } else {
        if (s->ptr <= GAIN) {
            s->reg[s->ptr] = s->ptr == CONTROL ? data & 15 : data;
            if (s->ptr == CONTROL || s->ptr == TIMING || s->ptr == GAIN) {
                bh_start(s);
            }
        }
        s->ptr = (s->ptr + 1) & 31;
    }
    return 0;
}

static uint8_t bh_recv(I2CSlave *dev)
{
    BH1730State *s = BH1730(dev);
    uint8_t addr = s->ptr;

    if (s->ready_ns && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->ready_ns) {
        static const unsigned gain[] = { 1, 2, 64, 128 };
        /* Fixed ambient lighting. Scale both channels with gain and exposure. */
        unsigned scale = (256 - s->reg[TIMING]) * gain[s->reg[GAIN] & 3];
        unsigned clear = MIN(65535u, 12 * scale);
        unsigned ir = MIN(65535u, 2 * scale);

        s->reg[DATA] = clear;
        s->reg[DATA + 1] = clear >> 8;
        s->reg[DATA + 2] = ir;
        s->reg[DATA + 3] = ir >> 8;
        s->reg[CONTROL] |= ADC_VALID;
        if (s->reg[CONTROL] & ONE_TIME) {
            s->reg[CONTROL] &= ~ADC_EN;
        }
        s->ready_ns = 0;
    }
    s->ptr = (addr + 1) & 31;
    return s->reg[addr];
}

static int bh_event(I2CSlave *dev, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        BH1730(dev)->command = true;
    }
    return 0;
}

static const VMStateDescription vmstate_bh = {
    .name = TYPE_BH1730,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, BH1730State),
        VMSTATE_UINT8_ARRAY(reg, BH1730State, 32),
        VMSTATE_UINT8(ptr, BH1730State),
        VMSTATE_BOOL(command, BH1730State),
        VMSTATE_INT64(ready_ns, BH1730State),
        VMSTATE_END_OF_LIST()
    }
};

static void bh_class_init(ObjectClass *klass, void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    sc->send = bh_send;
    sc->recv = bh_recv;
    sc->event = bh_event;
    dc->reset = bh_reset;
    dc->vmsd = &vmstate_bh;
}

static const TypeInfo bh_info = {
    .name = TYPE_BH1730,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(BH1730State),
    .class_init = bh_class_init,
};

static void bh_register_types(void)
{
    type_register_static(&bh_info);
}

type_init(bh_register_types)
