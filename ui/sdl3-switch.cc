/*
 * QEMU SDL3 display: Nintendo Switch (tegrax1) controls.
 *
 * Everything goes through QMP (qom-get/qom-set on the machine's devices),
 * so this only depends on their QOM paths and properties.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "sdl3-switch.h"

#include <cstdint>
#include <cstdlib>
#include <string>

#include <glib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_internal.h"
#include "sdl3-qmp.h"
#include "hw/arm/t239_dram.h"

namespace {

const char *const kButtonsPath = "/machine/buttons";

bool show_buttons;
bool show_joycons;
int machine_is_switch = -1; /* unknown */

bool is_switch()
{
    if (machine_is_switch < 0) {
        machine_is_switch = sdl3::qom_get(kButtonsPath, "power", nullptr);
    }
    return machine_is_switch;
}

/*
 * A console button: pressed while the mouse holds it; a shift-click latches
 * it down until the next click.
 */
struct Button {
    const char *label;
    const char *property;
    bool latched;
    bool sent;

    void draw(const ImVec2 &size)
    {
        bool was_latched = latched;
        if (was_latched) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }
        if (ImGui::Button(label, size)) {
            latched = ImGui::GetIO().KeyShift ? !latched : false;
        }
        bool pressed = latched || ImGui::IsItemActive();
        if (was_latched) {
            ImGui::PopStyleColor();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shift-click to hold");
        }
        if (pressed != sent) {
            sdl3::qom_set(kButtonsPath, property, pressed ? "true" : "false");
            sent = pressed;
        }
    }
};

Button buttons[] = {
    { "Power", "power", false, false },
    { "Vol +", "vol-up", false, false },
    { "Vol -", "vol-down", false, false },
};

void buttons_window()
{
    if (!show_buttons) {
        return;
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetWorkCenter(), ImGuiCond_FirstUseEver,
                            ImVec2(0.5f, 0.5f));
    if (ImGui::Begin("Console buttons", &show_buttons,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
        ImVec2 size(ImGui::GetFontSize() * 5, 0);
        for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
            if (i) {
                ImGui::SameLine();
            }
            buttons[i].draw(size);
        }
    }
    ImGui::End();
}

/* Joy-Con buttons: bits of the "buttons" property (right | shared << 8 | left << 16). */
struct JoyconButton {
    const char *label;
    int bit;
};

const JoyconButton kLeftButtons[] = {
    { "ZL", 23 }, { "L", 22 }, { "-", 8 }, { "Up", 17 }, { "Left", 19 }, { "Right", 18 },
    { "Down", 16 }, { "L3", 11 }, { "Capture", 13 }, { "SL", 21 }, { "SR", 20 },
};

const JoyconButton kRightButtons[] = {
    { "ZR", 7 }, { "R", 6 }, { "+", 9 }, { "X", 1 }, { "Y", 0 }, { "A", 3 },
    { "B", 2 }, { "R3", 10 }, { "Home", 12 }, { "SL", 5 }, { "SR", 4 },
};

struct Joycon {
    const char *title;
    const char *path;
    const JoyconButton *buttons;
    size_t num_buttons;
    uint32_t latched;
    uint32_t sent;
    ImVec2 stick; /* -1..1 */
    bool stick_sent_center;
};

Joycon joycons[] = {
    { "Left Joy-Con", "/chardevs/joycon-left", kLeftButtons,
      sizeof(kLeftButtons) / sizeof(kLeftButtons[0]), 0, 0, ImVec2(0, 0), true },
    { "Right Joy-Con", "/chardevs/joycon-right", kRightButtons,
      sizeof(kRightButtons) / sizeof(kRightButtons[0]), 0, 0, ImVec2(0, 0), true },
};

bool qom_bool(const char *path, const char *property)
{
    sdl3::Json v;
    return sdl3::qom_get(path, property, &v) && v.type == sdl3::Json::Bool && v.boolean;
}

/* A square the stick can be dragged in; springs back when released. */
void stick_pad(Joycon &jc)
{
    float size = ImGui::GetFontSize() * 6;
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("stick", ImVec2(size, size));
    bool held = ImGui::IsItemActive();
    if (held) {
        ImVec2 m = ImGui::GetIO().MousePos;
        jc.stick.x = ImClamp((m.x - p0.x) / size * 2 - 1, -1.0f, 1.0f);
        jc.stick.y = ImClamp(1 - (m.y - p0.y) / size * 2, -1.0f, 1.0f);
    } else {
        jc.stick = ImVec2(0, 0);
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 c(p0.x + size / 2, p0.y + size / 2);
    dl->AddRect(p0, ImVec2(p0.x + size, p0.y + size), ImGui::GetColorU32(ImGuiCol_Border));
    dl->AddCircleFilled(ImVec2(c.x + jc.stick.x * size / 2, c.y - jc.stick.y * size / 2),
                        size / 10, ImGui::GetColorU32(ImGuiCol_ButtonActive));

    bool center = jc.stick.x == 0 && jc.stick.y == 0;
    if (held || !jc.stick_sent_center) {
        /* 12-bit, centred on 0x800 with the synthesized calibration's travel. */
        int x = 0x800 + (int)(jc.stick.x * 0x600);
        int y = 0x800 + (int)(jc.stick.y * 0x600);
        sdl3::qom_set(jc.path, "stick-x", std::to_string(x));
        sdl3::qom_set(jc.path, "stick-y", std::to_string(y));
        jc.stick_sent_center = center;
    }
}

void joycon_panel(Joycon &jc)
{
    ImGui::PushID(jc.path);
    ImGui::BeginGroup();
    ImGui::TextUnformatted(jc.title);

    bool attached = qom_bool(jc.path, "attached");
    if (ImGui::Checkbox("Attached", &attached)) {
        sdl3::qom_set(jc.path, "attached", attached ? "true" : "false");
    }

    uint32_t held = 0;
    ImVec2 size(ImGui::GetFontSize() * 3.5f, 0);
    for (size_t i = 0; i < jc.num_buttons; i++) {
        const JoyconButton &b = jc.buttons[i];
        uint32_t bit = 1u << b.bit;
        bool latched = jc.latched & bit;
        if (i % 3) {
            ImGui::SameLine();
        }
        if (latched) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }
        if (ImGui::Button(b.label, size)) {
            jc.latched = ImGui::GetIO().KeyShift ? jc.latched ^ bit : jc.latched & ~bit;
        }
        if (ImGui::IsItemActive()) {
            held |= bit;
        }
        if (latched) {
            ImGui::PopStyleColor();
        }
    }
    uint32_t pressed = held | jc.latched;
    if (pressed != jc.sent) {
        sdl3::qom_set(jc.path, "buttons", std::to_string(pressed));
        jc.sent = pressed;
    }

    stick_pad(jc);
    ImGui::EndGroup();
    ImGui::PopID();
}

void joycons_window()
{
    if (!show_joycons) {
        return;
    }
    if (ImGui::Begin("Joy-Con", &show_joycons,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
        joycon_panel(joycons[0]);
        ImGui::SameLine(0, ImGui::GetFontSize() * 2);
        joycon_panel(joycons[1]);
        ImGui::TextDisabled("Shift-click a button to hold it");
    }
    ImGui::End();
}

/* The Switch 2 machine: virt with the T239 map. */
bool is_t239()
{
    static int t239 = -1;

    if (t239 < 0) {
        sdl3::Json value;
        t239 = sdl3::qom_get("/machine", "t239-memmap", &value) && value.boolean;
    }
    return t239;
}

struct DramChoice {
    unsigned gib;
    std::string part; /* or T239_DRAM_CUSTOM */
    unsigned mhz;     /* a custom DRAM's maximum clock */

    bool custom() const { return part == T239_DRAM_CUSTOM; }
};

/* What this machine was started with. */
DramChoice running_dram()
{
    DramChoice c = { 0, T239_DRAM_CUSTOM, T239_DRAM_DEFAULT_MHZ };
    sdl3::Json value;

    if (sdl3::qmp("query-memory-size-summary", "", &value) && value.get("base-memory")) {
        c.gib = strtoull(value.get("base-memory")->text.c_str(), nullptr, 10) >> 30;
    }
    if (sdl3::qom_get("/machine", "t239-dram", &value)) {
        c.part = value.text;
    }
    if (sdl3::qom_get("/machine", "t239-dram-max-mhz", &value) && atoi(value.text.c_str())) {
        c.mhz = atoi(value.text.c_str());
    }
    return c;
}

std::string dram_settings_path()
{
    char *path = g_build_filename(g_get_user_config_dir(), "slopemu", "memory.ini", nullptr);
    std::string s = path;

    g_free(path);
    return s;
}

/* The choice for the next cold boot, or @running if none has been stored. */
DramChoice stored_dram(const DramChoice &running)
{
    DramChoice c = running;
    GKeyFile *ini = g_key_file_new();

    if (g_key_file_load_from_file(ini, dram_settings_path().c_str(), G_KEY_FILE_NONE, nullptr)) {
        int gib = g_key_file_get_integer(ini, "memory", "ram_gib", nullptr);
        int mhz = g_key_file_get_integer(ini, "memory", "max_mhz", nullptr);
        char *part = g_key_file_get_string(ini, "memory", "dram", nullptr);

        if (gib) {
            c.gib = gib;
        }
        if (mhz) {
            c.mhz = mhz;
        }
        if (part) {
            c.part = part;
            g_free(part);
        }
    }
    g_key_file_free(ini);
    return c;
}

void store_dram(const DramChoice &c)
{
    std::string path = dram_settings_path();
    char *dir = g_path_get_dirname(path.c_str());
    GKeyFile *ini = g_key_file_new();
    GError *error = nullptr;

    g_key_file_set_integer(ini, "memory", "ram_gib", c.gib);
    g_key_file_set_string(ini, "memory", "dram", c.part.c_str());
    g_key_file_set_integer(ini, "memory", "max_mhz", c.mhz);
    g_mkdir_with_parents(dir, 0755);
    if (!g_key_file_save_to_file(ini, path.c_str(), &error)) {
        g_warning("Cannot save the DRAM choice: %s", error->message);
        g_error_free(error);
    }
    g_key_file_free(ini);
    g_free(dir);
}

uint64_t host_free_bytes()
{
#ifdef _WIN32
    MEMORYSTATUSEX status = {};

    status.dwLength = sizeof(status);
    return GlobalMemoryStatusEx(&status) ? status.ullAvailPhys : UINT64_MAX;
#elif defined(__APPLE__)
    return UINT64_MAX;
#else
    return uint64_t(sysconf(_SC_AVPHYS_PAGES)) * sysconf(_SC_PAGESIZE);
#endif
}

/* A menu entry for @gib of RAM, noting a pending choice and a host short of memory. */
bool dram_item(std::string label, unsigned gib, bool active, bool pending)
{
    if ((uint64_t(gib) << 30) > host_free_bytes()) {
        label += "  ! over free host RAM";
    }
    if (pending && !active) {
        label += "  (next cold boot)";
    }
    return ImGui::MenuItem(label.c_str(), nullptr, active);
}

void t239_custom_dram_menu(const DramChoice &running, const DramChoice &stored)
{
    static const unsigned sizes[] = { 4, 6, 8, 10, 12, 16, 24 };
    static int gib, mhz; /* the input fields */

    if (ImGui::IsWindowAppearing()) {
        gib = stored.gib;
        mhz = stored.mhz;
    }
    for (unsigned size : sizes) {
        if (dram_item(std::to_string(size) + " GB", size,
                      running.custom() && running.gib == size,
                      stored.custom() && stored.gib == size)) {
            store_dram({ size, T239_DRAM_CUSTOM, stored.mhz });
        }
    }
    ImGui::Separator();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
    ImGui::InputInt("GB##size", &gib);
    ImGui::SameLine();
    ImGui::BeginDisabled(gib < T239_DRAM_MIN_GIB || gib > T239_DRAM_MAX_GIB);
    if (ImGui::Button("Set##size")) {
        store_dram({ unsigned(gib), T239_DRAM_CUSTOM, stored.mhz });
    }
    ImGui::EndDisabled();
    ImGui::TextDisabled("%d to %d GB%s", T239_DRAM_MIN_GIB, T239_DRAM_MAX_GIB,
                        gib > 0 && (uint64_t(gib) << 30) > host_free_bytes() ?
                        "; more than the host has free" : "");
    ImGui::Separator();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
    ImGui::InputInt("MHz max clock", &mhz, 0);
    ImGui::SameLine();
    ImGui::BeginDisabled(mhz < T239_DRAM_MIN_MHZ || mhz > T239_DRAM_MAX_MHZ);
    if (ImGui::Button("Set##mhz")) {
        store_dram({ stored.gib, T239_DRAM_CUSTOM, unsigned(mhz) });
    }
    ImGui::EndDisabled();
    ImGui::TextDisabled("%d to %d MHz, now %u", T239_DRAM_MIN_MHZ, T239_DRAM_MAX_MHZ,
                        running.mhz);
}

/* Presses the PMIC's power button (hw/arm/tegra2/max77851); it releases itself. */
void t239_power_button(const char *label, const char *key, unsigned ms)
{
    if (ImGui::MenuItem(label, key)) {
        sdl3::qom_set("/machine/pmic", "power-click", std::to_string(ms));
    }
}

void t239_hardware_menu()
{
    if (!ImGui::BeginMenu("Hardware")) {
        return;
    }
    t239_power_button("Power button", "F7", 100);
    /* omm has thresholds at 3 and 7 seconds; the PMIC cuts the power at about 12. */
    t239_power_button("Hold power (4 seconds)", nullptr, 4000);
    ImGui::Separator();
    if (ImGui::BeginMenu("DRAM")) {
        const DramChoice running = running_dram();
        const DramChoice stored = stored_dram(running);

        ImGui::TextDisabled("A choice applies at the next cold boot");
        for (const T239DramModule &m : t239_dram_modules) {
            std::string label = std::string(m.vendor) + " " + m.part + "  " +
                                std::to_string(m.size_gib) + " GB, " +
                                std::to_string(m.max_mhz) + " MHz" +
                                (m.confirmed ? "" : " (unconfirmed)");
            if (dram_item(label, m.size_gib, running.part == m.part, stored.part == m.part)) {
                store_dram({ m.size_gib, m.part, stored.mhz });
            }
        }
        ImGui::Separator();
        std::string label = "Custom";
        if (running.custom()) {
            label += " (" + std::to_string(running.gib) + " GB active)";
        }
        if (stored.custom() && (!running.custom() || stored.gib != running.gib ||
                                stored.mhz != running.mhz)) {
            label += " (" + std::to_string(stored.gib) + " GB next)";
        }
        /* The id stays put while the label changes. */
        if (ImGui::BeginMenu((label + "###custom").c_str())) {
            t239_custom_dram_menu(running, stored);
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    ImGui::EndMenu();
}

} // namespace

void sdl3_switch_menu(void)
{
    if (!is_switch()) {
        return;
    }
    if (ImGui::BeginMenu("Switch")) {
        ImGui::MenuItem("Console buttons", nullptr, &show_buttons);
        ImGui::MenuItem("Joy-Con", nullptr, &show_joycons);
        ImGui::EndMenu();
    }
}

/*
 * Emulated DRAM identity for the EMC MRR command set. Selecting a module
 * re-straps the topology (ranks/channels) and all mode registers at once;
 * the weak symbols resolve only on machines with a tegra EMC.
 */
extern "C" {
extern void tegra_emc_set_dram_type(int idx) __attribute__((weak));
extern int tegra_emc_get_dram_type(void) __attribute__((weak));
extern int tegra_emc_dram_count(void) __attribute__((weak));
extern const char *tegra_emc_dram_label(int idx) __attribute__((weak));
} // extern "C"

void sdl3_hardware_menu(void)
{
    if (is_t239()) {
        t239_hardware_menu();
        return;
    }
    if (!is_switch() || !tegra_emc_dram_count) {
        return;
    }
    if (ImGui::BeginMenu("Hardware")) {
        if (ImGui::BeginMenu("DRAM")) {
            int n = tegra_emc_dram_count();
            int cur = tegra_emc_get_dram_type ? tegra_emc_get_dram_type() : -1;
            for (int i = 0; i < n; i++) {
                const char *label = tegra_emc_dram_label
                                        ? tegra_emc_dram_label(i)
                                        : nullptr;
                if (!label) {
                    continue;
                }
                if (ImGui::MenuItem(label, nullptr, i == cur)) {
                    if (tegra_emc_set_dram_type) {
                        tegra_emc_set_dram_type(i);
                    }
                }
            }
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
}

void sdl3_switch_windows(void)
{
    if (!is_switch()) {
        return;
    }
    buttons_window();
    joycons_window();
}
