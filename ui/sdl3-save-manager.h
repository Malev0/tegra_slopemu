/*
 * QEMU SDL3 display: the save manager for the Switch 2 machine.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef UI_SDL3_SAVE_MANAGER_H
#define UI_SDL3_SAVE_MANAGER_H

/* A menu item; nothing unless the machine is a Switch 2. */
void sdl3_saves_menu_item(void);

/* The window it opens. */
void sdl3_saves_window(void);

#endif
