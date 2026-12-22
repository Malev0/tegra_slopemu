/*
 * Host input for the virtual controllers of the research emulator.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This is not a T239 block. It reports the host keyboard and gamepad as
 * Joy-Con buttons and the host pointer as one touch. The guest's boot_ounce
 * module (built with AMS_OUNCE_BOOT_VIRTUAL_INPUT) polls it and forwards the
 * state to the hid sysmodule until the Joy-Con rail and the touch panel are
 * modelled.
 *
 * Registers, 32 bits each, read only:
 *   0x00       "PAD1"
 *   0x04       number of touches (0 or 1)
 *   0x08-0x0c  left, right buttons, low words: hid's internal bits, which are
 *              HidNpadButton up to 15, 18 HOME, 19 capture, 33 and 34 left SL
 *              and SR, 35 and 36 right SL and SR, 41 C
 *   0x10-0x1c  left x, left y, right x, right y, signed 16 bit range
 *   0x20-0x24  touch x, y, 0-0x7fff across the landscape screen
 *   0x28       controllers on the console: bit 0 left, bit 1 right; a detached
 *              one stays connected wirelessly (F5, F6 or left/right-attached)
 *   0x2c-0x30  left, right buttons, high words
 *
 * The first host gamepad drives the controllers along with the keyboard
 * (property gamepad=off to ignore it). Its face buttons map by position, so
 * the east one is A; gamepad-layout=label follows the printed letters instead.
 * View and Menu together also give HOME, which hosts often keep to themselves.
 *
 * F7 is the console's power button, on the GPIO output "power-button". The
 * guest sees that one through the PMIC, not through these registers.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/timer.h"
#include "sysemu/runstate.h"
#include "migration/vmstate.h"
#include "ui/input.h"
#include "t239_virtual_input.h"
#include "t239_gamepad.h"

#define VIRTUAL_INPUT_MAGIC 0x31444150
/* Short presses stay visible this long, so that slow guest frames see them. */
#define VIRTUAL_INPUT_MIN_NS (120 * SCALE_MS)
/* The guest forwards changes to HID every 16 ms. Keep releases visible too. */
#define VIRTUAL_INPUT_RELEASE_NS (32 * SCALE_MS)
#define VIRTUAL_INPUT_MAX_PENDING 16
/* How often to read the host pad, and to look for one when there is none. */
#define PAD_POLL_MS 8
#define PAD_SCAN_MS 1000
#define PAD_STICK_DEADZONE (0x7fff * 15 / 100)
#define PAD_TRIGGER_THRESHOLD (0x7fff / 4)
/* HidNpadButton bits that belong to the left controller. */
#define PAD_LEFT_BITS 0x8f950u

OBJECT_DECLARE_SIMPLE_TYPE(T239VirtualInputState, T239_VIRTUAL_INPUT)

enum { SIDE_LEFT, SIDE_RIGHT, SIDE_COUNT };

/* Buttons are bits below this; see set_held() for those from here on. */
#define PANEL_STICK_BIT 60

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
    { Q_KEY_CODE_F3,            SIDE_RIGHT, 41 },   /* C */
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

/* HidNpadButton bit of each host button below the face buttons. */
static const uint8_t pad_map[T239_PAD_BUTTONS] = {
    [T239_PAD_BACK] = 11,           [T239_PAD_START] = 10,
    [T239_PAD_GUIDE] = 18,          [T239_PAD_SHARE] = 19,
    [T239_PAD_LEFT_STICK] = 4,      [T239_PAD_RIGHT_STICK] = 5,
    [T239_PAD_LEFT_SHOULDER] = 6,   [T239_PAD_RIGHT_SHOULDER] = 7,
    [T239_PAD_LEFT] = 12,           [T239_PAD_UP] = 13,
    [T239_PAD_RIGHT] = 14,          [T239_PAD_DOWN] = 15,
};

/* A, B, X, Y for the south, east, west and north buttons of a pad. */
static const uint8_t pad_face_by_position[] = { 1, 0, 3, 2 };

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
    qemu_irq power_button;
    KeyState keys[KEY_TOUCH + 1];
    ButtonState buttons[SIDE_COUNT][PANEL_STICK_BIT];
    bool attached[2];
    int pointer[2];
    int touch[2];

    /* Live host pad state, not migrated. */
    bool gamepad;
    char *gamepad_layout;
    bool layout_by_label;
    QEMUTimer *pad_timer;
    uint32_t pad_buttons;
    int pad_axes[4];
    bool pad_home_chord;

    /* Held through the left-held and right-held properties, not migrated. */
    uint64_t panel_held[SIDE_COUNT];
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

static void hold_button(ButtonState *button, bool down)
{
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

static void set_button_key(T239VirtualInputState *s, unsigned index, bool down)
{
    const ButtonMap *map = &button_map[index];
    ButtonState *button = &s->buttons[map->side][map->bit];
    KeyState *key = &s->keys[index];

    if (key->down == down) {
        return;
    }
    key->down = down;
    hold_button(button, down);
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

static uint64_t read_buttons(T239VirtualInputState *s, unsigned side)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t value = 0;

    for (unsigned bit = 0; bit < ARRAY_SIZE(s->buttons[side]); bit++) {
        if (poll_button(&s->buttons[side][bit], now)) {
            value |= 1ULL << bit;
        }
    }
    return value;
}

/* The HidNpadButton bits that a host pad holds down. */
static uint32_t pad_to_buttons(T239VirtualInputState *s,
                               const T239PadState *pad)
{
    bool back = pad->buttons & (1u << T239_PAD_BACK);
    bool start = pad->buttons & (1u << T239_PAD_START);
    uint32_t value = 0;

    for (unsigned i = 0; i < T239_PAD_BUTTONS; i++) {
        if (!(pad->buttons & (1u << i))) {
            continue;
        }
        if (i <= T239_PAD_NORTH) {
            /* The labels are numbered like the A, B, X, Y bits. */
            value |= 1u << (s->layout_by_label ? pad->face_labels[i]
                                               : pad_face_by_position[i]);
        } else {
            value |= 1u << pad_map[i];
        }
    }
    if (pad->axes[T239_PAD_LT] > PAD_TRIGGER_THRESHOLD) {
        value |= 1u << 8;
    }
    if (pad->axes[T239_PAD_RT] > PAD_TRIGGER_THRESHOLD) {
        value |= 1u << 9;
    }

    /* Neither minus nor plus returns until both are let go. */
    if (back && start) {
        s->pad_home_chord = true;
        value |= 1u << 18;
    } else if (!back && !start) {
        s->pad_home_chord = false;
    }
    if (s->pad_home_chord) {
        value &= ~(1u << 10 | 1u << 11);
    }
    return value;
}

/* Radial dead zone, then the full range again. The console's +y is up. */
static void pad_to_stick(int x, int y, int *out)
{
    double r = hypot(x, y);
    double scale = 0;

    if (r > PAD_STICK_DEADZONE) {
        scale = MIN((r - PAD_STICK_DEADZONE) / (0x7fff - PAD_STICK_DEADZONE),
                    1.0) * 0x7fff / r;
    }
    out[0] = lrint(x * scale);
    out[1] = lrint(-y * scale);
}

/* Called with the BQL held, from a timer or a property setter. */
static void apply_pad(T239VirtualInputState *s, const T239PadState *pad)
{
    uint32_t buttons = pad_to_buttons(s, pad);
    uint32_t changed = buttons ^ s->pad_buttons;

    for (unsigned bit = 0; changed >> bit; bit++) {
        if (changed & (1u << bit)) {
            unsigned side = PAD_LEFT_BITS & (1u << bit) ? SIDE_LEFT
                                                        : SIDE_RIGHT;

            hold_button(&s->buttons[side][bit], buttons & (1u << bit));
        }
    }
    s->pad_buttons = buttons;
    pad_to_stick(pad->axes[T239_PAD_LX], pad->axes[T239_PAD_LY],
                 &s->pad_axes[0]);
    pad_to_stick(pad->axes[T239_PAD_RX], pad->axes[T239_PAD_RY],
                 &s->pad_axes[2]);
}

#ifdef CONFIG_SDL3
static void poll_pad(void *opaque)
{
    T239VirtualInputState *s = opaque;
    T239PadState pad;
    bool connected = t239_gamepad_poll(&pad);

    /*
     * The state is empty without a pad, which releases everything. A paused
     * guest gets no input, as with the keyboard.
     */
    if (runstate_is_running()) {
        apply_pad(s, &pad);
    }
    timer_mod(s->pad_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                            (connected ? PAD_POLL_MS : PAD_SCAN_MS));
}
#endif

static uint32_t read_axis(T239VirtualInputState *s, unsigned axis)
{
    int value = 0;

    /* A pad stick outside its dead zone wins over the keys. */
    if (s->pad_axes[axis & ~1] || s->pad_axes[axis | 1]) {
        return s->pad_axes[axis];
    }
    for (unsigned i = 0; i < ARRAY_SIZE(stick_map); i++) {
        if (stick_map[i].axis == axis &&
            key_active(s, KEY_STICK + i)) {
            value += stick_map[i].direction * 0x7fff;
        }
    }
    if (value == 0) {
        /* Panel bits: left, up, right, down. */
        uint32_t held = s->panel_held[axis / 2] >> PANEL_STICK_BIT;

        value = axis & 1 ? ((held >> 1) & 1) - ((held >> 3) & 1) :
                           ((held >> 2) & 1) - (held & 1);
        value *= 0x7fff;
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
    case 0x2c:
    case 0x30:
        return read_buttons(s, (offset - 0x2c) / 4) >> 32;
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
        if (code == Q_KEY_CODE_F7) {
            qemu_set_irq(s->power_button, key->down);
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
    /* The next poll presses whatever the pad still holds. */
    s->pad_buttons = 0;
    memset(s->panel_held, 0, sizeof(s->panel_held));
    memset(s->pad_axes, 0, sizeof(s->pad_axes));
    s->pad_home_chord = false;
}

static void virtual_input_realize(DeviceState *dev, Error **errp)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(dev);

    if (s->gamepad_layout && !strcmp(s->gamepad_layout, "label")) {
        s->layout_by_label = true;
    } else if (s->gamepad_layout && strcmp(s->gamepad_layout, "position")) {
        error_setg(errp, "gamepad-layout must be 'position' or 'label'");
        return;
    }

    memory_region_init_io(&s->iomem, OBJECT(dev), &virtual_input_ops, s,
                          TYPE_T239_VIRTUAL_INPUT, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    qemu_input_handler_activate(
        qemu_input_handler_register(dev, &virtual_input_handler));
#ifdef CONFIG_SDL3
    if (s->gamepad) {
        /* Start from the main loop, after any display has set up SDL. */
        s->pad_timer = timer_new_ms(QEMU_CLOCK_REALTIME, poll_pad, s);
        timer_mod(s->pad_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
    }
#endif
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

/*
 * For tests: act as a host pad holding "buttons lx ly rx ry lt rt" (buttons in
 * hex, everything numbered as in SDL3, Xbox labels), or none for "".
 */
static void set_pad_state(Object *obj, const char *value, Error **errp)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(obj);
    T239PadState pad = {
        .face_labels = { T239_PAD_LABEL_A, T239_PAD_LABEL_B,
                         T239_PAD_LABEL_X, T239_PAD_LABEL_Y },
    };
    int16_t *a = pad.axes;

    if (s->gamepad) {
        error_setg(errp, "x-gamepad-state needs gamepad=off");
    } else if (*value &&
               sscanf(value, "%x %hd %hd %hd %hd %hd %hd", &pad.buttons,
                      &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) != 7) {
        error_setg(errp, "expected 'buttons lx ly rx ry lt rt'");
    } else {
        apply_pad(s, &pad);
    }
}

/*
 * For the display's Joy-Con panel and for tests: the buttons to hold on a
 * controller, by the bits of the button registers. Bits 60 to 63 push the stick left, up,
 * right and down.
 */
static void get_held(Object *obj, Visitor *v, const char *name, void *opaque,
                     Error **errp)
{
    visit_type_uint64(v, name,
                      &T239_VIRTUAL_INPUT(obj)->panel_held[(uintptr_t)opaque], errp);
}

static void set_held(Object *obj, Visitor *v, const char *name, void *opaque,
                     Error **errp)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(obj);
    unsigned side = (uintptr_t)opaque;
    uint64_t held, changed;

    if (!visit_type_uint64(v, name, &held, errp)) {
        return;
    }
    changed = held ^ s->panel_held[side];
    s->panel_held[side] = held;
    for (unsigned bit = 0; bit < PANEL_STICK_BIT; bit++) {
        if (changed & (1ULL << bit)) {
            hold_button(&s->buttons[side][bit], held & (1ULL << bit));
        }
    }
}

static Property virtual_input_properties[] = {
    DEFINE_PROP_BOOL("gamepad", T239VirtualInputState, gamepad, true),
    DEFINE_PROP_STRING("gamepad-layout", T239VirtualInputState,
                       gamepad_layout),
    DEFINE_PROP_END_OF_LIST(),
};

static void virtual_input_init(Object *obj)
{
    T239VirtualInputState *s = T239_VIRTUAL_INPUT(obj);

    s->attached[SIDE_LEFT] = s->attached[SIDE_RIGHT] = true;
    qdev_init_gpio_out_named(DEVICE(obj), &s->power_button, "power-button", 1);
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
    device_class_set_props(dc, virtual_input_properties);
    object_class_property_add_str(klass, "x-gamepad-state", NULL,
                                  set_pad_state);
    object_class_property_add(klass, "left-held", "uint64", get_held, set_held,
                              NULL, (void *)(uintptr_t)SIDE_LEFT);
    object_class_property_add(klass, "right-held", "uint64", get_held, set_held,
                              NULL, (void *)(uintptr_t)SIDE_RIGHT);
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
