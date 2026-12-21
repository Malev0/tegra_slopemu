/*
 * NVIDIA T239 (Switch 2) GPIO controller, Tegra186-style.
 *
 * Two register regions, as in the device tree:
 *   0: security/routing ("scr") registers, kept as plain storage;
 *   1: the GPIO registers. Port p is at p * 0x200, pin n of a port at
 *      n * 0x20 with
 *        0x00 ENABLE_CONFIG (bit0 enable, bit1 output, bits 3:2 trigger
 *             type 1 level / 2 single edge / 3 both edges, bit4 trigger
 *             level high or rising edge, bit6 interrupt enable)
 *        0x04 DEBOUNCE_THRESHOLD
 *        0x08 INPUT
 *        0x0c OUTPUT_CONTROL (bit0 floated)
 *        0x10 OUTPUT_VALUE
 *        0x14 INTERRUPT_CLEAR (write 1)
 *      and the port's interrupt status (one bit per pin) at 0x100 + 4.
 *
 * The layout matches what the Switch 2 firmware's Bus programs (pad n is
 * port n / 8, pin n % 8). Each pin is a qdev GPIO input that other models
 * drive; pins default to high (pulled up). All pending interrupts are ORed
 * onto one output line.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "t239_gpio.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239GpioState, T239_GPIO)

#define T239_GPIO_MAX_PINS   256
#define PINS_PER_PORT        8
#define PORT_STRIDE          0x200
#define PIN_STRIDE           0x20

#define REG_ENABLE_CONFIG    0x00
#define REG_DEBOUNCE         0x04
#define REG_INPUT            0x08
#define REG_OUTPUT_CONTROL   0x0c
#define REG_OUTPUT_VALUE     0x10
#define REG_INTERRUPT_CLEAR  0x14
#define REG_PORT_INT_STATUS  0x104

#define CFG_ENABLE           (1u << 0)
#define CFG_OUTPUT           (1u << 1)
#define CFG_TRIGGER_SHIFT    2
#define CFG_TRIGGER_MASK     (3u << CFG_TRIGGER_SHIFT)
#define CFG_TRIGGER_HIGH     (1u << 4)
#define CFG_INT_ENABLE       (1u << 6)

#define TRIGGER_NONE         0
#define TRIGGER_LEVEL        1
#define TRIGGER_SINGLE_EDGE  2
#define TRIGGER_DOUBLE_EDGE  3

struct T239GpioState {
    SysBusDevice parent_obj;

    MemoryRegion scr_iomem;
    MemoryRegion gpio_iomem;
    qemu_irq irq;

    uint32_t num_pins;
    uint32_t scr_size;
    uint32_t gpio_size;

    uint32_t *scr;
    uint32_t config[T239_GPIO_MAX_PINS];
    uint32_t debounce[T239_GPIO_MAX_PINS];
    uint32_t output_control[T239_GPIO_MAX_PINS];
    uint32_t output_value[T239_GPIO_MAX_PINS];
    uint8_t input[T239_GPIO_MAX_PINS];
    uint32_t num_low_pins;
    uint32_t *low_pins;      /* pins that start low instead of pulled high */
    uint8_t pending[T239_GPIO_MAX_PINS];
};

static unsigned t239_gpio_trigger(uint32_t config)
{
    return (config & CFG_TRIGGER_MASK) >> CFG_TRIGGER_SHIFT;
}

static bool t239_gpio_level(T239GpioState *s, unsigned pin)
{
    if ((s->config[pin] & CFG_OUTPUT) && !(s->output_control[pin] & 1)) {
        return s->output_value[pin] & 1;
    }
    return s->input[pin];
}

static void t239_gpio_update_irq(T239GpioState *s)
{
    bool any = false;

    for (unsigned pin = 0; pin < s->num_pins; pin++) {
        /* A level interrupt stays pending while its level holds. */
        if ((s->config[pin] & (CFG_ENABLE | CFG_INT_ENABLE)) == (CFG_ENABLE | CFG_INT_ENABLE) &&
            t239_gpio_trigger(s->config[pin]) == TRIGGER_LEVEL &&
            t239_gpio_level(s, pin) == !!(s->config[pin] & CFG_TRIGGER_HIGH)) {
            s->pending[pin] = 1;
        }
        if (s->pending[pin] && (s->config[pin] & CFG_INT_ENABLE)) {
            any = true;
        }
    }
    qemu_set_irq(s->irq, any);
}

static void t239_gpio_set_input(void *opaque, int pin, int level)
{
    T239GpioState *s = opaque;
    bool old, new;

    if (pin < 0 || pin >= s->num_pins) {
        return;
    }
    old = t239_gpio_level(s, pin);
    s->input[pin] = !!level;
    new = t239_gpio_level(s, pin);

    if (old != new && (s->config[pin] & CFG_ENABLE)) {
        bool rising = new;
        switch (t239_gpio_trigger(s->config[pin])) {
        case TRIGGER_SINGLE_EDGE:
            if (rising == !!(s->config[pin] & CFG_TRIGGER_HIGH)) {
                s->pending[pin] = 1;
            }
            break;
        case TRIGGER_DOUBLE_EDGE:
            s->pending[pin] = 1;
            break;
        default:
            break;
        }
    }
    t239_gpio_update_irq(s);
}

static uint64_t t239_gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    T239GpioState *s = opaque;
    unsigned port = offset / PORT_STRIDE;
    hwaddr port_off = offset % PORT_STRIDE;

    if (port_off == REG_PORT_INT_STATUS) {
        uint32_t value = 0;
        for (unsigned n = 0; n < PINS_PER_PORT; n++) {
            unsigned pin = port * PINS_PER_PORT + n;
            if (pin < s->num_pins && s->pending[pin]) {
                value |= 1u << n;
            }
        }
        return value;
    }
    if (port_off < PINS_PER_PORT * PIN_STRIDE) {
        unsigned pin = port * PINS_PER_PORT + port_off / PIN_STRIDE;
        if (pin >= s->num_pins) {
            return 0;
        }
        switch (port_off % PIN_STRIDE) {
        case REG_ENABLE_CONFIG:   return s->config[pin];
        case REG_DEBOUNCE:        return s->debounce[pin];
        case REG_INPUT:           return t239_gpio_level(s, pin);
        case REG_OUTPUT_CONTROL:  return s->output_control[pin];
        case REG_OUTPUT_VALUE:    return s->output_value[pin];
        case REG_INTERRUPT_CLEAR: return 0;
        }
    }
    qemu_log_mask(LOG_UNIMP, "t239-gpio: read of unknown register 0x%" HWADDR_PRIx "\n", offset);
    return 0;
}

static void t239_gpio_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    T239GpioState *s = opaque;
    unsigned port = offset / PORT_STRIDE;
    hwaddr port_off = offset % PORT_STRIDE;

    if (port_off < PINS_PER_PORT * PIN_STRIDE) {
        unsigned pin = port * PINS_PER_PORT + port_off / PIN_STRIDE;
        if (pin >= s->num_pins) {
            return;
        }
        switch (port_off % PIN_STRIDE) {
        case REG_ENABLE_CONFIG:
            if (s->config[pin] != (uint32_t)value && getenv("T239_TRACE_GPIO")) {
                qemu_log("t239-gpio%s: pad %u (port %u pin %u) config 0x%x -> 0x%x%s\n",
                         s->num_pins == 0x40 ? "-ao" : "", pin, pin / PINS_PER_PORT, pin % PINS_PER_PORT, s->config[pin],
                         (uint32_t)value, (value & 0x40) ? " [interrupt]" : "");
            }
            s->config[pin] = value;
            break;
        case REG_DEBOUNCE:
            s->debounce[pin] = value;
            break;
        case REG_OUTPUT_CONTROL:
            s->output_control[pin] = value;
            break;
        case REG_OUTPUT_VALUE:
            s->output_value[pin] = value;
            break;
        case REG_INTERRUPT_CLEAR:
            if (value & 1) {
                s->pending[pin] = 0;
            }
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "t239-gpio: write of unknown register 0x%" HWADDR_PRIx "\n", offset);
            return;
        }
        t239_gpio_update_irq(s);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "t239-gpio: write of unknown register 0x%" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                  offset, value);
}

static const MemoryRegionOps t239_gpio_ops = {
    .read = t239_gpio_read,
    .write = t239_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* Security/routing registers: plain storage, so read-modify-write works. */
static uint64_t t239_gpio_scr_read(void *opaque, hwaddr offset, unsigned size)
{
    T239GpioState *s = opaque;
    return s->scr[offset / 4];
}

static void t239_gpio_scr_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    T239GpioState *s = opaque;
    s->scr[offset / 4] = value;
}

static const MemoryRegionOps t239_gpio_scr_ops = {
    .read = t239_gpio_scr_read,
    .write = t239_gpio_scr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void t239_gpio_reset(DeviceState *dev)
{
    T239GpioState *s = T239_GPIO(dev);

    memset(s->scr, 0, s->scr_size);
    memset(s->config, 0, sizeof(s->config));
    memset(s->debounce, 0, sizeof(s->debounce));
    memset(s->output_control, 0, sizeof(s->output_control));
    memset(s->output_value, 0, sizeof(s->output_value));
    memset(s->pending, 0, sizeof(s->pending));
    /* Inputs keep the level other devices drive; they start pulled high. */
    t239_gpio_update_irq(s);
}

static void t239_gpio_realize(DeviceState *dev, Error **errp)
{
    T239GpioState *s = T239_GPIO(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (s->num_pins > T239_GPIO_MAX_PINS) {
        s->num_pins = T239_GPIO_MAX_PINS;
    }
    s->scr = g_new0(uint32_t, s->scr_size / 4);
    memset(s->input, 1, sizeof(s->input));
    for (uint32_t i = 0; i < s->num_low_pins; i++) {
        if (s->low_pins[i] < T239_GPIO_MAX_PINS) {
            s->input[s->low_pins[i]] = 0;
        }
    }

    memory_region_init_io(&s->scr_iomem, OBJECT(dev), &t239_gpio_scr_ops, s, "t239-gpio-scr", s->scr_size);
    memory_region_init_io(&s->gpio_iomem, OBJECT(dev), &t239_gpio_ops, s, "t239-gpio", s->gpio_size);
    sysbus_init_mmio(sbd, &s->scr_iomem);
    sysbus_init_mmio(sbd, &s->gpio_iomem);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_in(dev, t239_gpio_set_input, s->num_pins);
}

static Property t239_gpio_properties[] = {
    DEFINE_PROP_UINT32("num-pins", T239GpioState, num_pins, 256),
    DEFINE_PROP_UINT32("scr-size", T239GpioState, scr_size, 0x4000),
    DEFINE_PROP_UINT32("gpio-size", T239GpioState, gpio_size, 0x4000),
    DEFINE_PROP_ARRAY("low-pins", T239GpioState, num_low_pins, low_pins,
                      qdev_prop_uint32, uint32_t),
    DEFINE_PROP_END_OF_LIST(),
};

static int t239_gpio_post_load(void *opaque, int version_id)
{
    t239_gpio_update_irq(opaque);
    return 0;
}

static const VMStateDescription vmstate_t239_gpio = {
    .name = TYPE_T239_GPIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = t239_gpio_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_VBUFFER_UINT32(scr, T239GpioState, 1, NULL, scr_size),
        VMSTATE_UINT32_ARRAY(config, T239GpioState, T239_GPIO_MAX_PINS),
        VMSTATE_UINT32_ARRAY(debounce, T239GpioState, T239_GPIO_MAX_PINS),
        VMSTATE_UINT32_ARRAY(output_control, T239GpioState, T239_GPIO_MAX_PINS),
        VMSTATE_UINT32_ARRAY(output_value, T239GpioState, T239_GPIO_MAX_PINS),
        VMSTATE_UINT8_ARRAY(input, T239GpioState, T239_GPIO_MAX_PINS),
        VMSTATE_UINT8_ARRAY(pending, T239GpioState, T239_GPIO_MAX_PINS),
        VMSTATE_END_OF_LIST()
    }
};

static void t239_gpio_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_gpio_realize;
    dc->reset = t239_gpio_reset;
    dc->vmsd = &vmstate_t239_gpio;
    device_class_set_props(dc, t239_gpio_properties);
}

static const TypeInfo t239_gpio_info = {
    .name          = TYPE_T239_GPIO,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239GpioState),
    .class_init    = t239_gpio_class_init,
};

static void t239_gpio_register_types(void)
{
    type_register_static(&t239_gpio_info);
}

type_init(t239_gpio_register_types)
