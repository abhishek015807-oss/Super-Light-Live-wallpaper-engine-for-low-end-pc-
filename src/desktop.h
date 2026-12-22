// src/desktop.h
#pragma once

#include <windows.h>
#include <vector>
#include <string>

namespace lelive {

enum class DesktopLayout : uint32_t {
    Unknown = 0,
    ClassicWorkerW = 1,       // Win10 / Win11 <=23H2: top-level sibling WorkerW behind SHELLDLL_DefView
    ModernProgmanChild = 2,   // Win11 24H2+ (Build 26100+): SHELLDLL_DefView & WorkerW are children of Progman
    ProgmanFallback = 3,
};

struct MonitorInfoEntry {
    int index = 0;
    bool primary = false;
    RECT rect{};          // virtual screen coordinates
    UINT dpi = 96;
    wchar_t device[CCHDEVICENAME]{};
};

struct DesktopTarget {
    DesktopLayout layout = DesktopLayout::Unknown;
    HWND progman = nullptr;
    HWND def_view = nullptr;
    HWND worker_w = nullptr;
    HWND parent = nullptr;        // HWND passed to SetParent
    HWND insert_after = nullptr;  // Z-order anchor for SetWindowPos (ModernProgmanChild -> def_view)
};

const wchar_t* desktop_layout_name(DesktopLayout layout);

std::vector<MonitorInfoEntry> desktop_enum_monitors();
DesktopTarget desktop_discover(bool send_spawn_msg = true);

bool desktop_attach_window(HWND hwnd, const DesktopTarget& target, const RECT& screen_rect);
void desktop_maintain_zorder(HWND hwnd, const DesktopTarget& target);
void desktop_restore_wallpaper(const DesktopTarget& target);

void desktop_dump_layout();

} // namespace lelive
