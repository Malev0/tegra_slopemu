/*
 * QEMU SDL3 display: the imgui menus and window layout.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef UI_SDL3_GUI_H
#define UI_SDL3_GUI_H

#include <stdbool.h>
#include <SDL3/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Sdl3GuiConsole {
    const char *label;
    SDL_Texture *texture; /* NULL while the console has no surface */
    int width, height;
    bool smooth; /* filter linearly when scaled to a fraction */
} Sdl3GuiConsole;

typedef struct Sdl3GuiState {
    const Sdl3GuiConsole *consoles;
    int num_consoles;
    int active;
    bool running;
    bool fullscreen;
    int rotate; /* effective view rotation, valid if has_rotate */
    bool has_rotate;
    bool rotate_auto; /* the rotation follows the guest */
    bool has_joycons;
    bool joycon_attached[2]; /* left, right; valid if has_joycons */
    float guest_fps; /* new pictures a second, negative if not known */
} Sdl3GuiState;

/* What the user asked for during a frame. */
typedef struct Sdl3GuiActions {
    int select_console; /* -1 if unchanged */
    int set_rotate; /* -2 if unchanged, -1 for Auto, else 0/90/180/270 */
    bool toggle_pause;
    bool reset;
    bool quit;
    bool shut_down; /* back to the launcher that started this console */
    bool toggle_fullscreen;
    bool toggle_joycon[2]; /* attach or detach left, right */
    /*
     * Buttons held in the Joy-Con panel, left and right: HidNpadButton bits,
     * and from bit 60 the stick pushed left, up, right or down.
     */
    uint64_t joycon_held[2];
    SDL_FRect screen; /* where the console is drawn, in window points; empty if not */
} Sdl3GuiActions;

/*
 * Run a QMP command, given as JSON, as a QMP client would. Returns the
 * JSON response; free it with sdl3_qmp_free().
 */
char *sdl3_qmp(const char *json);
void sdl3_qmp_free(char *response);

void sdl3_gui_init(SDL_Window *window, SDL_Renderer *renderer);
void sdl3_gui_shutdown(void);

/* Returns true if the GUI uses the event and the guest must not see it. */
bool sdl3_gui_process_event(const SDL_Event *ev);

/* Height of the bars around the screen in a window, in window pixels. */
int sdl3_gui_chrome_height(int num_consoles);

/* True if the mouse is over a GUI window rather than the console. */
bool sdl3_gui_wants_mouse(void);

/* True if the GUI has a text field focused. */
bool sdl3_gui_wants_text_input(void);

/* Lay out and render one frame; the caller presents it. */
void sdl3_gui_frame(const Sdl3GuiState *state, Sdl3GuiActions *actions);

#ifdef __cplusplus
}
#endif

#endif
