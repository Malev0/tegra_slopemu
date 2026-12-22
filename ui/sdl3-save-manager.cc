/*
 * QEMU SDL3 display: the save manager for the Switch 2 machine.
 *
 * The NAND image handling is in save-manager.cc. The running guest caches the
 * image's FAT, so this window only reads it: an import is put aside and applied
 * just before the guest of a later cold start opens the image.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "sdl3-save-manager.h"

#include <SDL3/SDL.h>
#include <glib.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"
#include "save-manager.h"
#include "sdl3-qmp.h"
#include "semihosting/open-hook.h"

namespace fs = std::filesystem;

namespace {

/* Relative to QEMU's working directory, ounce/, as the guest's fs module has it. */
const char *const kConfig = "ounce-hostfs.cfg";
const char *const kNames = "title-names.txt";
const char *const kSaves = "saves";
const char *const kBackups = "saves/backups";

bool show;
std::string image;
std::vector<saves::User> users;
std::vector<saves::SaveEntry> list;
std::vector<saves::Title> titles;
std::vector<saves::Pending> waiting;
saves::Uid user_id;
uint64_t title_id;
char folder[1024];
std::string message;

/* The folder dialog may answer on another thread. */
std::mutex picked_mutex;
std::string picked;

bool is_switch2()
{
    static int result = -1;
    if (result < 0) {
        sdl3::Json v;
        result = sdl3::qom_get("/machine", "t239-memmap", &v) &&
                 v.type == sdl3::Json::Bool && v.boolean;
    }
    return result;
}

bool is_image(const char *path)
{
    return saves::is_nand_image(path);
}

/* The image the guest has open, else the third line of its configuration. */
std::string find_image()
{
    if (char *path = semihost_find_path(is_image)) {
        std::string out = path;
        g_free(path);
        return out;
    }
    std::ifstream in(kConfig);
    std::string line;
    for (int i = 0; i < 3; i++) {
        if (!std::getline(in, line)) {
            return "";
        }
    }
    line.erase(line.find_last_not_of(" \t\r\n") + 1);
    return line;
}

/* Before the guest opens a file: imports waiting for this image. */
void apply_before_open(const char *path)
try {
    if (saves::pending(path).empty()) {
        return;
    }
    std::vector<std::string> log;
    saves::apply_pending(path, kBackups, &log);
    for (const std::string &line : log) {
        fprintf(stderr, "save manager: %s\n", line.c_str());
    }
} catch (const std::exception &e) {
    fprintf(stderr, "save manager: %s\n", e.what());
}

struct Register {
    Register() { semihost_set_open_hook(apply_before_open); }
} registration;

const saves::User *current_user()
{
    for (const saves::User &u : users) {
        if (u.id == user_id) {
            return &u;
        }
    }
    return nullptr;
}

const saves::SaveEntry *save_of(uint64_t title)
{
    for (const saves::SaveEntry &s : list) {
        if (s.title == title) {
            return &s;
        }
    }
    return nullptr;
}

const saves::Title *current_title()
{
    for (const saves::Title &t : titles) {
        if (t.id == title_id) {
            return &t;
        }
    }
    return nullptr;
}

/* Reads the image again; it is closed afterwards. */
void reload()
{
    users.clear();
    list.clear();
    titles.clear();
    image = find_image();
    waiting = saves::pending(image);
    if (image.empty()) {
        message = std::string("No NAND image: see ") + kConfig;
        return;
    }

    saves::Image nand;
    std::string error;
    if (!nand.open(image, false, &error) || !nand.users(&users, &error)) {
        message = error;
        return;
    }
    if (!current_user()) {
        user_id = users[0].id;
    }
    if (!nand.list(user_id, &list, &error)) {
        message = error;
    }
    titles = nand.titles(saves::load_names(kNames));
    /* The user's saves first. */
    std::stable_partition(titles.begin(), titles.end(),
                          [](const saves::Title &t) { return save_of(t.id); });
    if (!current_title()) {
        title_id = titles.empty() ? 0 : titles[0].id;
    }
}

fs::path export_dir(const saves::User &user, const saves::Title &title)
{
    return fs::u8path(kSaves) / fs::u8path(saves::safe_name(user.nickname)) /
           fs::u8path(saves::folder_name(title.name, title.id));
}

std::string text(const fs::path &path)
{
    auto s = path.u8string();
    return std::string(s.begin(), s.end());
}

void export_current()
{
    const saves::User *user = current_user();
    const saves::Title *title = current_title();
    saves::Image nand;
    std::string error, dir = text(export_dir(*user, *title));
    if (nand.open(image, false, &error) &&
        nand.export_save(user->id, title->id, title->name, dir, &error)) {
        std::error_code ec;
        message = "Exported to " + text(fs::absolute(fs::u8path(dir), ec));
    } else {
        message = error;
    }
}

void import_current()
{
    const saves::User *user = current_user();
    const saves::Title *title = current_title();
    std::string error;
    if (saves::stage(image, *user, title->id, title->name, folder, &error)) {
        message = "Waiting for the next cold start: quit the emulator and start "
                  "it again.";
    } else {
        message = error;
    }
    waiting = saves::pending(image);
}

void SDLCALL folder_picked(void *, const char *const *files, int)
{
    if (files && files[0]) {
        std::lock_guard<std::mutex> lock(picked_mutex);
        picked = files[0];
    }
}

/* Folders under saves/ that hold an export of @title, backups included. */
std::vector<std::string> exports_of(uint64_t title)
{
    std::vector<std::string> out;
    std::string tag = "[" + saves::title_hex(title) + "]";
    std::error_code ec;
    for (fs::directory_iterator group(fs::u8path(kSaves), ec), end; !ec && group != end;
         group.increment(ec)) {
        std::error_code inner;
        for (fs::directory_iterator it(group->path(), inner); !inner && it != end;
             it.increment(inner)) {
            if (text(it->path().filename()).find(tag) != std::string::npos &&
                it->path().extension() != ".partial") {
                out.push_back(text(it->path()));
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string title_label(const saves::Title &t)
{
    return t.name + (save_of(t.id) ? "" : "  (no save)") + "##" + saves::title_hex(t.id);
}

void selectors()
{
    const saves::User *user = current_user();
    bool changed = false;
    if (ImGui::BeginCombo("User", user ? user->nickname.c_str() : "")) {
        for (size_t i = 0; i < users.size(); i++) {
            ImGui::PushID((int)i);
            if (ImGui::Selectable(users[i].nickname.c_str(), users[i].id == user_id)) {
                user_id = users[i].id;
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (changed) {
        reload();
    }

    const saves::Title *title = current_title();
    std::string preview = title ? title->name : "";
    if (ImGui::BeginCombo("Game", preview.c_str())) {
        for (const saves::Title &t : titles) {
            if (ImGui::Selectable(title_label(t).c_str(), t.id == title_id)) {
                title_id = t.id;
            }
        }
        ImGui::EndCombo();
    }
}

void details(const saves::Title &title)
{
    const saves::SaveEntry *save = save_of(title.id);
    ImGui::Text("Title id %s", saves::title_hex(title.id).c_str());
    if (!save) {
        ImGui::TextUnformatted("This user has no save. An import creates it.");
        return;
    }
    ImGui::Text("Save size %.2f MiB", save->size / 1048576.0);
    if (save->time) {
        time_t when = (time_t)save->time;
        char out[32] = "";
        std::strftime(out, sizeof(out), "%Y-%m-%d %H:%M", std::localtime(&when));
        ImGui::Text("Saved %s", out);
    }
}

void import_row(const saves::Title &title)
{
    {
        std::lock_guard<std::mutex> lock(picked_mutex);
        if (!picked.empty()) {
            snprintf(folder, sizeof(folder), "%s", picked.c_str());
            picked.clear();
        }
    }
    ImGui::InputTextWithHint("##folder", "folder to import", folder, sizeof(folder));
    ImGui::SameLine();
    if (ImGui::Button("Browse...")) {
        std::error_code ec;
        static std::string start;
        start = text(fs::absolute(fs::u8path(kSaves), ec));
        SDL_ShowOpenFolderDialog(folder_picked, nullptr, nullptr, start.c_str(), false);
    }
    if (ImGui::BeginCombo("Earlier exports", "")) {
        for (const std::string &dir : exports_of(title.id)) {
            if (ImGui::Selectable(dir.c_str())) {
                snprintf(folder, sizeof(folder), "%s", dir.c_str());
            }
        }
        ImGui::EndCombo();
    }
    ImGui::BeginDisabled(!folder[0]);
    if (ImGui::Button("Import...")) {
        std::string error;
        if (saves::check_source(folder, title.id, &error)) {
            ImGui::OpenPopup("Import save");
        } else {
            message = error;
        }
    }
    ImGui::EndDisabled();
    if (ImGui::BeginPopupModal("Import save", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Replace %s's save of %s with this folder?",
                    current_user()->nickname.c_str(), title.name.c_str());
        ImGui::TextUnformatted(folder);
        ImGui::TextUnformatted("The old save is first exported to saves/backups.");
        ImGui::TextUnformatted("Snapshots taken before the import must not be restored after it.");
        if (ImGui::Button("Import at next cold start")) {
            import_current();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void pending_list()
{
    if (waiting.empty()) {
        return;
    }
    ImGui::SeparatorText("Pending imports (next cold start)");
    std::string cancelled;
    for (const saves::Pending &p : waiting) {
        ImGui::PushID(p.id.c_str());
        if (ImGui::SmallButton("Cancel")) {
            cancelled = p.id;
        }
        ImGui::SameLine();
        ImGui::Text("%s for %s", p.name.c_str(), p.nickname.c_str());
        if (!p.error.empty()) {
            ImGui::TextWrapped("Last attempt failed: %s", p.error.c_str());
        }
        ImGui::PopID();
    }
    if (!cancelled.empty()) {
        saves::cancel(image, cancelled);
        waiting = saves::pending(image);
    }
}

} // namespace

void sdl3_saves_menu_item(void)
{
    if (!is_switch2()) {
        return;
    }
    if (ImGui::MenuItem("Save manager...", nullptr, show)) {
        show = !show;
        if (show) {
            message.clear();
            reload();
        }
    }
}

void sdl3_saves_window(void)
{
    if (!show) {
        return;
    }
    float unit = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(unit * 40, unit * 26), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetWorkCenter(),
                            ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    if (ImGui::Begin("Save manager", &show, ImGuiWindowFlags_NoCollapse)) {
        if (ImGui::Button("Refresh")) {
            message.clear();
            reload();
        }
        if (!users.empty()) {
            selectors();
        }
        const saves::Title *title = current_title();
        if (current_user() && title) {
            details(*title);
            ImGui::BeginDisabled(!save_of(title->id));
            if (ImGui::Button("Export")) {
                export_current();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("what the game last committed");
            ImGui::Separator();
            import_row(*title);
        }
        pending_list();
        if (!message.empty()) {
            ImGui::Separator();
            ImGui::TextWrapped("%s", message.c_str());
        }
    }
    ImGui::End();
}
