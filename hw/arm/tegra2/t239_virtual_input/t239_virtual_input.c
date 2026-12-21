/*
 * Host input for the virtual controllers of the research emulator.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This is not a T239 block. It reports the host keyboard as Joy-Con buttons
 * and the host pointer as one touch. The guest's boot_ounce module (built
 * with AMS_OUNCE_BOOT_VIRTUAL_INPUT) polls it and forwards the state to the
 * hid sysmodule until the Joy-Con rail and the touch panel are modelled.
 *
 * Registers, 32 bits each, read only:
 *   0x00       "PAD1"
 *   0x04       number of touches (0 or 1)
 *   0x08-0x0c  left, right buttons (HidNpadButton bits; 18 HOME, 19 capture)
 *   0x10-0x1c  left x, left y, right x, right y, signed 16 bit range
 *   0x20-0x24  touch x, y, 0-0x7fff across the landscape screen
 *   0x28       controllers on the console: bit 0 left, bit 1 right; a detached
 *              one stays connected wirelessly (F5, F6 or left/right-attached)
 */

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "qemu/timer.h"
#include "migration/vmstate.h"
#include "ui/input.h"
#include "t239_virtual_input.h"

#define VIRTUAL_INPUT_MAGIC 0x31444150
/* Short presses stay visible this long, so that slow guest frames see them. */
#define VIRTUAL_INPUT_MIN_NS (120 * SCALE_MS)
/* The guest forwards changes to HID every 16 ms. Keep releases visible too. */
#define VIRTUAL_INPUT_RELEASE_NS (32 * SCALE_MS)
#define VIRTUAL_INPUT_MAX_PENDING 16

OBJECT_DECLARE_SIMPLE_TYPE(T239VirtualInputState, T239_VIRTUAL_INPUT)

enum { SIDE_LEFT, SIDE_RIGHT, SIDE_COUNT };

typedef struct {
    QKeyCode key;
    uint8_t side;
    uint8_t bit;
} ButtonMap;

static const ButtonMap button_map[] = {
    { Q_KEY_CODE_Z,             SIDE_RIGHT, 0 },    /* A */
    { Q_KEY_CODE_RET,           SIDE_RIGHT, 0 },
    { Q_KEY_CODE_X,             SIDE_RIGHT, 1 },    /* B */
    { Q_KEY_CODE_BACKSPACE,     SIDE_RIGHT, 1 },
    { Q_KEY_CODE_C,             SIDE_RIGHT, 2 },    /* X */
    { Q_KEY_CODE_V,             SIDE_RIGHT, 3 },    /* Y */
    { Q_KEY_CODE_F,             SIDE_LEFT,  4 },    /* left stick */
    { Q_KEY_CODE_H,             SIDE_RIGHT, 5 },    /* right stick */
    { Q_KEY_CODE_Q,             SIDE_LEFT,  6 },    /* L */
    { Q_KEY_CODE_E,             SIDE_RIGHT, 7 },    /* R */
    { Q_KEY_CODE_1,             SIDE_LEFT,  8 },    /* ZL */
    { Q_KEY_CODE_3,             SIDE_RIGHT, 9 },    /* ZR */
    { Q_KEY_CODE_EQUAL,         SIDE_RIGHT, 10 },   /* plus */
    { Q_KEY_CODE_MINUS,         SIDE_LEFT,  11 },   /* minus */
    { Q_KEY_CODE_LEFT,          SIDE_LEFT,  12 },
    { Q_KEY_CODE_UP,            SIDE_LEFT,  13 },
    { Q_KEY_CODE_RIGHT,         SIDE_LEFT,  14 },
    { Q_KEY_CODE_DOWN,          SIDE_LEFT,  15 },
    { Q_KEY_CODE_HOME,          SIDE_RIGHT, 18 },   /* HOME */
    { Q_KEY_CODE_F1,            SIDE_RIGHT, 18 },
    { Q_KEY_CODE_F2,            SIDE_LEFT,  19 },   /* capture */
};

/* Keys that push an axis (left x, left y, right x, right y) fully one way. */
static const struct {
    QKeyCode key;
    uint8_t axis;
    int8_t direction;
} stick_map[] = {
    { Q_KEY_CODE_A, 0, -1 }, { Q_KEY_CODE_D, 0, 1 },
    { Q_KEY_CODE_S, 1, -1 }, { Q_KEY_CODE_W, 1, 1 },
    { Q_KEY_CODE_J, 2, -1 }, { Q_KEY_CODE_L, 2, 1 },
    { Q_KEY_CODE_K, 3, -1 }, { Q_KEY_CODE_I, 3, 1 },
};

static const QKeyCode attach_keys[] = { Q_KEY_CODE_F5, Q_KEY_CODE_F6 };

#define KEY_STICK  ARRAY_SIZE(button_map)
#define KEY_ATTACH (KEY_STICK + ARRAY_SIZE(stick_map))
#define KEY_TOUCH  (KEY_ATTACH + ARRAY_SIZE(attach_keys))

typedef struct {
    bool down;
    int64_t pressed_at;
} KeyState;

typedef struct {
    uint8_t held_keys;
    uint8_t pending;
    bool pressed;
    int64_t deadline_ns;
} ButtonState;

struct T239VirtualInputState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    KeyState keys[KEY_TOUCH + 1];
    ButtonState buttons[SIDE_COUNT][32];
    bool attached[2];
    int pointer[2];
    int touch[2];
};

static void set_key(T239VirtualInputState *s, unsigned index, bool down)
{
    KeyState *key = &s->keys[index];

    if (down && !key->down) {
        key->pressed_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    key->down = down;
}

static bool key_active(T239VirtualInputState *s, unsigned index)
{
    KeyState *key = &s->keys[index];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    return key->down || (key->pressed_at &&
                         now - key->pressed_at < VIRTUAL_INPUT_MIN_NS);
}

static void set_button_key(T239VirtualInputState *s, unsigned index, bool down)
{
    const ButtonMap *map = &button_map[index];
    ButtonState *button = &s->buttons[map->side][map->bit];
    KeyState *key = &s->keys[index];

    if (key->down == down) {
        return;
    }
    key->down = down;
    if (down) {
        /* Alternate bindings for a held button are the same press. */
        if (button->held_keys++ == 0 &&
            button->pending < VIRTUAL_INPUT_MAX_PENDING) {
            button->pending++;
        }
    } else {
        button->held_keys--;
    }
}

static bool poll_button(ButtonState *button, int64_t now)
{
    if (now < button->deadline_ns) {
        return button->pressed;
    }
    if (button->pressed) {
        if (button->held_keys && !button->pending) {
            return true;
        }
        button->pressed = false;
        button->deadline_ns = now + VIRTUAL_INPUT_RELEASE_NS;
        return false;
    }
    if (button->pending) {
        button->pending--;
        button->pressed = true;
        /* Start the minimum pulse when the guest first sees the press. */
        button->deadline_ns = now + VIRTUAL_INPUT_MIN_NS;
    }
    return button->pressed;
}

static uint32_t read_buttons(T239VirtualInputState *s, unsigned side)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t value = 0;

    for (unsigned bit = 0; bit < ARRAY_SIZE(s->buttons[side]); bit++) {
        if (poll_button(&s->buttons[side][bit], now)) {
            value |= 1u << bit;
        }
    }
    return value;
}

static uint32_t read_axis(T239VirtualInputState *s, unsigned axis)
{
    int value = 0;

    for (unsigned i = 0; i < ARRAY_SIZE(stick_map); i++) {
        if (stick_map[i].axis == axis &&
            key_active(s, KEY_STICK + i)) {
            value += stick_map[i].direction * 0x7fff;
        }
    }
    return value;
}

static uint64_t virtual_input_read(void *opaque, hwaddr offset, unsigned size)
{
    T239VirtualInputState *s = opaque;

    switch (offset) {
    case 0x00:
        return VIRTUAL_INPUT_MAGIC;
    case 0x04:
        return key_active(s, KEY_TOUCH);
    case 0x08:
    case 0x0c:
        return read_buttons(s, (offset - 0x08) / 4);
    case 0x10 ... 0x1c:
        return read_axis(s, (offset - 0x10) / 4);
    case 0x20:
    case 0x24:
        return s->touch[(offset - 0x20) / 4];
    case 0x28:
        return s->attached[SIDE_LEFT] | s->attached[SIDE_RIGHT] << 1;
    default:
        return 0;
    }
}

static void virtual_input_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
}

static const MemoryRegionOps virtual_input_ops = {
    .read = virtual_input_read,
    .write = virtual_input_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void virtual_input_event(DeviceState *dev, QemuConsole *src,
                                InputEvent *evt)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(dev);

    switch (evt->type) {
    case INPUT_EVENT_KIND_KEY: {
        InputKeyEvent *key = evt->u.key.data;
        QKeyCode code = qemu_input_key_value_to_qcode(key->key);

        for (unsigned i = 0; i < ARRAY_SIZE(button_map); i++) {
            if (button_map[i].key == code) {
                set_button_key(s, i, key->down);
            }
        }
        for (unsigned i = 0; i < ARRAY_SIZE(stick_map); i++) {
            if (stick_map[i].key == code) {
                set_key(s, KEY_STICK + i, key->down);
            }
        }
        for (unsigned i = 0; i < ARRAY_SIZE(attach_keys); i++) {
            if (attach_keys[i] == code) {
                if (key->down && !s->keys[KEY_ATTACH + i].down) {
                    s->attached[i] = !s->attached[i];
                }
                set_key(s, KEY_ATTACH + i, key->down);
            }
        }
        break;
    }
    case INPUT_EVENT_KIND_ABS: {
        InputMoveEvent *move = evt->u.abs.data;

        if (move->axis == INPUT_AXIS_X || move->axis == INPUT_AXIS_Y) {
            s->pointer[move->axis == INPUT_AXIS_Y] = move->value;
        }
        break;
    }
    case INPUT_EVENT_KIND_BTN: {
        InputBtnEvent *btn = evt->u.btn.data;

        if (btn->button == INPUT_BUTTON_LEFT) {
            set_key(s, KEY_TOUCH, btn->down);
            if (btn->down) {
                memcpy(s->touch, s->pointer, sizeof(s->touch));
            }
        }
        break;
    }
    default:
        break;
    }
}

static void virtual_input_sync(DeviceState *dev)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(dev);

    /* A lifted finger stays where it was. */
    if (s->keys[KEY_TOUCH].down) {
        memcpy(s->touch, s->pointer, sizeof(s->touch));
    }
}

static const QemuInputHandler virtual_input_handler = {
    .name = "T239 virtual controllers",
    .mask = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = virtual_input_event,
    .sync = virtual_input_sync,
};

static void virtual_input_reset(DeviceState *dev)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(dev);

    memset(s->keys, 0, sizeof(s->keys));
    memset(s->buttons, 0, sizeof(s->buttons));
}

static void virtual_input_realize(DeviceState *dev, Error **errp)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(dev);

    memory_region_init_io(&s->iomem, OBJECT(dev), &virtual_input_ops, s,
                          TYPE_T239_VIRTUAL_INPUT, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    qemu_input_handler_activate(
        qemu_input_handler_register(dev, &virtual_input_handler));
}

static bool get_attached(Object *obj, unsigned side)
{
    return T239_VIRTUAL_INPUT(obj)->attached[side];
}

static bool get_left(Object *obj, Error **errp)
{
    return get_attached(obj, SIDE_LEFT);
}

static bool get_right(Object *obj, Error **errp)
{
    return get_attached(obj, SIDE_RIGHT);
}

static void set_left(Object *obj, bool value, Error **errp)
{
    T239_VIRTUAL_INPUT(obj)->attached[SIDE_LEFT] = value;
}

static void set_right(Object *obj, bool value, Error **errp)
{
    T239_VIRTUAL_INPUT(obj)->attached[SIDE_RIGHT] = value;
}

static void virtual_input_init(Object *obj)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(obj);

    s->attached[SIDE_LEFT] = s->attached[SIDE_RIGHT] = true;
}

/* The rest is live host input. */
static const VMStateDescription virtual_input_vmstate = {
    .name = TYPE_T239_VIRTUAL_INPUT,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL_ARRAY(attached, T239VirtualInputState, 2),
        VMSTATE_END_OF_LIST()
    },
};

static void virtual_input_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &virtual_input_vmstate;
    dc->realize = virtual_input_realize;
    dc->reset = virtual_input_reset;
    object_class_property_add_bool(klass, "left-attached", get_left, set_left);
    object_class_property_add_bool(klass, "right-attached", get_right, set_right);
}

static const TypeInfo virtual_input_types[] = {
    {
        .name = TYPE_T239_VIRTUAL_INPUT,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(T239VirtualInputState),
        .instance_init = virtual_input_init,
        .class_init = virtual_input_class_init,
    },
};
DEFINE_TYPES(virtual_input_types)
