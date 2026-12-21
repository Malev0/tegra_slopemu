/*
 * QEMU SDL3 display: the imgui menus and window layout.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "sdl3-gui.h"

#include <string>
#include <algorithm>
#include <cmath>

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "sdl3-qom.h"
#include "sdl3-switch.h"

namespace {

SDL_Window *gui_window;
SDL_Renderer *gui_renderer;
bool show_tabs = true;
bool show_status = true;
bool integer_scaling;
bool show_qom;

void menu_bar(const Sdl3GuiState *state, Sdl3GuiActions *actions)
{
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }
    if (ImGui::BeginMenu("Machine")) {
        if (ImGui::MenuItem(state->running ? "Pause" : "Resume")) {
            actions->toggle_pause = true;
        }
        if (ImGui::MenuItem("Reset")) {
            actions->reset = true;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Quit")) {
            actions->quit = true;
        }
        ImGui::EndMenu();
    }
    if (state->has_joycons && ImGui::BeginMenu("Joy-Cons")) {
        static const char *const names[] = { "left", "right" };
        static const char *const keys[] = { "F5", "F6" };
        for (int i = 0; i < 2; i++) {
            const bool attached = state->joycon_attached[i];
            const std::string label = std::string(attached ? "Detach " : "Attach ") + names[i];
            if (ImGui::MenuItem(label.c_str(), keys[i])) {
                actions->toggle_joycon[i] = true;
            }
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        if (ImGui::MenuItem("Fullscreen", "F11", state->fullscreen)) {
            actions->toggle_fullscreen = true;
        }
        ImGui::MenuItem("Integer scaling", nullptr, &integer_scaling);
        ImGui::MenuItem("Console tabs", nullptr, &show_tabs);
        ImGui::MenuItem("Status bar", nullptr, &show_status);
        ImGui::MenuItem("QOM explorer", nullptr, &show_qom);
        if (state->has_rotate && ImGui::BeginMenu("Rotate")) {
            if (ImGui::MenuItem("Auto", nullptr, state->rotate_auto)) {
                actions->set_rotate = -1;
            }
            ImGui::Separator();
            static const int rotate_values[] = { 0, 90, 180, 270 };
            static const char *rotate_labels[] = {
                "0 deg", "90 deg", "180 deg", "270 deg",
            };
            for (int i = 0; i < 4; i++) {
                if (ImGui::MenuItem(rotate_labels[i], nullptr,
                                    !state->rotate_auto &&
                                    state->rotate == rotate_values[i])) {
                    actions->set_rotate = rotate_values[i];
                }
            }
            ImGui::EndMenu();
        }
        ImGui::Separator();
        for (int i = 0; i < state->num_consoles; i++) {
            ImGui::PushID(i);
            if (ImGui::MenuItem(state->consoles[i].label, nullptr, i == state->active)) {
                actions->select_console = i;
            }
            ImGui::PopID();
        }
        ImGui::EndMenu();
    }
    sdl3_switch_menu();
    sdl3_hardware_menu();
    ImGui::EndMainMenuBar();
}

void console_tabs(const Sdl3GuiState *state, Sdl3GuiActions *actions)
{
    ImGuiViewport *viewport = ImGui::GetMainViewport();
    float height = ImGui::GetFrameHeight();
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_MenuBar;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    if (ImGui::BeginViewportSideBar("##tabs", viewport, ImGuiDir_Up, height, flags)) {
        if (ImGui::BeginMenuBar()) {
            if (ImGui::BeginTabBar("##consoles", ImGuiTabBarFlags_FittingPolicyScroll)) {
                for (int i = 0; i < state->num_consoles; i++) {
                    /*
                     * Only force the selection when it changed elsewhere, otherwise
                     * a click on another tab would be undone the same frame.
                     */
                    static int last_active = -1;
                    ImGuiTabItemFlags tab_flags = 0;
                    if (i == state->active && last_active != state->active) {
                        tab_flags |= ImGuiTabItemFlags_SetSelected;
                    }
                    ImGui::PushID(i);
                    if (ImGui::BeginTabItem(state->consoles[i].label, nullptr, tab_flags)) {
                        if (i != state->active && last_active == state->active) {
                            actions->select_console = i;
                        }
                        ImGui::EndTabItem();
                    }
                    ImGui::PopID();
                    if (i == state->num_consoles - 1) {
                        last_active = state->active;
                    }
                }
                ImGui::EndTabBar();
            }
            ImGui::EndMenuBar();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void status_bar(const Sdl3GuiState *state)
{
    ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_MenuBar;

    if (ImGui::BeginViewportSideBar("##status", viewport, ImGuiDir_Down,
                                    ImGui::GetFrameHeight(), flags)) {
        if (ImGui::BeginMenuBar()) {
            ImGui::TextUnformatted(state->running ? "Running" : "Paused");
            if (state->active >= 0 && state->active < state->num_consoles) {
                const Sdl3GuiConsole &con = state->consoles[state->active];
                ImGui::Separator();
                ImGui::Text("%dx%d", con.width, con.height);
            }
            ImGui::Separator();
            ImGui::Text("%.0f FPS", ImGui::GetIO().Framerate);
            ImGui::EndMenuBar();
        }
    }
    ImGui::End();
}

/* The active console, scaled to fit @min..@max and centred. */
void screen(const Sdl3GuiState *state, ImVec2 min, ImVec2 max, Sdl3GuiActions *actions)
{
    if (state->active < 0 || state->active >= state->num_consoles) {
        return;
    }
    const Sdl3GuiConsole &con = state->consoles[state->active];
    if (!con.texture || con.width <= 0 || con.height <= 0) {
        return;
    }
    float avail_w = std::max(max.x - min.x, 1.0f);
    float avail_h = std::max(max.y - min.y, 1.0f);
    float scale = std::min(avail_w / con.width, avail_h / con.height);
    /* Coordinates are in points, integer scaling is in framebuffer pixels. */
    float density = ImGui::GetIO().DisplayFramebufferScale.x;
    if (integer_scaling) {
        scale = std::max(std::floor(scale * density), 1.0f) / density;
    }
    float w = con.width * scale;
    float h = con.height * scale;
    ImVec2 p0(min.x + (avail_w - w) / 2, min.y + (avail_h - h) / 2);
    p0.x = std::round(p0.x * density) / density;
    p0.y = std::round(p0.y * density) / density;
    SDL_SetTextureScaleMode(con.texture, con.smooth && !integer_scaling ?
                            SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
    actions->screen = { p0.x, p0.y, w, h };
    ImGui::GetBackgroundDrawList()->AddImage((ImTextureID)(intptr_t)con.texture, p0,
                                             ImVec2(p0.x + w, p0.y + h));
}

/*
 * Window coordinates already include the pixel density and fonts are
 * rasterized at it, so only scale for the rest of the display scale
 * (X11 or Windows content scaling).
 */
void apply_scale()
{
    float density = SDL_GetWindowPixelDensity(gui_window);
    float scale = SDL_GetWindowDisplayScale(gui_window);

    scale = density > 0 && scale > 0 ? scale / density : 1.0f;
    ImGuiStyle &style = ImGui::GetStyle();
    style = ImGuiStyle();
    ImGui::StyleColorsDark();
    style.FrameRounding = 3.0f;
    style.GrabRounding = 3.0f;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
}

} // namespace

void sdl3_gui_init(SDL_Window *window, SDL_Renderer *renderer)
{
    gui_window = window;
    gui_renderer = renderer;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.Fonts->AddFontDefaultVector();
    apply_scale();

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);
}

void sdl3_gui_shutdown(void)
{
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
}

bool sdl3_gui_process_event(const SDL_Event *ev)
{
    ImGui_ImplSDL3_ProcessEvent(ev);
    if (ev->type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
        apply_scale();
    }

    ImGuiIO &io = ImGui::GetIO();
    switch (ev->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT:
        return io.WantCaptureKeyboard;
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
        return io.WantCaptureMouse;
    default:
        return false;
    }
}

int sdl3_gui_chrome_height(int num_consoles)
{
    int bars = 1 + (show_tabs && num_consoles > 1) + show_status;
    return (int)(ImGui::GetFrameHeight() * bars + 0.5f);
}

bool sdl3_gui_wants_mouse(void)
{
    return ImGui::GetIO().WantCaptureMouse;
}

bool sdl3_gui_wants_text_input(void)
{
    return ImGui::GetIO().WantTextInput;
}

void sdl3_gui_frame(const Sdl3GuiState *state, Sdl3GuiActions *actions)
{
    *actions = {};
    actions->select_console = -1;
    actions->set_rotate = -2;

    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    /* In fullscreen the menus show up only while the mouse is at the top. */
    bool bars = !state->fullscreen ||
                ImGui::GetIO().MousePos.y < ImGui::GetFrameHeight() * 2 ||
                ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    if (bars) {
        menu_bar(state, actions);
        if (show_tabs && !state->fullscreen && state->num_consoles > 1) {
            console_tabs(state, actions);
        }
    }
    if (show_status && !state->fullscreen) {
        status_bar(state);
    }
    sdl3_switch_windows();
    sdl3_qom_window(&show_qom);

    /* The menus overlay the screen in fullscreen instead of shrinking it. */
    ImGuiViewportP *viewport = (ImGuiViewportP *)ImGui::GetMainViewport();
    ImRect work = state->fullscreen ? ImRect(viewport->Pos, viewport->Pos + viewport->Size)
                                    : viewport->GetBuildWorkRect();
    screen(state, work.Min, work.Max, actions);

    ImGui::Render();
    ImGuiIO &io = ImGui::GetIO();
    SDL_SetRenderScale(gui_renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
    SDL_SetRenderDrawColor(gui_renderer, 0, 0, 0, 255);
    SDL_RenderClear(gui_renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), gui_renderer);
    SDL_RenderPresent(gui_renderer);
}
