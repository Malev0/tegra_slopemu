/*
 * QEMU SDL3 display: mount and demount game card images. The slot itself is in
 * semihosting/game-card.c.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "sdl3-game-card.h"

#include <SDL3/SDL.h>
#include <glib.h>

#include <algorithm>
#include <mutex>
#include <string>

#include "imgui.h"
#include "sdl3-launcher.h"
#include "sdl3-qmp.h"
#include "semihosting/game-card.h"

namespace {

std::string problem;

/* The file dialog may answer on another thread. */
std::mutex picked_mutex;
std::string picked;

bool has_slot()
{
    static int result = -1;
    if (result < 0) {
        sdl3::Json v;
        result = sdl3_launcher_active() ||
                 (sdl3::qom_get("/machine", "t239-memmap", &v) &&
                  v.type == sdl3::Json::Bool && v.boolean);
    }
    return result;
}

std::string take(char *s)
{
    std::string out = s ? s : "";
    g_free(s);
    return out;
}

std::string file_name(const std::string &path)
{
    return path.substr(path.find_last_of("/\\") + 1);
}

void mount(const std::string &path)
{
    problem = take(game_card_set(path.c_str()));
}

void SDLCALL file_picked(void *, const char *const *files, int)
{
    if (files && files[0]) {
        std::lock_guard<std::mutex> lock(picked_mutex);
        picked = files[0];
    }
}

} // namespace

void sdl3_game_card_menu(void)
{
    if (!has_slot() || !ImGui::BeginMenu("Game card")) {
        return;
    }
    const std::string card = take(game_card_get());

    ImGui::TextDisabled("%s", card.empty() ? "No card mounted" : file_name(card).c_str());
    ImGui::Separator();
    if (ImGui::MenuItem("Mount XCI...")) {
        static const SDL_DialogFileFilter filters[] = {
            { "Game card images (*.xci)", "xci" },
        };
        const std::string last = take(game_card_recent(0));
        /* Windows wants its own separators, and the last one to take it for a folder. */
        std::string start = last.substr(0, last.find_last_of("/\\") + 1);
        std::replace(start.begin(), start.end(), '/', G_DIR_SEPARATOR);
        SDL_Window *window = SDL_GetWindowFromID(
            SDL_WindowID(intptr_t(ImGui::GetMainViewport()->PlatformHandle)));
        SDL_ShowOpenFileDialog(file_picked, nullptr, window, filters, 1,
                               start.empty() ? nullptr : start.c_str(), false);
    }
    if (ImGui::MenuItem("Demount", nullptr, false, !card.empty())) {
        mount("");
    }
    if (ImGui::BeginMenu("Mounted lately", !take(game_card_recent(0)).empty())) {
        for (unsigned i = 0;; i++) {
            const std::string path = take(game_card_recent(i));
            if (path.empty()) {
                break;
            }
            ImGui::PushID(int(i));
            if (ImGui::MenuItem(file_name(path).c_str(), nullptr, path == card)) {
                mount(path);
            }
            ImGui::PopID();
        }
        ImGui::EndMenu();
    }
    ImGui::EndMenu();
}

void sdl3_game_card_window(void)
{
    std::string path;
    {
        std::lock_guard<std::mutex> lock(picked_mutex);
        path.swap(picked);
    }
    if (!path.empty()) {
        mount(path);
    }
    if (problem.empty()) {
        return;
    }
    bool open = true;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetWorkCenter(), ImGuiCond_Appearing,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 30, 0));
    if (ImGui::Begin("Game card not mounted", &open, ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::TextWrapped("%s", problem.c_str());
        open &= !ImGui::Button("OK");
    }
    ImGui::End();
    if (!open) {
        problem.clear();
    }
}
