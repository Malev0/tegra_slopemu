/*
 * The game card of the Switch 2 machine. See game-card.h.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include <glib/gstdio.h>
#include "semihosting/game-card.h"

/* Both are relative to QEMU's working directory, ounce/. */
#define CONFIG_FILE "ounce-hostfs.cfg"
#define CONFIG_LINE 4 /* from 0 */
/* The mounted image, empty for none, and the ones mounted lately. */
#define STATE_FILE "gamecard.txt"
#define MAX_RECENT 8

#ifdef _WIN32
#define EMPTY_FILE "NUL"
#else
#define EMPTY_FILE "/dev/null"
#endif

static GMutex lock;
static bool loaded;
static char *slot;      /* the guest's name for the image */
static char *image;     /* the mounted one */
static bool ejecting;   /* the guest has not seen the last card go yet */
static GPtrArray *recent;

static void use_recent(const char *path)
{
    guint i;

    if (g_ptr_array_find_with_equal_func(recent, path, g_str_equal, &i)) {
        g_ptr_array_remove_index(recent, i);
    }
    g_ptr_array_insert(recent, 0, g_strdup(path));
    if (recent->len > MAX_RECENT) {
        g_ptr_array_set_size(recent, MAX_RECENT);
    }
}

static void load(void)
{
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;

    if (loaded) {
        return;
    }
    loaded = true;
    recent = g_ptr_array_new_with_free_func(g_free);
    if (g_file_get_contents(STATE_FILE, &text, NULL, NULL)) {
        lines = g_strsplit(text, "\n", -1);
        for (int i = g_strv_length(lines) - 1; i >= 0; i--) {
            g_strstrip(lines[i]);
            if (i > 0 && lines[i][0]) {
                use_recent(lines[i]);
            }
        }
        if (lines[0] && lines[0][0]) {
            image = g_strdup(lines[0]);
        }
    } else if (g_file_get_contents(CONFIG_FILE, &text, NULL, NULL)) {
        lines = g_strsplit(text, "\n", -1);
        if (g_strv_length(lines) > CONFIG_LINE) {
            image = g_strdup(g_strstrip(lines[CONFIG_LINE]));
        }
    }
    if (image && !g_file_test(image, G_FILE_TEST_IS_REGULAR)) {
        g_clear_pointer(&image, g_free);
    }
    if (image) {
        use_recent(image);
    }
}

static void store(void)
{
    g_autoptr(GString) text = g_string_new(image ? image : "");
    g_autoptr(GError) err = NULL;

    g_string_append_c(text, '\n');
    for (guint i = 0; i < recent->len; i++) {
        g_string_append_printf(text, "%s\n", (char *)g_ptr_array_index(recent, i));
    }
    if (!g_file_set_contents(STATE_FILE, text->str, text->len, &err)) {
        error_report("game card: %s", err->message);
    }
}

char *game_card_get(void)
{
    char *out;

    g_mutex_lock(&lock);
    load();
    out = g_strdup(image);
    g_mutex_unlock(&lock);
    return out;
}

char *game_card_recent(unsigned i)
{
    char *out = NULL;

    g_mutex_lock(&lock);
    load();
    if (i < recent->len) {
        out = g_strdup(g_ptr_array_index(recent, i));
    }
    g_mutex_unlock(&lock);
    return out;
}

/* A card's header is at the start, or after the key area a full dump has. */
static char *check(const char *path)
{
    static const long magic[] = { 0x100, 0x1100 };
    FILE *f = g_fopen(path, "rb");
    bool found = false;

    if (!f) {
        return g_strdup_printf("Cannot open %s: %s", path, strerror(errno));
    }
    for (int i = 0; i < ARRAY_SIZE(magic) && !found; i++) {
        char buf[4];

        found = !fseek(f, magic[i], SEEK_SET) && fread(buf, 1, 4, f) == 4 &&
                !memcmp(buf, "HEAD", 4);
    }
    fclose(f);
    return found ? NULL : g_strdup_printf("%s is not a game card dump (.xci)", path);
}

char *game_card_set(const char *path)
{
    g_autofree char *name = path && path[0] ? g_strdup(path) : NULL;
    char *problem;

    if (name) {
        g_strdelimit(name, "\\", '/');
        problem = check(name);
        if (problem) {
            return problem;
        }
    }
    g_mutex_lock(&lock);
    load();
    if (g_strcmp0(name, image)) {
        ejecting |= image != NULL;
        g_free(image);
        image = g_steal_pointer(&name);
        if (image) {
            use_recent(image);
        }
        store();
    }
    g_mutex_unlock(&lock);
    return NULL;
}

char *game_card_open_path(const char *path)
{
    char *out;

    g_mutex_lock(&lock);
    if (g_str_has_suffix(path, ".xci.eject")) {
        load();
        g_free(slot);
        slot = g_strndup(path, strlen(path) - strlen(".eject"));
        out = ejecting || !image ? g_strdup(EMPTY_FILE) : NULL;
        ejecting = false;
    } else if (g_strcmp0(path, slot) == 0) {
        out = g_strdup(image);
    } else {
        out = g_strdup(path);
    }
    g_mutex_unlock(&lock);
    return out;
}

void game_card_restore_begin(void)
{
    g_mutex_lock(&lock);
    load();
    /* The card is the one the guest was saved with, or none. */
    g_clear_pointer(&image, g_free);
    ejecting = false;
    g_mutex_unlock(&lock);
}

void game_card_restore_file(const char *path)
{
    if (g_str_has_suffix(path, ".xci")) {
        g_mutex_lock(&lock);
        g_free(image);
        image = g_strdup(path);
        use_recent(image);
        g_mutex_unlock(&lock);
    }
}
