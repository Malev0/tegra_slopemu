/*
 * QEMU SDL3 display: start consoles from the window and come back to it.
 *
 * With OUNCE_LAUNCHER=<the ounce directory> and "-machine none" the window is a
 * launcher: it runs ounce/console-launch.ps1, which starts another QEMU with the
 * console, and hides while that one's window is open. Every console is a new
 * process, so nothing is left over from the last one.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef UI_SDL3_LAUNCHER_H
#define UI_SDL3_LAUNCHER_H

#include <stdbool.h>
#include <SDL3/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Once the window exists, hidden: finds out which part this process plays. */
void sdl3_launcher_init(SDL_Window *window);

/* This window is the launcher. */
bool sdl3_launcher_active(void);
/* This window is a console's, started by a launcher. */
bool sdl3_launcher_console(void);

/* A console's window can be seen. */
void sdl3_launcher_shown(void);
/* A console's window goes away: back to the launcher, or quit that too. */
void sdl3_launcher_leave(bool quit);

/* The launcher's part of a frame. @quit is set to end the program. */
void sdl3_launcher_frame(bool *quit);
/* The launcher's window is closed: stop what it started. */
void sdl3_launcher_stop(void);

#ifdef __cplusplus
}
#endif

#endif
