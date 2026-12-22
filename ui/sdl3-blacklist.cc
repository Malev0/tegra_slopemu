/*
 * QEMU SDL3 display: editor of the Switch 2 firmware's launch blacklist.
 *
 * The file handling is in blacklist-file.cc.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "sdl3-blacklist.h"

#include <cctype>
#include <cstdint>
#include <string>

#include "blacklist-file.h"
#include "imgui.h"
#include "sdl3-qmp.h"

namespace {

/* Relative to QEMU's working directory, as the guest's fs module opens them. */
const char *const kOriginal = "romfs/0400000000000828.romfs";
const char *const kOverride = "romfs-override/0400000000000828.romfs";

const char *const kTypes[] = {
    "ApplicationUpdateRequired", "SystemUpdateRequired", "Prohibited",
};
const blacklist::Required kRequired[] = {
    blacklist::Required::Application, blacklist::Required::System,
    blacklist::Required::None,
};

bool show;
bool loaded;
bool dirty;
blacklist::List list;
std::string message;
char filter[24];
char new_id[19];
int new_type;
uint32_t new_version[3];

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

/*
 * Shown under the file name. The guest's ns reads the list only while it boots:
 * writing the file under a running guest changes nothing until the next boot,
 * and a restored snapshot still has the list it had read.
 */
const char *const kWhenApplied =
    "Edits apply after the next restart of the console: a cold boot, not a "
    "snapshot restore.";

void reload()
{
    std::string error;
    loaded = blacklist::load(blacklist::exists(kOverride) ? kOverride : kOriginal, &list, &error);
    message = loaded ? "" : error;
    dirty = false;
}

void apply()
{
    std::string error;
    if (blacklist::save(kOriginal, kOverride, list, &error)) {
        dirty = false;
        message = "Written. Restart to apply it.";
    } else {
        message = error;
    }
}

void restore()
{
    std::string error;
    if (blacklist::restore(kOriginal, kOverride, &error)) {
        reload();
        message = "The firmware's list is restored. Restart to apply it.";
    } else {
        message = error;
    }
}

void system_version_input(uint32_t version[3], bool *changed)
{
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
    if (ImGui::InputScalarN("##system", ImGuiDataType_U32, version, 3)) {
        *changed = true;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("major, minor, micro");
    }
}

void application_version_input(uint32_t *version, bool *changed)
{
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
    if (ImGui::InputScalar("##application", ImGuiDataType_U32, version)) {
        *changed = true;
    }
}

void records_table()
{
    ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                            ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
    /* Leave room for the lines below. */
    float below = ImGui::GetFrameHeightWithSpacing() * 5;
    if (!ImGui::BeginTable("records", 4, flags, ImVec2(0, -below))) {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Application id");
    ImGui::TableSetupColumn("Type");
    ImGui::TableSetupColumn("Required version", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("");
    ImGui::TableHeadersRow();

    std::string wanted = filter;
    for (char &c : wanted) {
        c = (char)std::tolower((unsigned char)c);
    }
    size_t removed = SIZE_MAX;
    for (size_t i = 0; i < list.size(); i++) {
        std::string id = list.application_id(i);
        std::string lower = id;
        for (char &c : lower) {
            c = (char)std::tolower((unsigned char)c);
        }
        if (lower.find(wanted) == std::string::npos) {
            continue;
        }
        ImGui::PushID((int)i);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(id.c_str());
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(list.type(i).c_str());
        if (list.function_id(i) != "Launch") {
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", list.function_id(i).c_str());
        }
        ImGui::TableNextColumn();

        bool changed = false;
        uint32_t version[3] = {};
        switch (list.required(i)) {
        case blacklist::Required::Application:
            list.application_version(i, &version[0]);
            application_version_input(&version[0], &changed);
            if (changed) {
                list.set_application_version(i, version[0]);
            }
            break;
        case blacklist::Required::System:
            list.system_version(i, version);
            system_version_input(version, &changed);
            if (changed) {
                list.set_system_version(i, version);
            }
            break;
        default:
            ImGui::TextDisabled("-");
            break;
        }
        dirty |= changed;

        ImGui::TableNextColumn();
        if (ImGui::SmallButton("Remove")) {
            removed = i;
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
    if (removed != SIZE_MAX) {
        list.remove(removed);
        dirty = true;
    }
}

void add_row()
{
    ImGui::PushID("add");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11);
    ImGui::InputTextWithHint("##id", "16 hex digits", new_id, sizeof(new_id));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    ImGui::Combo("##type", &new_type, kTypes, IM_ARRAYSIZE(kTypes));
    bool changed = false;
    if (kRequired[new_type] == blacklist::Required::Application) {
        ImGui::SameLine();
        application_version_input(&new_version[0], &changed);
    } else if (kRequired[new_type] == blacklist::Required::System) {
        ImGui::SameLine();
        system_version_input(new_version, &changed);
    }
    ImGui::SameLine();
    if (ImGui::Button("Add")) {
        std::string error;
        if (list.add(new_id, kRequired[new_type], new_version, &error)) {
            dirty = true;
            message = "Added at the end.";
            new_id[0] = 0;
        } else {
            message = error;
        }
    }
    ImGui::PopID();
}

} // namespace

void sdl3_blacklist_menu_item(void)
{
    if (!is_switch2()) {
        return;
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Launch blacklist...", nullptr, show)) {
        show = !show;
        if (show && !dirty) {
            reload();
        }
    }
}

void sdl3_blacklist_window(void)
{
    if (!show) {
        return;
    }
    float unit = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(unit * 44, unit * 30), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetWorkCenter(),
                            ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    if (ImGui::Begin("Launch blacklist", &show, ImGuiWindowFlags_NoCollapse)) {
        if (loaded) {
            ImGui::SetNextItemWidth(unit * 14);
            ImGui::InputTextWithHint("##filter", "filter by id", filter, sizeof(filter));
            ImGui::SameLine();
            ImGui::Text("%zu records%s", list.size(), dirty ? ", not applied" : "");
            records_table();
            add_row();
        }

        ImGui::BeginDisabled(!loaded);
        if (ImGui::Button("Apply")) {
            apply();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Revert")) {
            reload();
        }
        ImGui::SameLine();
        if (ImGui::Button("Restore firmware list")) {
            restore();
        }
        ImGui::TextWrapped("Changes go to %s", kOverride);
        ImGui::TextWrapped("%s", kWhenApplied);
        if (!message.empty()) {
            ImGui::TextWrapped("%s", message.c_str());
        }
    }
    ImGui::End();
}
