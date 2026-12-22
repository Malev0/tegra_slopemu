/*
 * The game card of the Switch 2 machine: a host .xci file behind the guest's slot.
 *
 * The guest's fs module polls the slot once a second. While "<image>.eject" opens the
 * slot is empty, else "<image>" is the card, where <image> is line 5 of
 * ounce-hostfs.cfg. Both names are answered here, so a card can be changed while the
 * guest runs, and the guest sees a card pulled out and put in as on a console.
 *
 * [NOT STOCK] A console reads the card through its card controller.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef SEMIHOSTING_GAME_CARD_H
#define SEMIHOSTING_GAME_CARD_H

#ifdef __cplusplus
extern "C" {
#endif

/* The mounted image, NULL if there is none; g_free() it. */
char *game_card_get(void);

/*
 * Mount @path, or demount for NULL or "", and keep that for later boots. Returns
 * NULL, or why @path cannot be a card; g_free() it.
 */
char *game_card_set(const char *path);

/* The @i-th image mounted lately, the last one first; NULL past the end; g_free() it. */
char *game_card_recent(unsigned i);

/* For semihosting: the host file for @path, or NULL if the guest must not find one. */
char *game_card_open_path(const char *path);
/* A restored guest: before its files, and for each file it has open. */
void game_card_restore_begin(void);
void game_card_restore_file(const char *path);

#ifdef __cplusplus
}
#endif

#endif
