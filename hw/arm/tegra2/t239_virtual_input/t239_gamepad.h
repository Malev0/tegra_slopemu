/*
 * Host gamepad for the virtual controllers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef T239_GAMEPAD_H
#define T239_GAMEPAD_H

/* Buttons and axes are numbered as in SDL3; face buttons go by position. */
enum {
    T239_PAD_SOUTH, T239_PAD_EAST, T239_PAD_WEST, T239_PAD_NORTH,
    T239_PAD_BACK, T239_PAD_GUIDE, T239_PAD_START,
    T239_PAD_LEFT_STICK, T239_PAD_RIGHT_STICK,
    T239_PAD_LEFT_SHOULDER, T239_PAD_RIGHT_SHOULDER,
    T239_PAD_UP, T239_PAD_DOWN, T239_PAD_LEFT, T239_PAD_RIGHT,
    T239_PAD_SHARE,
    T239_PAD_BUTTONS
};

enum {
    T239_PAD_LX, T239_PAD_LY, T239_PAD_RX, T239_PAD_RY,
    T239_PAD_LT, T239_PAD_RT,
    T239_PAD_AXES
};

enum { T239_PAD_LABEL_A, T239_PAD_LABEL_B, T239_PAD_LABEL_X, T239_PAD_LABEL_Y };

typedef struct {
    uint32_t buttons;
    /* Sticks are signed with +y down, triggers 0..0x7fff. */
    int16_t axes[T239_PAD_AXES];
    /* The letter printed on the south, east, west and north buttons. */
    uint8_t face_labels[4];
} T239PadState;

/* Read the first connected pad. Returns false if there is none. */
bool t239_gamepad_poll(T239PadState *state);

#endif
