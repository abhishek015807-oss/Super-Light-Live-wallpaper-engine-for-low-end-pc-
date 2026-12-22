// src/watcher.cpp
#include "watcher.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <cstdio>

namespace lelive {

static HWND g_notify_hwnd = nullptr;
static UINT g_notify_msg = 0;

void pause_reason_to_text(uint32_t mask, wchar_t* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = L'\0';
    if (mask == kPauseNone) {
        wcscpy_s(out, cap, L"none");
        return;
    }
    auto add = [&](const wchar_t* label) {
        if (out[0]) wcscat_s(out, cap, L", ");
        wcscat_s(out, cap, label);
    };
    if (mask & kPauseUser) add(L"user");
    if (mask & kPauseFullscreen) add(L"fullscreen");
    if (mask & kPauseMaximized) add(L"maximized");
    if (mask & kPauseLocked) add(L"locked");
    if (mask & kPauseRemote) add(L"rdp");
    if (mask & kPauseBattery) add(L"battery");
    if (mask & kPauseLowRam) add(L"low-ram");
}

void CALLBACK PowerWatcher::winevent_proc(HWINEVENTHOOK, DWORD, HWND, LONG idObject, LONG, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW) return;
    if (g_notify_hwnd && IsWindow(g_notify_hwnd) && g_notify_msg != 0) {
        PostMessageW(g_notify_hwnd, g_notify_msg, 0, 0);
    }
}

PowerWatcher::~PowerWatcher() {
    stop();
}

void PowerWatcher::start(HWND notify_hwnd, UINT notify_msg) {
    stop();
    g_notify_hwnd = notify_hwnd;
    g_notify_msg = notify_msg;
    remote_session_ = GetSystemMetrics(SM_REMOTESESSION) != 0;

    hook_fg_ = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, &PowerWatcher::winevent_proc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    hook_move_ = SetWinEventHook(
        EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MINIMIZEEND,
        nullptr, &PowerWatcher::winevent_proc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
}

void PowerWatcher::stop() {
    if (hook_fg_) {
        UnhookWinEvent(hook_fg_);
        hook_fg_ = nullptr;
    }
    if (hook_move_) {
        UnhookWinEvent(hook_move_);
        hook_move_ = nullptr;
    }
    g_notify_hwnd = nullptr;
    g_notify_msg = 0;
}

static bool is_ignored_shell_class(HWND hwnd) {
    wchar_t cls[96]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0) return true;
    static const wchar_t* const kIgnored[] = {
        L"Progman",
        L"WorkerW",
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"NotifyIconOverflowWindow",
        L"TopLevelWindowForOverflowXamlIsland",
        L"Windows.UI.Core.CoreWindow",
        L"MultitaskingViewFrame",
        L"ForegroundStaging",
    };
    for (const wchar_t* ig : kIgnored) {
        if (wcscmp(cls, ig) == 0) return true;
    }
    return false;
}

static bool is_cloaked(HWND hwnd) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

static bool get_frame_rect(HWND hwnd, RECT* out) {
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, out, sizeof(RECT)))) {
        return true;
    }
    return GetWindowRect(hwnd, out) != FALSE;
}

static bool covers_monitor(const RECT& win, const RECT& mon, int tol) {
    return win.left <= mon.left + tol &&
           win.top <= mon.top + tol &&
           win.right >= mon.right - tol &&
           win.bottom >= mon.bottom - tol;
}

struct EnumOccCtx {
    DWORD self_pid = 0;
    const std::vector<RECT>* monitors = nullptr;
    std::vector<uint8_t> covered;
    bool check_maximized = false;
    bool check_fullscreen = false;
    bool any_fullscreen = false;
};

static BOOL CALLBACK enum_occlusion_cb(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EnumOccCtx*>(lparam);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->self_pid) return TRUE;

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return TRUE;

    if (is_cloaked(hwnd)) return TRUE;
    if (is_ignored_shell_class(hwnd)) return TRUE;

    RECT wr{};
    if (!get_frame_rect(hwnd, &wr)) return TRUE;
    int ww = wr.right - wr.left;
    int wh = wr.bottom - wr.top;
    if (ww < 100 || wh < 100) return TRUE;

    bool is_zoomed = IsZoomed(hwnd) != FALSE;
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    bool borderless = (style & WS_CAPTION) == 0;

    for (size_t i = 0; i < ctx->monitors->size(); ++i) {
        const RECT& mon = (*ctx->monitors)[i];
        if (ctx->check_fullscreen && borderless && covers_monitor(wr, mon, 2)) {
            ctx->any_fullscreen = true;
            ctx->covered[i] = 1;
        } else if (ctx->check_maximized && (is_zoomed || covers_monitor(wr, mon, 12))) {
            // Allow taskbar gap at bottom/sides for normal maximized windows,
            // while ignoring 1px invisible DWM shadow bleed from another monitor.
            int mon_w = mon.right - mon.left;
            int mon_h = mon.bottom - mon.top;
            if (mon_w <= 0 || mon_h <= 0) continue;
            int ov_l = wr.left > mon.left ? wr.left : mon.left;
            int ov_t = wr.top > mon.top ? wr.top : mon.top;
            int ov_r = wr.right < mon.right ? wr.right : mon.right;
            int ov_b = wr.bottom < mon.bottom ? wr.bottom : mon.bottom;
            if (ov_r > ov_l && ov_b > ov_t) {
                double frac = static_cast<double>(ov_r - ov_l) * static_cast<double>(ov_b - ov_t) /
                              (static_cast<double>(mon_w) * static_cast<double>(mon_h));
                if ((is_zoomed && frac >= 0.50) || frac >= 0.90) {
                    ctx->covered[i] = 1;
                }
            }
        }
    }

    bool all_covered = true;
    for (uint8_t c : ctx->covered) {
        if (!c) { all_covered = false; break; }
    }
    return all_covered ? FALSE : TRUE;
}

uint32_t PowerWatcher::evaluate(const Settings& s, const std::vector<RECT>& target_rects, DWORD self_pid) const {
    uint32_t reason = kPauseNone;

    if (session_locked_) reason |= kPauseLocked;
    if (remote_session_) reason |= kPauseRemote;

    if (s.pause_battery) {
        SYSTEM_POWER_STATUS pwr{};
        if (GetSystemPowerStatus(&pwr)) {
            // ACLineStatus == 0 means running on battery (255 = unknown/desktop).
            if (pwr.ACLineStatus == 0 || pwr.SystemStatusFlag == 1) {
                reason |= kPauseBattery;
            }
        }
    }

    if (s.min_ram_mb > 0) {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            uint64_t avail_mb = ms.ullAvailPhys / (1024ULL * 1024ULL);
            if (avail_mb < static_cast<uint64_t>(s.min_ram_mb)) {
                reason |= kPauseLowRam;
            }
        }
    }

    if (s.pause_fullscreen) {
        QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
        if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
            if (quns == QUNS_RUNNING_D3D_FULL_SCREEN) {
                reason |= kPauseFullscreen;
            }
        }
    }

    if ((s.pause_fullscreen || s.pause_maximized) && !target_rects.empty()) {
        EnumOccCtx ctx{};
        ctx.self_pid = self_pid;
        ctx.monitors = &target_rects;
        ctx.covered.assign(target_rects.size(), 0);
        ctx.check_fullscreen = s.pause_fullscreen != 0;
        ctx.check_maximized = s.pause_maximized != 0;
        EnumWindows(enum_occlusion_cb, reinterpret_cast<LPARAM>(&ctx));

        if (ctx.any_fullscreen) {
            reason |= kPauseFullscreen;
        }
        if (s.pause_maximized) {
            bool all_covered = true;
            for (uint8_t c : ctx.covered) {
                if (!c) { all_covered = false; break; }
            }
            if (all_covered) reason |= kPauseMaximized;
        }
    }

    return reason;
}

} // namespace lelive
