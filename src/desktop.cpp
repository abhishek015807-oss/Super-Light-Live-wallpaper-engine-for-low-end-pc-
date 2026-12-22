// src/desktop.cpp
#include "desktop.h"
#include "log.h"

#include <algorithm>
#include <cstdio>

namespace lelive {

const wchar_t* desktop_layout_name(DesktopLayout layout) {
    switch (layout) {
    case DesktopLayout::ClassicWorkerW: return L"ClassicWorkerW (Win10/23H2)";
    case DesktopLayout::ModernProgmanChild: return L"ModernProgmanChild (Win11 24H2+)";
    case DesktopLayout::ProgmanFallback: return L"ProgmanFallback";
    default: return L"Unknown";
    }
}

struct EnumMonCtx {
    std::vector<MonitorInfoEntry> list;
};

static UINT query_monitor_dpi(HMONITOR hmon) {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn fn = nullptr;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        HMODULE shcore = LoadLibraryW(L"shcore.dll");
        if (shcore) {
            fn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
        }
    }
    UINT dx = 96, dy = 96;
    if (fn && SUCCEEDED(fn(hmon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy)) && dx > 0) {
        return dx;
    }
    return 96;
}

static BOOL CALLBACK enum_monitor_cb(HMONITOR hmon, HDC, LPRECT, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EnumMonCtx*>(lparam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) return TRUE;

    MonitorInfoEntry entry{};
    entry.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    entry.rect = mi.rcMonitor;
    entry.dpi = query_monitor_dpi(hmon);
    wcscpy_s(entry.device, mi.szDevice);
    ctx->list.push_back(entry);
    return TRUE;
}

std::vector<MonitorInfoEntry> desktop_enum_monitors() {
    EnumMonCtx ctx{};
    EnumDisplayMonitors(nullptr, nullptr, enum_monitor_cb, reinterpret_cast<LPARAM>(&ctx));
    std::sort(ctx.list.begin(), ctx.list.end(), [](const MonitorInfoEntry& a, const MonitorInfoEntry& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.rect.left != b.rect.left) return a.rect.left < b.rect.left;
        return a.rect.top < b.rect.top;
    });
    for (size_t i = 0; i < ctx.list.size(); ++i) {
        ctx.list[i].index = static_cast<int>(i);
    }
    return ctx.list;
}

struct FindDefViewCtx {
    HWND def_view = nullptr;
    HWND host_worker = nullptr;
    HWND sibling_worker = nullptr;
};

static BOOL CALLBACK enum_toplevel_cb(HWND hwnd, LPARAM lparam) {
    HWND def_view = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def_view) {
        auto* ctx = reinterpret_cast<FindDefViewCtx*>(lparam);
        ctx->def_view = def_view;
        ctx->host_worker = hwnd;
        ctx->sibling_worker = FindWindowExW(nullptr, hwnd, L"WorkerW", nullptr);
        return FALSE;
    }
    return TRUE;
}

static void spawn_worker_layer(HWND progman) {
    DWORD_PTR result = 0;
    // Standard undocumented shell message that asks Progman to separate the wallpaper layer.
    SendMessageTimeoutW(progman, 0x052C, 0x000D, 0x0001, SMTO_NORMAL, 1000, &result);
    if (!FindWindowExW(progman, nullptr, L"WorkerW", nullptr)) {
        SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result);
    }
}

DesktopTarget desktop_discover(bool send_spawn_msg) {
    DesktopTarget t{};
    t.progman = FindWindowW(L"Progman", nullptr);
    if (!t.progman) {
        log_msg(L"desktop: Progman not found");
        return t;
    }

    if (send_spawn_msg) {
        spawn_worker_layer(t.progman);
    }

    // Check Modern Win11 24H2+ (Build 26100+): SHELLDLL_DefView stays direct child of Progman.
    HWND direct_defview = FindWindowExW(t.progman, nullptr, L"SHELLDLL_DefView", nullptr);
    HWND child_worker = FindWindowExW(t.progman, nullptr, L"WorkerW", nullptr);
    if (direct_defview) {
        t.def_view = direct_defview;
        t.worker_w = child_worker;
        t.layout = DesktopLayout::ModernProgmanChild;
        t.parent = t.progman;
        t.insert_after = direct_defview; // Insert directly behind icons and above child WorkerW.
        return t;
    }

    // Check Classic Win10 / Win11 <=23H2: SHELLDLL_DefView hosted inside top-level WorkerW,
    // wallpaper hosted in the next sibling top-level WorkerW behind it.
    FindDefViewCtx ctx{};
    EnumWindows(enum_toplevel_cb, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.def_view) {
        t.def_view = ctx.def_view;
        if (ctx.sibling_worker) {
            t.worker_w = ctx.sibling_worker;
            t.layout = DesktopLayout::ClassicWorkerW;
            t.parent = ctx.sibling_worker;
            t.insert_after = nullptr;
            return t;
        }
    }

    t.layout = DesktopLayout::ProgmanFallback;
    t.parent = t.progman;
    t.insert_after = direct_defview;
    return t;
}

bool desktop_attach_window(HWND hwnd, const DesktopTarget& target, const RECT& screen_rect) {
    if (!hwnd || !target.parent || !IsWindow(target.parent)) return false;

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style &= ~(WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU);
    style |= WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    ex &= ~(WS_EX_APPWINDOW | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE);
    ex |= WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);

    if (GetParent(hwnd) != target.parent) {
        SetLastError(0);
        HWND prev = SetParent(hwnd, target.parent);
        if (!prev && GetLastError() != 0) {
            log_msg(L"desktop: SetParent failed err=%lu", GetLastError());
            return false;
        }
    }

    POINT pts[2] = {
        {screen_rect.left, screen_rect.top},
        {screen_rect.right, screen_rect.bottom},
    };
    MapWindowPoints(nullptr, target.parent, pts, 2);

    int x = pts[0].x;
    int y = pts[0].y;
    int w = pts[1].x - pts[0].x;
    int h = pts[1].y - pts[0].y;
    if (w <= 0 || h <= 0) return false;

    HWND after = (target.layout == DesktopLayout::ModernProgmanChild &&
                  target.insert_after && IsWindow(target.insert_after) &&
                  GetParent(target.insert_after) == target.parent)
        ? target.insert_after
        : HWND_TOP;

    SetWindowPos(hwnd, after, x, y, w, h,
                 SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    log_msg(L"desktop: attached layout=%s hwnd=%p parent=%p after=%p rect=(%d,%d %dx%d)",
            desktop_layout_name(target.layout), hwnd, target.parent, after, x, y, w, h);
    return true;
}

void desktop_maintain_zorder(HWND hwnd, const DesktopTarget& target) {
    if (!hwnd || !IsWindow(hwnd) || !target.parent || !IsWindow(target.parent)) return;
    if (target.layout == DesktopLayout::ModernProgmanChild &&
        target.insert_after && IsWindow(target.insert_after) &&
        GetParent(target.insert_after) == target.parent) {
        // Ensure hwnd is immediately behind SHELLDLL_DefView.
        if (GetWindow(target.insert_after, GW_HWNDNEXT) != hwnd) {
            SetWindowPos(hwnd, target.insert_after, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
}

void desktop_restore_wallpaper(const DesktopTarget& target) {
    if (target.progman && IsWindow(target.progman)) {
        RedrawWindow(target.progman, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
    if (target.worker_w && IsWindow(target.worker_w)) {
        RedrawWindow(target.worker_w, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
    wchar_t wall[MAX_PATH]{};
    if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, ARRAYSIZE(wall), wall, 0) && wall[0]) {
        SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, wall, SPIF_SENDCHANGE);
    }
}

static void print_hwnd_info(const wchar_t* prefix, HWND hwnd) {
    wchar_t cls[128]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
    DWORD ex = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    wprintf(L"%sHWND=%p class=%s vis=%d rect=(%ld,%ld)-(%ld,%ld) style=0x%08lX ex=0x%08lX\n",
            prefix, hwnd, cls, IsWindowVisible(hwnd) ? 1 : 0,
            rc.left, rc.top, rc.right, rc.bottom, style, ex);
}

void desktop_dump_layout() {
    DesktopTarget t = desktop_discover(false);
    wprintf(L"Desktop layout : %s\n", desktop_layout_name(t.layout));
    if (t.progman) {
        print_hwnd_info(L"  Progman      : ", t.progman);
        HWND child = GetWindow(t.progman, GW_CHILD);
        int idx = 0;
        while (child && idx < 12) {
            wchar_t pfx[48]{};
            swprintf_s(pfx, L"    child[%d]   : ", idx);
            print_hwnd_info(pfx, child);
            child = GetWindow(child, GW_HWNDNEXT);
            ++idx;
        }
    }
    if (t.worker_w && t.worker_w != FindWindowExW(t.progman, nullptr, L"WorkerW", nullptr)) {
        print_hwnd_info(L"  SiblingWkrW  : ", t.worker_w);
    }
}

} // namespace lelive
