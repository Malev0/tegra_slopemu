/*
 * QEMU SDL3 display: editor of the Switch 2 firmware's launch blacklist.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef UI_SDL3_BLACKLIST_H
#define UI_SDL3_BLACKLIST_H

/* A menu item; nothing unless the machine is a Switch 2. */
void sdl3_blacklist_menu_item(void);

/* The window it opens. */
void sdl3_blacklist_window(void);

#endif
