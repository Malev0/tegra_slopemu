/*
 * QEMU SDL3 display: mount and demount game card images.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef UI_SDL3_GAME_CARD_H
#define UI_SDL3_GAME_CARD_H

/* The "Game card" menu, for the Switch 2 machine and its launcher. */
void sdl3_game_card_menu(void);
/* The message about a file that is no card, while there is one. */
void sdl3_game_card_window(void);

#endif
