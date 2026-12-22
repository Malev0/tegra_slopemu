/*
 * QEMU SDL3 display: start consoles from the window and come back to it.
 * See sdl3-launcher.h.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "sdl3-launcher.h"

#ifndef _WIN32

/* console-launch.ps1 and the parts below that watch it are for Windows. */
void sdl3_launcher_init(SDL_Window *) {}
bool sdl3_launcher_active(void) { return false; }
bool sdl3_launcher_console(void) { return false; }
void sdl3_launcher_shown(void) {}
void sdl3_launcher_leave(bool) {}
void sdl3_launcher_frame(bool *) {}
void sdl3_launcher_stop(void) {}

#else

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "imgui.h"
#include "sdl3-game-card.h"

namespace {

enum Request : LONG {
    kNone,
    kLauncher, /* shut down, back to the launcher */
    kQuit,
};

/* Shared by a launcher and the console it started. */
struct Link {
    volatile LONG pid;     /* the console's, once its window is shown */
    volatile LONG request; /* what its window was closed for */
    LONG x, y, width, height, maximized; /* the last window's place */
};

struct Snapshot {
    std::string name, title, date;
    ULONGLONG time;
};

enum class State { Idle, Starting, Running };

const wchar_t *const kLinkVariable = L"OUNCE_LAUNCHER_LINK";
const wchar_t *const kDirVariable = L"OUNCE_LAUNCHER";

SDL_Window *window;
Link *link_;
bool is_launcher, is_console;
std::wstring dir; /* the launcher's ounce directory */
State state = State::Idle;
HANDLE script, job, console;
std::string starting, status, problem;
std::vector<Snapshot> snapshots;
Uint64 next_poll;

std::string utf8(const std::wstring &s)
{
    std::string out(WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0,
                                        nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), &out[0], int(out.size()),
                        nullptr, nullptr);
    return out;
}

std::wstring wide(const std::string &s)
{
    std::wstring out(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &out[0], int(out.size()));
    return out;
}

std::wstring variable(const wchar_t *name)
{
    std::wstring out(GetEnvironmentVariableW(name, nullptr, 0), 0);
    if (!out.empty()) {
        out.resize(GetEnvironmentVariableW(name, &out[0], DWORD(out.size())));
    }
    return out;
}

bool exists(const std::wstring &path)
{
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::string read_file(const std::wstring &path)
{
    std::string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        char buf[4096];
        DWORD n;
        while (out.size() < (1 << 20) && ReadFile(f, buf, sizeof(buf), &n, nullptr) && n) {
            out.append(buf, n);
        }
        CloseHandle(f);
    }
    return out;
}

std::vector<std::string> lines(const std::string &text)
{
    std::vector<std::string> out(1);
    for (char c : text) {
        if (c == '\n') {
            out.emplace_back();
        } else if (c != '\r') {
            out.back() += c;
        }
    }
    return out;
}

std::wstring log_path()
{
    return dir + L"\\logs\\console-launch.log";
}

/* Snapshots that still have the storage they were saved with, newest first. */
void find_snapshots()
{
    WIN32_FIND_DATAW data;
    snapshots.clear();
    HANDLE find = FindFirstFileW((dir + L"\\logs\\*.snap").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        std::wstring file = data.cFileName;
        std::wstring name = file.substr(0, file.size() - 5);
        /* Those without a record of their memory are of an older machine. */
        if (!exists(dir + L"\\logs\\" + file + L".memory") ||
            !exists(dir + L"\\nand\\" + name + L".img")) {
            continue;
        }
        Snapshot s;
        s.name = s.title = utf8(name);
        for (const std::string &line : lines(read_file(dir + L"\\logs\\" + file + L".memory"))) {
            if (line.compare(0, 6, "title=") == 0) {
                s.title = line.substr(6);
            }
        }
        FILETIME local;
        SYSTEMTIME t;
        char date[32];
        FileTimeToLocalFileTime(&data.ftLastWriteTime, &local);
        FileTimeToSystemTime(&local, &t);
        snprintf(date, sizeof(date), "%04d-%02d-%02d %02d:%02d", t.wYear, t.wMonth, t.wDay,
                 t.wHour, t.wMinute);
        s.date = date;
        s.time = ULONGLONG(data.ftLastWriteTime.dwHighDateTime) << 32 |
                 data.ftLastWriteTime.dwLowDateTime;
        snapshots.push_back(s);
    } while (FindNextFileW(find, &data));
    FindClose(find);
    std::sort(snapshots.begin(), snapshots.end(),
              [](const Snapshot &a, const Snapshot &b) { return a.time > b.time; });
}

void save_place()
{
    int x, y, w, h;
    link_->maximized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
    if (!link_->maximized && !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN)) {
        SDL_GetWindowPosition(window, &x, &y);
        SDL_GetWindowSize(window, &w, &h);
        link_->x = x;
        link_->y = y;
        link_->width = w;
        link_->height = h;
    }
}

void restore_place()
{
    if (link_->width > 0) {
        SDL_RestoreWindow(window);
        SDL_SetWindowSize(window, link_->width, link_->height);
        SDL_SetWindowPosition(window, link_->x, link_->y);
        if (link_->maximized) {
            SDL_MaximizeWindow(window);
        }
    }
}

void close(HANDLE &h)
{
    if (h) {
        CloseHandle(h);
        h = nullptr;
    }
}

bool ended(HANDLE h, DWORD *code)
{
    return h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0 && GetExitCodeProcess(h, code);
}

void idle(const std::string &message)
{
    if (state == State::Running) {
        restore_place();
        SDL_ShowWindow(window);
        SDL_RaiseWindow(window);
    }
    state = State::Idle;
    problem = message;
    close(script);
    close(job);
    close(console);
    find_snapshots();
}

/* Everything the script started, the console too. */
void stop()
{
    if (job) {
        TerminateJobObject(job, 1);
    }
}

void start(const std::string &title, const std::string &arguments)
{
    SECURITY_ATTRIBUTES inherit = { sizeof(inherit), nullptr, TRUE };
    STARTUPINFOW si = {};
    PROCESS_INFORMATION pi = {};
    std::wstring command = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + dir +
                           L"\\console-launch.ps1\" " + wide(arguments);

    CreateDirectoryW((dir + L"\\logs").c_str(), nullptr);
    HANDLE log = CreateFileW(log_path().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &inherit, CREATE_ALWAYS, 0, nullptr);
    link_->pid = 0;
    link_->request = kNone;
    save_place();
    problem.clear();
    status = "Starting...";
    starting = title;

    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = log;
    job = CreateJobObjectW(nullptr, nullptr);
    if (!CreateProcessW(nullptr, &command[0], nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, dir.c_str(), &si, &pi)) {
        problem = "Cannot run console-launch.ps1 (Windows error " +
                  std::to_string(GetLastError()) + ").";
        close(job);
        CloseHandle(log);
        return;
    }
    AssignProcessToJobObject(job, pi.hProcess);
    AllowSetForegroundWindow(ASFW_ANY); /* the console's window comes up in front */
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(log);
    script = pi.hProcess;
    state = State::Starting;
}

/* The script's last line, and its error if it has one. */
void read_status()
{
    for (const std::string &line : lines(read_file(log_path()))) {
        if (!line.empty()) {
            status = line;
        }
    }
}

std::string script_error()
{
    for (const std::string &line : lines(read_file(log_path()))) {
        if (line.compare(0, 7, "Error: ") == 0) {
            return line.substr(7);
        }
    }
    return "The console did not start. See logs\\console-launch.log.";
}

void poll(bool *quit)
{
    DWORD code;

    if (state == State::Idle || SDL_GetTicks() < next_poll) {
        return;
    }
    next_poll = SDL_GetTicks() + 50;
    if (state == State::Starting) {
        read_status();
        if (link_->pid) {
            console = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                  DWORD(link_->pid));
            if (console) {
                state = State::Running;
                SDL_HideWindow(window);
            }
        }
    }
    /* A restore can still fail after the window is up. */
    if (script && ended(script, &code)) {
        if (code && link_->request == kNone) {
            stop();
            idle(script_error());
            return;
        }
        close(script);
        if (state == State::Starting) {
            idle("The console did not open a window. See logs\\mesosphere-virt.log.");
            return;
        }
    }
    if (state == State::Running && ended(console, &code)) {
        if (link_->request == kQuit) {
            *quit = true;
            return;
        }
        stop(); /* its script, if that still waits for something */
        idle(code && link_->request == kNone
             ? "The console stopped unexpectedly. See logs\\mesosphere-virt.log." : "");
    }
}

/* What to do now; empty if nothing. */
void menu(int *choice, bool *quit)
{
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }
    if (ImGui::BeginMenu("Machine")) {
        ImGui::BeginDisabled(state != State::Idle);
        if (ImGui::MenuItem("Cold boot")) {
            *choice = 0;
        }
        if (ImGui::BeginMenu("Launch saved image", !snapshots.empty())) {
            for (size_t i = 0; i < snapshots.size(); i++) {
                ImGui::PushID(int(i));
                if (ImGui::MenuItem(snapshots[i].title.c_str(), snapshots[i].date.c_str())) {
                    *choice = int(i) + 1;
                }
                ImGui::PopID();
            }
            ImGui::EndMenu();
        }
        ImGui::EndDisabled();
        ImGui::Separator();
        if (ImGui::MenuItem("Quit")) {
            *quit = true;
        }
        ImGui::EndMenu();
    }
    sdl3_game_card_menu();
    ImGui::EndMainMenuBar();
}

void page(int *choice)
{
    const ImGuiViewport *view = ImGui::GetMainViewport();
    const float em = ImGui::GetFontSize();
    const ImVec2 wide_button(-1, em * 2.6f);

    ImGui::SetNextWindowPos(view->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(em * 34, view->WorkSize.x), 0));
    ImGui::Begin("Switch2SlopEmu", nullptr,
                 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                 ImGuiWindowFlags_NoSavedSettings);
    if (!problem.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.5f, 0.4f, 1));
        ImGui::TextWrapped("%s", problem.c_str());
        ImGui::PopStyleColor();
        ImGui::Separator();
    }
    if (state != State::Idle) {
        ImGui::Text("%s", starting.c_str());
        ImGui::TextWrapped("%s", status.c_str());
        ImGui::ProgressBar(-1.0f * float(ImGui::GetTime()), ImVec2(-1, 0), "");
        if (ImGui::Button("Cancel")) {
            stop();
            idle("");
        }
        ImGui::End();
        return;
    }
    if (ImGui::Button("Cold boot", wide_button)) {
        *choice = 0;
    }
    ImGui::TextDisabled("Starts the console from your storage.");
    ImGui::Spacing();
    ImGui::SeparatorText("Saved images");
    if (snapshots.empty()) {
        ImGui::TextDisabled("There are none.");
    } else {
        for (size_t i = 0; i < snapshots.size(); i++) {
            ImGui::PushID(int(i));
            const std::string label = snapshots[i].title + "\n" + snapshots[i].date;
            if (ImGui::Button(label.c_str(), wide_button)) {
                *choice = int(i) + 1;
            }
            ImGui::PopID();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("A saved image runs on a copy of the storage it was saved with. "
                           "Progress you save there is gone at the next launch.");
        ImGui::PopStyleColor();
    }
    ImGui::End();
}

Link *map_link(const std::wstring &name)
{
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Link),
                                  name.c_str());
    return h ? static_cast<Link *>(MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Link)))
             : nullptr;
}

} // namespace

void sdl3_launcher_init(SDL_Window *w)
{
    const std::wstring name = variable(kLinkVariable);

    window = w;
    dir = variable(kDirVariable);
    if (!dir.empty()) {
        /* A second launcher would stop the first one's console. */
        CreateMutexW(nullptr, TRUE, L"Local\\SlopEmuLauncher");
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Switch2SlopEmu",
                                     "Switch2SlopEmu is already open.", nullptr);
            exit(0);
        }
        const std::wstring link_name = L"Local\\SlopEmuLauncher-" +
                                       std::to_wstring(GetCurrentProcessId());
        link_ = map_link(link_name);
        is_launcher = link_ != nullptr;
        SetEnvironmentVariableW(kLinkVariable, link_name.c_str());
        SetEnvironmentVariableW(kDirVariable, nullptr);
        SDL_SetWindowTitle(window, "Switch2SlopEmu");
        SDL_SetWindowSize(window, 1600, 950);
        SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        find_snapshots();
    } else if (!name.empty()) {
        link_ = map_link(name);
        is_console = link_ != nullptr;
        SDL_SetWindowTitle(window, "Switch2SlopEmu");
        if (is_console) {
            restore_place();
        }
    }
}

bool sdl3_launcher_active(void)
{
    return is_launcher;
}

bool sdl3_launcher_console(void)
{
    return is_console;
}

void sdl3_launcher_shown(void)
{
    if (is_console) {
        SDL_RaiseWindow(window);
        InterlockedExchange(&link_->pid, LONG(GetCurrentProcessId()));
    }
}

void sdl3_launcher_leave(bool quit)
{
    if (is_console) {
        save_place();
        link_->request = quit ? kQuit : kLauncher;
    }
}

void sdl3_launcher_frame(bool *quit)
{
    int choice = -1;

    poll(quit);
    menu(&choice, quit);
    page(&choice);
    if (state != State::Idle || choice < 0) {
        return;
    }
    if (choice == 0) {
        start("Cold boot", "-ColdBoot");
    } else {
        const Snapshot &s = snapshots[choice - 1];
        start(s.title, "-Snapshot \"" + s.name + "\"");
    }
}

void sdl3_launcher_stop(void)
{
    if (is_launcher && state != State::Idle) {
        stop();
    }
}

#endif
