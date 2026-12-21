/*
 * Host gamepad for the virtual controllers, through SDL3. This needs no
 * window, so it also works with -nographic.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include <SDL3/SDL.h>
#include "t239_gamepad.h"

QEMU_BUILD_BUG_ON((int)T239_PAD_SHARE != (int)SDL_GAMEPAD_BUTTON_MISC1);
QEMU_BUILD_BUG_ON((int)T239_PAD_RT != (int)SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);

static SDL_Gamepad *gamepad;

static bool gamepad_init(void)
{
    static bool tried, ready;

    if (!tried) {
        tried = true;
        /* Keep Ctrl-C working when there is no SDL display. */
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        /* There may be no window to deliver device notifications to. */
        SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
        ready = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
        if (ready) {
            /* The state is polled, and nothing may be draining events. */
            SDL_SetJoystickEventsEnabled(false);
            SDL_SetGamepadEventsEnabled(false);
        } else {
            warn_report("gamepad: cannot initialize SDL: %s", SDL_GetError());
        }
    }
    return ready;
}

static void gamepad_open(void)
{
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);

    for (int i = 0; i < count && !gamepad; i++) {
        gamepad = SDL_OpenGamepad(ids[i]);
    }
    SDL_free(ids);
    if (gamepad) {
        const char *name = SDL_GetGamepadName(gamepad);

        info_report("gamepad: using %s", name ? name : "unnamed pad");
    }
}

static uint8_t face_label(int button)
{
    switch (SDL_GetGamepadButtonLabel(gamepad, button)) {
    case SDL_GAMEPAD_BUTTON_LABEL_A:
        return T239_PAD_LABEL_A;
    case SDL_GAMEPAD_BUTTON_LABEL_B:
        return T239_PAD_LABEL_B;
    case SDL_GAMEPAD_BUTTON_LABEL_X:
        return T239_PAD_LABEL_X;
    case SDL_GAMEPAD_BUTTON_LABEL_Y:
        return T239_PAD_LABEL_Y;
    default: {
        /* Other symbols: go by where an Xbox pad has its letters. */
        static const uint8_t xbox[] = {
            T239_PAD_LABEL_A, T239_PAD_LABEL_B,
            T239_PAD_LABEL_X, T239_PAD_LABEL_Y,
        };
        return xbox[button];
    }
    }
}

bool t239_gamepad_poll(T239PadState *state)
{
    memset(state, 0, sizeof(*state));
    if (!gamepad_init()) {
        return false;
    }
    /* This also notices pads that were plugged in or removed. */
    SDL_UpdateGamepads();
    if (gamepad && !SDL_GamepadConnected(gamepad)) {
        SDL_CloseGamepad(gamepad);
        gamepad = NULL;
        info_report("gamepad: disconnected");
    }
    if (!gamepad) {
        gamepad_open();
    }
    if (!gamepad) {
        return false;
    }

    for (int i = 0; i < T239_PAD_BUTTONS; i++) {
        if (SDL_GetGamepadButton(gamepad, i)) {
            state->buttons |= 1u << i;
        }
    }
    for (int i = 0; i < T239_PAD_AXES; i++) {
        state->axes[i] = SDL_GetGamepadAxis(gamepad, i);
    }
    for (int i = 0; i < ARRAY_SIZE(state->face_labels); i++) {
        state->face_labels[i] = face_label(i);
    }
    return true;
}
