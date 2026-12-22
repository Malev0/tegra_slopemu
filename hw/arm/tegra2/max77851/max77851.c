/*
 * Maxim MAX77851 PMIC (Switch 2, I2C address 0x3c on the BPMP-owned bus):
 * power button, power-off and restart. Its RTC half is max77851_rtc.c.
 *
 * Register and bit names are those of NVIDIA's Linux driver
 * (include/linux/mfd/max77851.h in nvidia-oot). What the firmware does with
 * them was read from its pcv, hid and omm modules (23.0.1):
 *   - EN0 is the power button and reads 0 in EN_STAT while pressed. pcv reports
 *     the inverted bit as "pressed", and takes a falling EN0 edge as the wake
 *     reason.
 *   - pcv unmasks TOP_INT0.EN and EN_INT.EN0_FL/EN0_RH, waits for a level
 *     interrupt, then reads both registers. EN_INT is cleared by reading it
 *     (Linux: "read clear"); TOP_INT0 is only a summary of the unmasked bits.
 *   - Power-off and restart both write FPS_SW.OFF. FPS_RSTRT_CFG1.SW_OFF makes
 *     the difference: set for a restart.
 *
 * Not known: the chip's reset values (all registers start at 0 except EN_STAT)
 * and what EN1 is wired to. pcv reports an EN1 of 0 as external power present,
 * so it stays 0. The RTC does not drive TOP_INT0.RTC. Everything else is plain
 * register storage.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "sysemu/runstate.h"

#define TYPE_MAX77851 "max77851"
OBJECT_DECLARE_SIMPLE_TYPE(Max77851State, MAX77851)

#define REG_TOP_INT0        0x03
#define REG_TOP_MSK0        0x05
#define REG_EN_INT          0x1b
#define REG_EN_MSK          0x1c
#define REG_EN_STAT         0x1d
#define REG_EN0_CFG1        0x1f
#define REG_FPS_SW          0x63
#define REG_FPS_SRC_CFG1    0x65
#define REG_FPS_RSTRT_CFG1  0x6b

#define TOP_INT0_EN         BIT(1)

#define EN_INT_EN0_FL       BIT(0)
#define EN_INT_EN0_RH       BIT(1)
#define EN_INT_EN0_1SEC     BIT(2)

#define EN_STAT_EN0         BIT(0)

#define EN0_CFG1_MR         0x07
#define EN0_CFG1_MR_EN      BIT(3)

#define FPS_SW_COLD_RST     BIT(4)
#define FPS_SW_OFF          BIT(5)

/* FPS_SRC_CFG1 and FPS_RSTRT_CFG1 have one bit for each cause of a power-down. */
#define FPS_CAUSE_EN0_MR    BIT(2)
#define FPS_CAUSE_COLD_RST  BIT(4)
#define FPS_CAUSE_SW_OFF    BIT(5)

/*
 * A press lasts at least this long after the guest has seen it. omm ignores
 * presses under 30 ms, and a slow guest could miss a short one entirely.
 */
#define PRESS_MIN_NS        (100 * SCALE_MS)
/* A release does not wait longer than this for the guest to look. */
#define PRESS_UNSEEN_NS     (1000 * SCALE_MS)

/*
 * Seconds until a held EN0 forces a power-down (manual reset), by EN0_CFG1.MR.
 * Assumed to be the MAX77620's table; pcv selects the last entry.
 */
static const uint8_t manual_reset_s[] = { 2, 3, 4, 5, 6, 8, 10, 12 };

struct Max77851State {
    I2CSlave parent_obj;

    int32_t addr;
    uint8_t regs[0x100];
    qemu_irq irq;

    /* Release the button as soon as the minimum duration allows. */
    bool releasing;
    uint32_t click_ms;
    int64_t pressed_ns;
    int64_t seen_ns;        /* when the guest saw this press, -1 before that */
    QEMUTimer *release_timer;
    QEMUTimer *second_timer;
    QEMUTimer *manual_reset_timer;
};

static bool max77851_pressed(Max77851State *s)
{
    return !(s->regs[REG_EN_STAT] & EN_STAT_EN0);
}

static void max77851_update_irq(Max77851State *s)
{
    s->regs[REG_TOP_INT0] =
        (s->regs[REG_EN_INT] & ~s->regs[REG_EN_MSK]) ? TOP_INT0_EN : 0;
    qemu_set_irq(s->irq, !!(s->regs[REG_TOP_INT0] & ~s->regs[REG_TOP_MSK0]));
}

static void max77851_en_event(Max77851State *s, uint8_t bits)
{
    s->regs[REG_EN_INT] |= bits;
    max77851_update_irq(s);
}

static void max77851_power_down(Max77851State *s, uint8_t cause)
{
    if (s->regs[REG_FPS_RSTRT_CFG1] & cause) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    } else {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
}

static void max77851_press(Max77851State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint8_t cfg = s->regs[REG_EN0_CFG1];

    if (max77851_pressed(s)) {
        return;
    }
    s->pressed_ns = now;
    s->seen_ns = -1;
    timer_mod(s->second_timer, now + NANOSECONDS_PER_SECOND);
    if (cfg & EN0_CFG1_MR_EN) {
        timer_mod(s->manual_reset_timer,
                  now + manual_reset_s[cfg & EN0_CFG1_MR] * NANOSECONDS_PER_SECOND);
    }
    s->regs[REG_EN_STAT] &= ~EN_STAT_EN0;
    max77851_en_event(s, EN_INT_EN0_FL);
}

static void max77851_try_release(void *opaque)
{
    Max77851State *s = opaque;
    int64_t click_ns = s->click_ms * (int64_t)SCALE_MS;
    int64_t release_ns;

    if (!max77851_pressed(s) || !s->releasing) {
        return;
    }
    if (s->seen_ns >= 0) {
        release_ns = s->seen_ns + MAX(click_ns, PRESS_MIN_NS);
    } else {
        release_ns = s->pressed_ns + MAX(click_ns, PRESS_UNSEEN_NS);
    }
    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < release_ns) {
        timer_mod(s->release_timer, release_ns);
        return;
    }
    timer_del(s->release_timer);
    timer_del(s->second_timer);
    timer_del(s->manual_reset_timer);
    s->regs[REG_EN_STAT] |= EN_STAT_EN0;
    max77851_en_event(s, EN_INT_EN0_RH);
}

static void max77851_set_power(Max77851State *s, bool pressed)
{
    s->click_ms = 0;
    s->releasing = !pressed;
    if (pressed) {
        timer_del(s->release_timer);
        max77851_press(s);
    } else {
        max77851_try_release(s);
    }
}

static void max77851_held_second(void *opaque)
{
    max77851_en_event(opaque, EN_INT_EN0_1SEC);
}

static void max77851_manual_reset(void *opaque)
{
    Max77851State *s = opaque;

    if (s->regs[REG_FPS_SRC_CFG1] & FPS_CAUSE_EN0_MR) {
        max77851_power_down(s, FPS_CAUSE_EN0_MR);
    }
}

static void max77851_write_reg(Max77851State *s, uint8_t reg, uint8_t value)
{
    switch (reg) {
    case REG_TOP_INT0:
    case REG_EN_INT:
    case REG_EN_STAT:
        /* Read-only. */
        return;
    case REG_FPS_SW:
        /* Commands; not kept, so that a read-modify-write does not repeat one. */
        if (value & FPS_SW_OFF) {
            max77851_power_down(s, FPS_CAUSE_SW_OFF);
        } else if (value & FPS_SW_COLD_RST) {
            max77851_power_down(s, FPS_CAUSE_COLD_RST);
        } else if (value) {
            qemu_log_mask(LOG_UNIMP, "max77851: FPS_SW command 0x%02x\n", value);
        }
        return;
    }
    s->regs[reg] = value;
    if (reg == REG_TOP_MSK0 || reg == REG_EN_MSK) {
        max77851_update_irq(s);
    }
}

static uint8_t max77851_read_reg(Max77851State *s, uint8_t reg)
{
    uint8_t value = s->regs[reg];

    if (reg == REG_EN_INT) {
        s->regs[reg] = 0;
        max77851_update_irq(s);
    } else if (reg == REG_EN_STAT && max77851_pressed(s) && s->seen_ns < 0 &&
               !(s->regs[REG_EN_INT] & EN_INT_EN0_FL)) {
        /* The guest took the interrupt and now looks at the button. */
        s->seen_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        max77851_try_release(s);
    }
    return value;
}

static int max77851_send(I2CSlave *i2c, uint8_t data)
{
    Max77851State *s = MAX77851(i2c);

    if (s->addr < 0) {
        s->addr = data;
    } else {
        max77851_write_reg(s, s->addr, data);
        s->addr = (s->addr + 1) & 0xff;
    }
    return 0;
}

static uint8_t max77851_recv(I2CSlave *i2c)
{
    Max77851State *s = MAX77851(i2c);
    uint8_t value;

    if (s->addr < 0) {
        s->addr = 0;
    }
    value = max77851_read_reg(s, s->addr);
    s->addr = (s->addr + 1) & 0xff;
    return value;
}

static int max77851_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        MAX77851(i2c)->addr = -1;
    }
    return 0;
}

/* The "power" input: 1 while pressed, whatever the level of EN0 is. */
static void max77851_power_input(void *opaque, int n, int level)
{
    max77851_set_power(opaque, level);
}

static bool max77851_get_power(Object *obj, Error **errp)
{
    return max77851_pressed(MAX77851(obj));
}

static void max77851_set_power_prop(Object *obj, bool value, Error **errp)
{
    max77851_set_power(MAX77851(obj), value);
}

static void max77851_set_click(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    Max77851State *s = MAX77851(obj);
    uint32_t ms;

    if (!visit_type_uint32(v, name, &ms, errp)) {
        return;
    }
    max77851_press(s);
    s->click_ms = ms;
    s->releasing = true;
    max77851_try_release(s);
}

static void max77851_reset(DeviceState *dev)
{
    Max77851State *s = MAX77851(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[REG_EN_STAT] = EN_STAT_EN0;
    s->addr = -1;
    s->releasing = false;
    s->click_ms = 0;
    s->seen_ns = -1;
    timer_del(s->release_timer);
    timer_del(s->second_timer);
    timer_del(s->manual_reset_timer);
    max77851_update_irq(s);
}

static void max77851_init(Object *obj)
{
    Max77851State *s = MAX77851(obj);

    s->addr = -1;
    s->seen_ns = -1;
    s->regs[REG_EN_STAT] = EN_STAT_EN0;
    s->release_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, max77851_try_release, s);
    s->second_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, max77851_held_second, s);
    s->manual_reset_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, max77851_manual_reset, s);
    qdev_init_gpio_in_named(DEVICE(obj), max77851_power_input, "power", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->irq, "irq", 1);
}

static void max77851_finalize(Object *obj)
{
    Max77851State *s = MAX77851(obj);

    timer_free(s->release_timer);
    timer_free(s->second_timer);
    timer_free(s->manual_reset_timer);
}

static int max77851_post_load(void *opaque, int version_id)
{
    Max77851State *s = opaque;

    if (version_id < 3) {
        /*
         * The register bank had EN_STAT = 0, a pressed button. Release it, with
         * the edge, so that the guest notices.
         */
        s->regs[REG_EN_STAT] |= EN_STAT_EN0;
        s->regs[REG_EN_INT] |= EN_INT_EN0_RH;
    }
    max77851_update_irq(s);
    /* Whatever held the button on the host is gone. */
    s->releasing = true;
    max77851_try_release(s);
    return 0;
}

/*
 * Versions 1 and 2 are dummyi2c's, which used to stand in for this device. The
 * name must stay: sections of I2C devices are matched by name and order of
 * creation, so another name would also shift the dummyi2c devices after it.
 */
static const VMStateDescription vmstate_max77851 = {
    .name = "dummyi2c",
    .version_id = 3,
    .minimum_version_id = 1,
    .post_load = max77851_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Max77851State),
        VMSTATE_INT32(addr, Max77851State),
        VMSTATE_UNUSED(8),          /* register size and count */
        VMSTATE_UINT8_ARRAY(regs, Max77851State, 0x100),
        VMSTATE_UNUSED(0x100),      /* the rest of a 0x200-byte bank */
        VMSTATE_BOOL_V(releasing, Max77851State, 3),
        VMSTATE_UINT32_V(click_ms, Max77851State, 3),
        VMSTATE_INT64_V(pressed_ns, Max77851State, 3),
        VMSTATE_INT64_V(seen_ns, Max77851State, 3),
        VMSTATE_TIMER_PTR_V(release_timer, Max77851State, 3),
        VMSTATE_TIMER_PTR_V(second_timer, Max77851State, 3),
        VMSTATE_TIMER_PTR_V(manual_reset_timer, Max77851State, 3),
        VMSTATE_END_OF_LIST()
    }
};

static void max77851_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->reset = max77851_reset;
    dc->vmsd = &vmstate_max77851;
    sc->send = max77851_send;
    sc->recv = max77851_recv;
    sc->event = max77851_event;

    object_class_property_add_bool(klass, "power", max77851_get_power,
                                   max77851_set_power_prop);
    object_class_property_set_description(klass, "power",
        "The power button, true while pressed");
    object_class_property_add(klass, "power-click", "uint32", NULL,
                              max77851_set_click, NULL, NULL);
    object_class_property_set_description(klass, "power-click",
        "Write: press the power button for this many milliseconds");
}

static const TypeInfo max77851_info = {
    .name              = TYPE_MAX77851,
    .parent            = TYPE_I2C_SLAVE,
    .instance_size     = sizeof(Max77851State),
    .instance_init     = max77851_init,
    .instance_finalize = max77851_finalize,
    .class_init        = max77851_class_init,
};

static void max77851_register_types(void)
{
    type_register_static(&max77851_info);
}

type_init(max77851_register_types)
