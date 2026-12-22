/*
 * QEMU SDL3 display: one window showing a console at a time, with imgui
 * menus and console tabs.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/kbd-state.h"
#include "sysemu/runstate.h"
#include "sysemu/runstate-action.h"
#include "sysemu/sysemu.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "qapi/qmp/qdict.h"
#include "qapi/qmp/qjson.h"
#include "monitor/monitor-internal.h"

#include "sdl3-gui.h"
#include "sdl3-launcher.h"

/* Guest-driven display rotation (weak: only machines with a tegra DC
 * provide these; see hw/arm/tegra2/.../dc/dc_rotate.h). */
extern void tegra_dc_set_rotation_override(int rotate)
    __attribute__((weak));
extern int tegra_dc_get_effective_rotation(void)
    __attribute__((weak));
extern bool tegra_dc_effective_is_auto(void)
    __attribute__((weak));
extern bool tegra_dc_has_display(void)
    __attribute__((weak));

#ifdef CONFIG_METAL
extern void *tegra_dc_metal_get_pixelbuffer(void *console_key, int *out_w, int *out_h)
    __attribute__((weak));
#endif

#define SDL3_REFRESH_INTERVAL 16

typedef struct Sdl3Console {
    DisplayChangeListener dcl;
    DisplaySurface *surface;
    SDL_Texture *texture;
    SDL_Rect dirty;
    bool pixels_pending;
    bool surface_pending;
    bool fit_pending;
    void *metal_pb;
    QKbdState *kbd;
    char *label;
} Sdl3Console;

static DisplayOptions *sdl3_opts;
static SDL_Window *sdl3_window;
static SDL_Renderer *sdl3_renderer;
static Sdl3Console *sdl3_consoles;
static Sdl3GuiConsole *sdl3_gui_consoles;
static int sdl3_num_consoles;
static int sdl3_active;
static bool sdl3_fullscreen;
static SDL_FRect sdl3_screen;
static QEMUBH *sdl3_frame_bh;
static int64_t sdl3_frame_ms; /* when the window was last drawn */
static bool sdl3_touching; /* the left mouse button touches the screen */
static SDL_FingerID sdl3_fingers[10]; /* multi-touch slot -> finger, 0 if free */

static Sdl3Console *sdl3_active_console(void)
{
    return &sdl3_consoles[sdl3_active];
}

static SDL_PixelFormat sdl3_pixel_format(pixman_format_code_t format);

static bool sdl3_bind_metal_texture(Sdl3Console *scon)
{
#ifdef CONFIG_METAL
    if (tegra_dc_metal_get_pixelbuffer) {
        int mw = 0, mh = 0;
        void *pb = tegra_dc_metal_get_pixelbuffer(scon->dcl.con, &mw, &mh);
        if (pb && mw > 0 && mh > 0) {
            if (scon->metal_pb == pb && scon->texture) {
                return true;
            }
            if (scon->texture) {
                SDL_DestroyTexture(scon->texture);
                scon->texture = NULL;
            }
            SDL_PropertiesID props = SDL_CreateProperties();
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                                  SDL_PIXELFORMAT_ARGB8888);
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER,
                                  SDL_TEXTUREACCESS_STATIC);
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, mw);
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, mh);
            SDL_SetPointerProperty(props, SDL_PROP_TEXTURE_CREATE_METAL_PIXELBUFFER_POINTER, pb);
            scon->texture = SDL_CreateTextureWithProperties(sdl3_renderer, props);
            SDL_DestroyProperties(props);
            if (scon->texture) {
                int idx = scon - sdl3_consoles;
                SDL_SetTextureBlendMode(scon->texture, SDL_BLENDMODE_NONE);
                scon->metal_pb = pb;
                sdl3_gui_consoles[idx].texture = scon->texture;
                sdl3_gui_consoles[idx].width = mw;
                sdl3_gui_consoles[idx].height = mh;
                return true;
            }
        }
    }
#endif
    if (scon->metal_pb) {
        /* Switching back from Metal pixelbuffer to CPU DisplaySurface. */
        scon->metal_pb = NULL;
        if (scon->texture) {
            SDL_DestroyTexture(scon->texture);
            scon->texture = NULL;
        }
        if (scon->surface) {
            int idx = scon - sdl3_consoles;
            scon->texture = SDL_CreateTexture(sdl3_renderer,
                                              sdl3_pixel_format(surface_format(scon->surface)),
                                              SDL_TEXTUREACCESS_STREAMING,
                                              surface_width(scon->surface),
                                              surface_height(scon->surface));
            sdl3_gui_consoles[idx].texture = scon->texture;
            sdl3_gui_consoles[idx].width = surface_width(scon->surface);
            sdl3_gui_consoles[idx].height = surface_height(scon->surface);
        }
    }
    return false;
}

static void sdl3_update(DisplayChangeListener *dcl, int x, int y, int w, int h)
{
    Sdl3Console *scon = container_of(dcl, Sdl3Console, dcl);
    SDL_Rect rect = { x, y, w, h };

    if (scon->pixels_pending) {
        SDL_Rect combined;

        SDL_GetRectUnion(&scon->dirty, &rect, &combined);
        scon->dirty = combined;
    } else {
        scon->dirty = rect;
        scon->pixels_pending = true;
    }
    if (scon == sdl3_active_console() && sdl3_frame_bh) {
        /* Show a new picture now, not when the next refresh is due. */
        qemu_bh_schedule(sdl3_frame_bh);
    }
}

static void sdl3_upload_pending(Sdl3Console *scon)
{
    DisplaySurface *surface = scon->surface;
    const SDL_Rect dirty = scon->dirty;
    const SDL_Rect *rect = &dirty;
    /* Guest CPUs write to the text consoles; graphic ones change on this thread. */
    bool unlock = QEMU_IS_GRAPHIC_CONSOLE(scon->dcl.con);

    scon->pixels_pending = false;
    if (sdl3_bind_metal_texture(scon) || !scon->texture || !surface) {
        return;
    }
    if (unlock) {
        bql_unlock();
    }
    SDL_UpdateTexture(scon->texture, rect,
                      (uint8_t *)surface_data(surface) +
                      surface_bytes_per_pixel(surface) * rect->x +
                      surface_stride(surface) * rect->y,
                      surface_stride(surface));
    if (unlock) {
        bql_lock();
    }
}

static SDL_PixelFormat sdl3_pixel_format(pixman_format_code_t format)
{
    switch (format) {
    case PIXMAN_x1r5g5b5:
        return SDL_PIXELFORMAT_XRGB1555;
    case PIXMAN_r5g6b5:
        return SDL_PIXELFORMAT_RGB565;
    case PIXMAN_x8r8g8b8:
        return SDL_PIXELFORMAT_XRGB8888;
    case PIXMAN_a8r8g8b8:
        return SDL_PIXELFORMAT_ARGB8888;
    case PIXMAN_x8b8g8r8:
        return SDL_PIXELFORMAT_XBGR8888;
    case PIXMAN_a8b8g8r8:
        return SDL_PIXELFORMAT_ABGR8888;
    case PIXMAN_r8g8b8x8:
        return SDL_PIXELFORMAT_RGBX8888;
    case PIXMAN_r8g8b8a8:
        return SDL_PIXELFORMAT_RGBA8888;
    case PIXMAN_b8g8r8x8:
        return SDL_PIXELFORMAT_BGRX8888;
    case PIXMAN_b8g8r8a8:
        return SDL_PIXELFORMAT_BGRA8888;
    default:
        return SDL_PIXELFORMAT_UNKNOWN;
    }
}

static bool sdl3_check_format(DisplayChangeListener *dcl,
                              pixman_format_code_t format)
{
    return sdl3_pixel_format(format) != SDL_PIXELFORMAT_UNKNOWN;
}

/* Fit the window to the screen of the active console. */
static void sdl3_fit_window(void)
{
    Sdl3Console *scon = sdl3_active_console();

    /* A console takes the place of its launcher's window instead. */
    if (sdl3_launcher_console() || sdl3_launcher_active()) {
        return;
    }
    if (sdl3_fullscreen || !scon->surface || surface_is_placeholder(scon->surface)) {
        return;
    }
    SDL_SetWindowSize(sdl3_window, surface_width(scon->surface),
                      surface_height(scon->surface) +
                      sdl3_gui_chrome_height(sdl3_num_consoles));
}

/*
 * A device can replace the surface on a vCPU thread. SDL texture and
 * window operations belong to the main thread that polls SDL's events.
 */
static void sdl3_switch(DisplayChangeListener *dcl, DisplaySurface *surface)
{
    Sdl3Console *scon = container_of(dcl, Sdl3Console, dcl);
    DisplaySurface *old = scon->surface;

    scon->surface = surface;
    scon->surface_pending = true;
    scon->pixels_pending = false;
    if (surface) {
        int width = surface_width(surface);
        int height = surface_height(surface);

        sdl3_update(dcl, 0, 0, width, height);
        scon->fit_pending |= qemu_console_is_graphic(dcl->con) &&
            (!old || surface_width(old) != width || surface_height(old) != height);
    }
}

static void sdl3_rebuild_texture(Sdl3Console *scon)
{
    DisplaySurface *surface = scon->surface;
    int i = scon - sdl3_consoles;

    scon->surface_pending = false;
    scon->metal_pb = NULL;
    if (scon->texture) {
        SDL_DestroyTexture(scon->texture);
        scon->texture = NULL;
    }
    sdl3_gui_consoles[i].texture = NULL;
    sdl3_gui_consoles[i].width = 0;
    sdl3_gui_consoles[i].height = 0;
    if (!surface) {
        return;
    }

    if (!sdl3_bind_metal_texture(scon)) {
        scon->texture = SDL_CreateTexture(sdl3_renderer,
                                          sdl3_pixel_format(surface_format(surface)),
                                          SDL_TEXTUREACCESS_STREAMING,
                                          surface_width(surface), surface_height(surface));
        if (!scon->texture) {
            error_report("sdl3: cannot create a %dx%d texture: %s",
                         surface_width(surface), surface_height(surface), SDL_GetError());
            return;
        }
        sdl3_gui_consoles[i].texture = scon->texture;
        sdl3_gui_consoles[i].width = surface_width(surface);
        sdl3_gui_consoles[i].height = surface_height(surface);
    }
    /* Text stays sharp when scaled with nearest filtering. */
    sdl3_gui_consoles[i].smooth = qemu_console_is_graphic(scon->dcl.con);
}

static void sdl3_select(int i)
{
    if (i < 0 || i >= sdl3_num_consoles || i == sdl3_active) {
        return;
    }
    qkbd_state_lift_all_keys(sdl3_active_console()->kbd);
    sdl3_active = i;
}

static void sdl3_set_fullscreen(bool on)
{
    sdl3_fullscreen = on;
    SDL_SetWindowFullscreen(sdl3_window, on);
}

static void sdl3_process_key(Sdl3Console *scon, const SDL_KeyboardEvent *ev)
{
    QemuConsole *con = scon->dcl.con;
    int qcode;

    if (ev->scancode >= qemu_input_map_usb_to_qcode_len) {
        return;
    }
    qcode = qemu_input_map_usb_to_qcode[ev->scancode];
    qkbd_state_key_event(scon->kbd, qcode, ev->down);

    if (ev->down && QEMU_IS_TEXT_CONSOLE(con)) {
        QemuTextConsole *s = QEMU_TEXT_CONSOLE(con);
        bool ctrl = qkbd_state_modifier_get(scon->kbd, QKBD_MOD_CTRL);

        if (qcode == Q_KEY_CODE_RET) {
            qemu_text_console_put_keysym(s, '\n');
        } else {
            qemu_text_console_put_qcode(s, qcode, ctrl);
        }
    }
}

/*
 * A position on the console, scaled to 0..0x7fff; false if outside it.
 * Touchscreens (ftm3bd56) take the left button as one touch and multi-touch
 * events for fingers.
 */
static bool sdl3_screen_pos(float x, float y, int *qx, int *qy)
{
    if (sdl3_screen.w <= 0 || sdl3_screen.h <= 0) {
        return false;
    }
    x = (x - sdl3_screen.x) / sdl3_screen.w;
    y = (y - sdl3_screen.y) / sdl3_screen.h;
    *qx = MAX(0, MIN(0x7fff, (int)(x * 0x7fff)));
    *qy = MAX(0, MIN(0x7fff, (int)(y * 0x7fff)));
    return x >= 0 && x <= 1 && y >= 0 && y <= 1;
}

static void sdl3_mouse(QemuConsole *con, const SDL_Event *ev, bool captured)
{
    int x, y;
    bool inside;

    if (!qemu_console_is_graphic(con)) {
        return;
    }
    if (ev->type == SDL_EVENT_MOUSE_MOTION) {
        if (!sdl3_touching) {
            return;
        }
        sdl3_screen_pos(ev->motion.x, ev->motion.y, &x, &y);
    } else {
        if (ev->button.button != SDL_BUTTON_LEFT) {
            return;
        }
        inside = sdl3_screen_pos(ev->button.x, ev->button.y, &x, &y);
        if (ev->button.down && (captured || !inside)) {
            return;
        }
        if (!ev->button.down && !sdl3_touching) {
            return;
        }
        sdl3_touching = ev->button.down;
    }
    qemu_input_queue_abs(con, INPUT_AXIS_X, x, 0, 0x7fff);
    qemu_input_queue_abs(con, INPUT_AXIS_Y, y, 0, 0x7fff);
    if (ev->type != SDL_EVENT_MOUSE_MOTION) {
        qemu_input_queue_btn(con, INPUT_BUTTON_LEFT, ev->button.down);
    }
    qemu_input_event_sync();
}

static void sdl3_finger(QemuConsole *con, const SDL_TouchFingerEvent *ev)
{
    InputMultiTouchType type;
    int w, h, x, y, slot = -1;

    if (!qemu_console_is_graphic(con)) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(sdl3_fingers); i++) {
        if (sdl3_fingers[i] == ev->fingerID) {
            slot = i;
            break;
        }
    }
    SDL_GetWindowSize(sdl3_window, &w, &h);
    if (ev->type == SDL_EVENT_FINGER_DOWN) {
        if (slot >= 0 || sdl3_gui_wants_mouse() ||
            !sdl3_screen_pos(ev->x * w, ev->y * h, &x, &y)) {
            return;
        }
        for (int i = 0; i < ARRAY_SIZE(sdl3_fingers) && slot < 0; i++) {
            if (!sdl3_fingers[i]) {
                slot = i;
            }
        }
        if (slot < 0) {
            return;
        }
        sdl3_fingers[slot] = ev->fingerID;
        type = INPUT_MULTI_TOUCH_TYPE_BEGIN;
    } else if (slot < 0) {
        return;
    } else if (ev->type == SDL_EVENT_FINGER_MOTION) {
        type = INPUT_MULTI_TOUCH_TYPE_UPDATE;
    } else {
        type = ev->type == SDL_EVENT_FINGER_UP ? INPUT_MULTI_TOUCH_TYPE_END
                                               : INPUT_MULTI_TOUCH_TYPE_CANCEL;
        sdl3_fingers[slot] = 0;
    }

    sdl3_screen_pos(ev->x * w, ev->y * h, &x, &y);
    qemu_input_queue_mtt(con, type, slot, slot + 1);
    qemu_input_queue_mtt_abs(con, INPUT_AXIS_X, x, 0, 0x7fff, slot, slot + 1);
    qemu_input_queue_mtt_abs(con, INPUT_AXIS_Y, y, 0, 0x7fff, slot, slot + 1);
    qemu_input_event_sync();
}

static void sdl3_quit(void)
{
    if (sdl3_opts->has_window_close && !sdl3_opts->window_close) {
        return;
    }
    sdl3_launcher_leave(true);
    sdl3_launcher_stop();
    shutdown_action = SHUTDOWN_ACTION_POWEROFF;
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
}

static void sdl3_handle_event(const SDL_Event *ev)
{
    Sdl3Console *scon = sdl3_active_console();
    bool captured = sdl3_gui_process_event(ev);

    if (sdl3_launcher_active() && ev->type != SDL_EVENT_QUIT &&
        ev->type != SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        return; /* there is nothing behind the menus */
    }
    switch (ev->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        sdl3_quit();
        break;
    case SDL_EVENT_KEY_DOWN:
        if (ev->key.scancode == SDL_SCANCODE_F11) {
            if (!ev->key.repeat) {
                sdl3_set_fullscreen(!sdl3_fullscreen);
            }
        } else if (!captured) {
            sdl3_process_key(scon, &ev->key);
        }
        break;
    case SDL_EVENT_KEY_UP:
        /* Always, so that no key stays held in the guest. */
        sdl3_process_key(scon, &ev->key);
        break;
    case SDL_EVENT_TEXT_INPUT:
        if (!captured && QEMU_IS_TEXT_CONSOLE(scon->dcl.con)) {
            qemu_text_console_put_string(QEMU_TEXT_CONSOLE(scon->dcl.con),
                                         ev->text.text, strlen(ev->text.text));
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
        /* Touches arrive as finger events, ignore their mouse emulation. */
        if (ev->motion.which != SDL_TOUCH_MOUSEID) {
            sdl3_mouse(scon->dcl.con, ev, captured);
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (ev->button.which != SDL_TOUCH_MOUSEID) {
            sdl3_mouse(scon->dcl.con, ev, captured);
        }
        break;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
        sdl3_finger(scon->dcl.con, &ev->tfinger);
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        qkbd_state_lift_all_keys(scon->kbd);
        break;
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        sdl3_fullscreen = true;
        break;
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
        sdl3_fullscreen = false;
        break;
    default:
        break;
    }
}

char *sdl3_qmp(const char *json)
{
    Error *err = NULL;
    QObject *req = qobject_from_json(json, &err);
    QDict *rsp;
    GString *out;

    if (!req) {
        rsp = qmp_error_response(err);
    } else {
        /* The menus call this while a frame is drawn, which is without the BQL. */
        bool locked = bql_locked();

        if (!locked) {
            bql_lock();
        }
        rsp = qmp_dispatch(&qmp_commands, req, false, NULL);
        if (!locked) {
            bql_unlock();
        }
        qobject_unref(req);
    }
    out = qobject_to_json(QOBJECT(rsp));
    qobject_unref(rsp);
    return g_string_free(out, false);
}

void sdl3_qmp_free(char *response)
{
    g_free(response);
}

/* Virtual controllers of the machine (see hw/arm/tegra2/t239_virtual_input). */
static const char *const sdl3_joycon_props[] = { "left-attached", "right-attached" };
static const char *const sdl3_joycon_held_props[] = { "left-held", "right-held" };

/* New pictures the T239 display showed in the last second, -1 if there is none. */
static float sdl3_guest_fps(void)
{
    static Object *display;
    static bool looked;
    static int64_t since;
    static uint32_t count;
    static float fps;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

    if (!looked) {
        looked = true;
        display = object_resolve_path_type("", "t239-nvdisplay", NULL);
    }
    if (!display) {
        return -1;
    }
    if (now - since >= 1000) {
        uint32_t frames = object_property_get_uint(display, "frame-count", &error_abort);

        fps = since ? (frames - count) * 1000.0f / (now - since) : 0;
        count = frames;
        since = now;
    }
    return fps;
}

static void sdl3_frame(void)
{
    Object *joycons = object_resolve_path("/machine/virtual-input", NULL);
    Sdl3GuiState state = {
        .consoles = sdl3_gui_consoles,
        .num_consoles = sdl3_num_consoles,
        .active = sdl3_active,
        .running = runstate_is_running(),
        .fullscreen = sdl3_fullscreen,
        .rotate = 0,
        .has_rotate = false,
        .rotate_auto = true,
        .guest_fps = sdl3_guest_fps(),
    };
    static uint64_t joycon_held[2];
    Sdl3GuiActions actions;
    SDL_Event ev;
    bool text;

    while (SDL_PollEvent(&ev)) {
        sdl3_handle_event(&ev);
    }

    for (int i = 0; i < sdl3_num_consoles; i++) {
        Sdl3Console *scon = &sdl3_consoles[i];

        if (scon->surface_pending) {
            sdl3_rebuild_texture(scon);
        }
        if (scon->pixels_pending) {
            sdl3_upload_pending(scon);
        }
        if (scon->fit_pending) {
            scon->fit_pending = false;
            if (i == sdl3_active) {
                sdl3_fit_window();
            }
        }
    }

    if (tegra_dc_has_display && tegra_dc_has_display()) {
        state.has_rotate = true;
        if (tegra_dc_get_effective_rotation) {
            state.rotate = tegra_dc_get_effective_rotation();
        }
        if (tegra_dc_effective_is_auto) {
            state.rotate_auto = tegra_dc_effective_is_auto();
        }
    }

    if (joycons) {
        state.has_joycons = true;
        for (int i = 0; i < 2; i++) {
            state.joycon_attached[i] =
                object_property_get_bool(joycons, sdl3_joycon_props[i], &error_abort);
        }
    }

    /* This can wait for the host's display; the guest should not. */
    bql_unlock();
    sdl3_gui_frame(&state, &actions);
    SDL_RenderPresent(sdl3_renderer);
    bql_lock();
    sdl3_screen = actions.screen;

    sdl3_select(actions.select_console);
    if (actions.set_rotate > -2 && tegra_dc_set_rotation_override) {
        tegra_dc_set_rotation_override(actions.set_rotate);
    }
    for (int i = 0; i < 2; i++) {
        if (joycons && actions.toggle_joycon[i]) {
            object_property_set_bool(joycons, sdl3_joycon_props[i],
                                     !state.joycon_attached[i], &error_abort);
        }
        if (joycons && actions.joycon_held[i] != joycon_held[i]) {
            joycon_held[i] = actions.joycon_held[i];
            object_property_set_uint(joycons, sdl3_joycon_held_props[i],
                                     joycon_held[i], &error_abort);
        }
    }
    if (actions.toggle_pause) {
        if (runstate_is_running()) {
            vm_stop(RUN_STATE_PAUSED);
        } else {
            vm_start();
        }
    }
    if (actions.reset) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_HOST_UI);
    }
    if (actions.quit || actions.shut_down) {
        sdl3_launcher_leave(actions.quit);
        sdl3_launcher_stop();
        shutdown_action = SHUTDOWN_ACTION_POWEROFF;
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
    }
    if (actions.toggle_fullscreen) {
        sdl3_set_fullscreen(!sdl3_fullscreen);
    }

    /* Text consoles take text input events, graphic ones raw keys. */
    text = sdl3_gui_wants_text_input() ||
           (!sdl3_launcher_active() &&
            QEMU_IS_TEXT_CONSOLE(sdl3_active_console()->dcl.con));
    if (text && !SDL_TextInputActive(sdl3_window)) {
        SDL_StartTextInput(sdl3_window);
    } else if (!text && SDL_TextInputActive(sdl3_window)) {
        SDL_StopTextInput(sdl3_window);
    }
}

static void sdl3_draw(void *opaque)
{

    sdl3_frame_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    sdl3_frame();
}

static void sdl3_refresh(DisplayChangeListener *dcl)
{
    graphic_hw_update(dcl->con);
    /* All consoles share the window, so it is drawn once per refresh. */
    if (dcl == &sdl3_consoles[0].dcl &&
        qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - sdl3_frame_ms >= SDL3_REFRESH_INTERVAL - 2) {
        sdl3_draw(NULL);
    }
}

static const DisplayChangeListenerOps sdl3_dcl_ops = {
    .dpy_name             = "sdl3",
    .dpy_gfx_update       = sdl3_update,
    .dpy_gfx_switch       = sdl3_switch,
    .dpy_gfx_check_format = sdl3_check_format,
    .dpy_refresh          = sdl3_refresh,
};

static void sdl3_cleanup(void)
{
    sdl3_gui_shutdown();
    SDL_Quit();
}

/* Consoles of devices without an id share labels; number those. */
static char *sdl3_console_label(QemuConsole *con)
{
    g_autofree char *label = qemu_console_get_label(con);
    int same = 0, nth = 0;

    for (int i = 0; qemu_console_lookup_by_index(i); i++) {
        QemuConsole *other = qemu_console_lookup_by_index(i);
        g_autofree char *other_label = qemu_console_get_label(other);

        if (g_str_equal(label, other_label)) {
            nth = other == con ? same : nth;
            same++;
        }
    }
    return same > 1 ? g_strdup_printf("%s.%d", label, nth) : g_steal_pointer(&label);
}

static void sdl3_display_init(DisplayState *ds, DisplayOptions *o)
{
    int i;

    assert(o->type == DISPLAY_TYPE_SDL3);
    sdl3_opts = o;

    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    SDL_SetHint(SDL_HINT_APP_NAME, "QEMU");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        error_report("sdl3: cannot initialize SDL: %s", SDL_GetError());
        exit(1);
    }

    sdl3_window = SDL_CreateWindow(qemu_name ? qemu_name : "QEMU", 1280, 720,
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN |
                                   SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!sdl3_window) {
        error_report("sdl3: cannot create a window: %s", SDL_GetError());
        exit(1);
    }
    /* Of SDL's drivers OpenGL uploads a frame fastest; SDL_RENDER_DRIVER overrides. */
    SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER,
                            "opengl,direct3d11,vulkan,software", SDL_HINT_DEFAULT);
    sdl3_renderer = SDL_CreateRenderer(sdl3_window, NULL);
    if (!sdl3_renderer) {
        error_report("sdl3: cannot create a renderer: %s", SDL_GetError());
        exit(1);
    }
    sdl3_gui_init(sdl3_window, sdl3_renderer);
    sdl3_launcher_init(sdl3_window);
    sdl3_frame_bh = qemu_bh_new(sdl3_draw, NULL);

    for (i = 0; qemu_console_lookup_by_index(i); i++) {
    }
    sdl3_num_consoles = i;
    sdl3_consoles = g_new0(Sdl3Console, MAX(i, 1));
    sdl3_gui_consoles = g_new0(Sdl3GuiConsole, MAX(i, 1));
    for (i = 0; i < sdl3_num_consoles; i++) {
        Sdl3Console *scon = &sdl3_consoles[i];
        QemuConsole *con = qemu_console_lookup_by_index(i);

        scon->label = sdl3_console_label(con);
        scon->kbd = qkbd_state_init(con);
        sdl3_gui_consoles[i].label = scon->label;
        scon->dcl.con = con;
        scon->dcl.ops = &sdl3_dcl_ops;
        scon->dcl.update_interval = SDL3_REFRESH_INTERVAL;
        register_displaychangelistener(&scon->dcl);
    }

    if (o->has_full_screen && o->full_screen) {
        sdl3_set_fullscreen(true);
    }
    SDL_ShowWindow(sdl3_window);
    sdl3_launcher_shown();
    atexit(sdl3_cleanup);
}

static QemuDisplay qemu_display_sdl3 = {
    .type = DISPLAY_TYPE_SDL3,
    .init = sdl3_display_init,
};

static void register_sdl3(void)
{
    qemu_display_register(&qemu_display_sdl3);
}

type_init(register_sdl3);
