// src/main.cpp
#include "config.h"
#include "desktop.h"
#include "ipc.h"
#include "log.h"
#include "optimizer.h"
#include "renderer.h"
#include "watcher.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <psapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <new>
#include <vector>

namespace lelive {

static constexpr const wchar_t* kCtrlClass = L"LeLiveCtrlWnd";
static constexpr const wchar_t* kHostClass = L"LeLiveHostWnd";

static constexpr UINT WM_APP_IPC = WM_APP + 1;
static constexpr UINT WM_APP_MEDIA = WM_APP + 2;
static constexpr UINT WM_APP_EVAL_POWER = WM_APP + 3;

static constexpr UINT_PTR kTimerFrame = 1;
static constexpr UINT_PTR kTimerPower = 2;
static constexpr UINT_PTR kTimerReattach = 3;
static constexpr UINT_PTR kTimerTrim = 4;

struct IpcSyncPacket {
    volatile LONG refs = 2;
    IpcRequest req{};
    IpcResponse resp{};
    HANDLE done = nullptr;

    void release() {
        if (InterlockedDecrement(&refs) == 0) {
            if (done) CloseHandle(done);
            delete this;
        }
    }
};

struct DaemonState {
    HWND ctrl_hwnd = nullptr;
    UINT msg_taskbar_created = 0;
    HANDLE frame_timer = nullptr;

    DesktopTarget desktop{};
    std::vector<HWND> host_hwnds;
    std::vector<RECT> host_rects;

    Renderer renderer;
    PowerWatcher watcher;
    IpcServer ipc;

    Settings settings{};
    bool user_paused = false;
    uint32_t auto_pause_reason = kPauseNone;
    uint32_t current_frame_interval_ms = 0;
    bool trim_scheduled = false;
    bool quit_requested = false;
};

static DaemonState* g_daemon = nullptr;

static void query_memory_kb(uint32_t* ws_kb, uint32_t* priv_kb) {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        if (ws_kb) *ws_kb = static_cast<uint32_t>(pmc.WorkingSetSize / 1024);
        if (priv_kb) *priv_kb = static_cast<uint32_t>(pmc.PrivateUsage / 1024);
    }
}

static void trim_working_set() {
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

static void schedule_frame_timer(DaemonState* d, uint32_t interval_ms) {
    if (interval_ms == d->current_frame_interval_ms) return;
    d->current_frame_interval_ms = interval_ms;
    if (d->frame_timer) {
        if (interval_ms == 0) {
            CancelWaitableTimer(d->frame_timer);
        } else {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(interval_ms) * 10000LL;
            SetWaitableTimer(d->frame_timer, &due, static_cast<LONG>(interval_ms), nullptr, nullptr, FALSE);
        }
        return;
    }
    KillTimer(d->ctrl_hwnd, kTimerFrame);
    if (interval_ms != 0) {
        SetTimer(d->ctrl_hwnd, kTimerFrame, interval_ms, nullptr);
    }
}

static void fill_status(DaemonState* d, IpcResponse* resp) {
    MediaInfo mi = d->renderer.info();
    uint32_t reason = d->auto_pause_reason | (d->user_paused ? kPauseUser : 0);
    resp->ok = 1;
    resp->paused = (reason != 0) ? 1 : 0;
    resp->pause_reason = reason;
    resp->active_kind = static_cast<uint32_t>(mi.kind);
    resp->width = mi.width;
    resp->height = mi.height;
    resp->fps_cap = static_cast<uint32_t>(d->settings.fps);
    resp->actual_fps_x10 = mi.actual_fps_x10;
    resp->monitor_count = static_cast<uint32_t>(d->host_hwnds.size());
    resp->hw_decode = mi.hw_decode ? 1 : 0;
    resp->volume = d->settings.volume;
    resp->scale_pct = d->settings.scale_pct;
    query_memory_kb(&resp->working_set_kb, &resp->private_kb);
    wcscpy_s(resp->layout, desktop_layout_name(d->desktop.layout));
    wcscpy_s(resp->file, d->settings.file);
    wcscpy_s(resp->error, mi.last_error);
}

static void destroy_hosts(DaemonState* d) {
    d->renderer.clear_outputs();
    for (HWND h : d->host_hwnds) {
        if (h && IsWindow(h)) DestroyWindow(h);
    }
    d->host_hwnds.clear();
    d->host_rects.clear();
}

static bool rebuild_hosts(DaemonState* d) {
    destroy_hosts(d);

    d->desktop = desktop_discover(true);
    if (!d->desktop.parent) {
        log_msg(L"daemon: desktop parent not found");
        return false;
    }

    auto monitors = desktop_enum_monitors();
    if (monitors.empty()) return false;

    std::vector<RECT> chosen;
    if (d->settings.monitor < 0) {
        for (const auto& m : monitors) chosen.push_back(m.rect);
    } else {
        int idx = d->settings.monitor;
        if (idx >= static_cast<int>(monitors.size())) idx = 0;
        chosen.push_back(monitors[static_cast<size_t>(idx)].rect);
    }

    HINSTANCE inst = GetModuleHandleW(nullptr);
    for (const RECT& rc : chosen) {
        HWND h = CreateWindowExW(
            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kHostClass, L"LE LIVE",
            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
            0, 0, rc.right - rc.left, rc.bottom - rc.top,
            d->desktop.parent, nullptr, inst, nullptr);
        if (!h) {
            // Some builds reject CreateWindowExW with foreign parent directly; create popup then SetParent.
            h = CreateWindowExW(
                WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                kHostClass, L"LE LIVE",
                WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                nullptr, nullptr, inst, nullptr);
        }
        if (!h) {
            log_msg(L"daemon: CreateWindowExW host failed err=%lu", GetLastError());
            destroy_hosts(d);
            return false;
        }
        if (!desktop_attach_window(h, d->desktop, rc)) {
            DestroyWindow(h);
            destroy_hosts(d);
            return false;
        }
        d->host_hwnds.push_back(h);
        d->host_rects.push_back(rc);
    }

    if (!d->renderer.set_outputs(d->host_hwnds, d->host_rects, d->settings.scale_pct)) {
        destroy_hosts(d);
        return false;
    }
    return true;
}

static void apply_pause_state(DaemonState* d) {
    bool should_pause = d->user_paused || (d->auto_pause_reason != kPauseNone);
    bool was_paused = d->renderer.info().paused;
    d->renderer.set_paused(should_pause);

    if (should_pause) {
        schedule_frame_timer(d, 0);
        if (!was_paused && !d->trim_scheduled) {
            d->trim_scheduled = true;
            SetTimer(d->ctrl_hwnd, kTimerTrim, 2000, nullptr);
        }
    } else {
        if (d->trim_scheduled) {
            KillTimer(d->ctrl_hwnd, kTimerTrim);
            d->trim_scheduled = false;
        }
        if (was_paused || d->current_frame_interval_ms == 0) {
            uint32_t next_ms = d->renderer.tick();
            schedule_frame_timer(d, next_ms);
        }
    }
}

static void evaluate_power(DaemonState* d) {
    d->auto_pause_reason = d->watcher.evaluate(d->settings, d->host_rects, GetCurrentProcessId());
    apply_pause_state(d);
}

static bool apply_settings_and_load(DaemonState* d, const Settings& s, wchar_t* err, size_t err_cap) {
    if (wcsncmp(s.file, L"test:", 5) != 0) {
        DWORD attrs = GetFileAttributesW(s.file);
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            if (err) swprintf_s(err, err_cap, L"File not found: %s", s.file);
            return false;
        }
    }

    Settings prev = d->settings;
    bool need_hosts = d->host_hwnds.empty() ||
                      d->settings.monitor != s.monitor ||
                      d->settings.scale_pct != s.scale_pct;
    d->settings = s;
    if (need_hosts) {
        if (!rebuild_hosts(d)) {
            d->settings = prev;
            if (err) wcscpy_s(err, err_cap, L"Failed to attach desktop host window");
            return false;
        }
    }

    bool ok = d->renderer.load_media(d->settings, err, err_cap);
    if (!ok) {
        d->settings = prev;
        schedule_frame_timer(d, 0);
        return false;
    }

    config_save_active(d->settings);
    d->user_paused = false;
    if (d->trim_scheduled) {
        KillTimer(d->ctrl_hwnd, kTimerTrim);
        d->trim_scheduled = false;
    }
    evaluate_power(d);
    if (d->renderer.info().kind == ActiveKind::Video) {
        // Trim cold demuxer/MF startup pages shortly after video begins playing.
        d->trim_scheduled = true;
        SetTimer(d->ctrl_hwnd, kTimerTrim, 2500, nullptr);
    } else {
        trim_working_set();
    }
    return true;
}

static void handle_ipc_on_main_thread(DaemonState* d, const IpcRequest& req, IpcResponse* resp) {
    switch (req.cmd) {
    case IpcCommand::Ping:
        fill_status(d, resp);
        wcscpy_s(resp->message, L"pong");
        break;
    case IpcCommand::Status:
        fill_status(d, resp);
        break;
    case IpcCommand::Pause:
        d->user_paused = true;
        apply_pause_state(d);
        trim_working_set();
        fill_status(d, resp);
        wcscpy_s(resp->message, L"paused");
        break;
    case IpcCommand::Resume:
        d->user_paused = false;
        evaluate_power(d);
        fill_status(d, resp);
        wcscpy_s(resp->message, L"resumed");
        break;
    case IpcCommand::Set: {
        wchar_t err[256]{};
        if (apply_settings_and_load(d, req.settings, err, ARRAYSIZE(err))) {
            fill_status(d, resp);
            wcscpy_s(resp->message, L"ok");
        } else {
            resp->ok = 0;
            wcscpy_s(resp->message, err[0] ? err : L"load failed");
        }
        break;
    }
    case IpcCommand::Reload: {
        Settings cur = config_load_active();
        wchar_t err[256]{};
        if (cur.file[0] && apply_settings_and_load(d, cur, err, ARRAYSIZE(err))) {
            fill_status(d, resp);
            wcscpy_s(resp->message, L"reloaded");
        } else {
            resp->ok = 0;
            wcscpy_s(resp->message, err[0] ? err : L"no active file");
        }
        break;
    }
    case IpcCommand::Stop:
        resp->ok = 1;
        wcscpy_s(resp->message, L"stopping");
        d->quit_requested = true;
        PostMessageW(d->ctrl_hwnd, WM_CLOSE, 0, 0);
        break;
    }
}

static void ipc_callback(const IpcRequest& req, IpcResponse* resp, void* ctx) {
    auto* d = static_cast<DaemonState*>(ctx);
    if (!d || !d->ctrl_hwnd || !IsWindow(d->ctrl_hwnd)) {
        resp->ok = 0;
        wcscpy_s(resp->message, L"daemon not ready");
        return;
    }
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!done) {
        resp->ok = 0;
        wcscpy_s(resp->message, L"event alloc failed");
        return;
    }
    auto* pkt = new (std::nothrow) IpcSyncPacket();
    if (!pkt) {
        CloseHandle(done);
        resp->ok = 0;
        wcscpy_s(resp->message, L"out of memory");
        return;
    }
    pkt->req = req;
    pkt->resp.magic = kIpcMagic;
    pkt->done = done;

    if (!PostMessageW(d->ctrl_hwnd, WM_APP_IPC, 0, reinterpret_cast<LPARAM>(pkt))) {
        pkt->release();
        pkt->release();
        resp->ok = 0;
        wcscpy_s(resp->message, L"dispatch failed");
        return;
    }

    DWORD wait = WaitForSingleObject(pkt->done, 10000);
    if (wait == WAIT_OBJECT_0) {
        *resp = pkt->resp;
    } else {
        resp->ok = 0;
        wcscpy_s(resp->message, L"daemon timed out");
    }
    pkt->release();
}

static LRESULT CALLBACK host_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SIZE:
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static LRESULT CALLBACK ctrl_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    DaemonState* d = g_daemon;
    if (d && msg == d->msg_taskbar_created && d->msg_taskbar_created != 0) {
        log_msg(L"daemon: Explorer restarted, scheduling reattach");
        SetTimer(hwnd, kTimerReattach, 750, nullptr);
        return 0;
    }

    switch (msg) {
    case WM_APP_IPC: {
        auto* pkt = reinterpret_cast<IpcSyncPacket*>(lp);
        if (pkt) {
            if (d) {
                handle_ipc_on_main_thread(d, pkt->req, &pkt->resp);
            } else {
                pkt->resp.ok = 0;
                wcscpy_s(pkt->resp.message, L"daemon shutting down");
            }
            if (pkt->done) SetEvent(pkt->done);
            pkt->release();
        }
        return 0;
    }
    case WM_APP_MEDIA:
        if (d) {
            d->renderer.on_media_event(static_cast<DWORD>(wp), static_cast<DWORD_PTR>(lp));
            if (!d->user_paused && d->auto_pause_reason == kPauseNone) {
                uint32_t next_ms = d->renderer.tick();
                schedule_frame_timer(d, next_ms);
            }
        }
        return 0;
    case WM_APP_EVAL_POWER:
        if (d) evaluate_power(d);
        return 0;
    case WM_POWERBROADCAST:
        if (d && wp == PBT_APMPOWERSTATUSCHANGE) evaluate_power(d);
        return TRUE;
    case WM_WTSSESSION_CHANGE:
        if (d) {
            if (wp == WTS_SESSION_LOCK) d->watcher.set_session_locked(true);
            else if (wp == WTS_SESSION_UNLOCK) d->watcher.set_session_locked(false);
            else if (wp == WTS_REMOTE_CONNECT) d->watcher.set_remote_session(true);
            else if (wp == WTS_REMOTE_DISCONNECT) d->watcher.set_remote_session(false);
            evaluate_power(d);
        }
        return 0;
    case WM_DISPLAYCHANGE:
        if (d) {
            log_msg(L"daemon: WM_DISPLAYCHANGE, rebuilding hosts");
            SetTimer(hwnd, kTimerReattach, 300, nullptr);
        }
        return 0;
    case WM_TIMER:
        if (!d) return 0;
        if (wp == kTimerFrame) {
            if (!d->user_paused && d->auto_pause_reason == kPauseNone) {
                uint32_t next_ms = d->renderer.tick();
                schedule_frame_timer(d, next_ms);
            } else {
                schedule_frame_timer(d, 0);
            }
        } else if (wp == kTimerPower) {
            for (HWND h : d->host_hwnds) desktop_maintain_zorder(h, d->desktop);
            evaluate_power(d);
        } else if (wp == kTimerReattach) {
            KillTimer(hwnd, kTimerReattach);
            if (d->settings.file[0] && rebuild_hosts(d)) {
                wchar_t err[256]{};
                d->renderer.load_media(d->settings, err, ARRAYSIZE(err));
                evaluate_power(d);
            }
        } else if (wp == kTimerTrim) {
            KillTimer(hwnd, kTimerTrim);
            d->trim_scheduled = false;
            trim_working_set();
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static void enable_dpi_awareness() {
    using SetCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return;
    auto fn = reinterpret_cast<SetCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (fn) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

static int run_daemon(bool restore_last, bool debug) {
    // Detach any console if started via HKCU Run autostart.
    FreeConsole();
    enable_dpi_awareness();

    wchar_t mutex_name[128]{};
    ipc_mutex_name(mutex_name, ARRAYSIZE(mutex_name));
    HANDLE mutex = CreateMutexW(nullptr, TRUE, mutex_name);
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    log_init(debug);
    log_msg(L"daemon: starting pid=%lu restore=%d", GetCurrentProcessId(), restore_last ? 1 : 0);

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool com_ok = SUCCEEDED(hr);

    DaemonState d{};
    g_daemon = &d;
    d.msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc_ctrl{};
    wc_ctrl.cbSize = sizeof(wc_ctrl);
    wc_ctrl.lpfnWndProc = ctrl_wnd_proc;
    wc_ctrl.hInstance = inst;
    wc_ctrl.lpszClassName = kCtrlClass;
    RegisterClassExW(&wc_ctrl);

    WNDCLASSEXW wc_host{};
    wc_host.cbSize = sizeof(wc_host);
    wc_host.lpfnWndProc = host_wnd_proc;
    wc_host.hInstance = inst;
    wc_host.lpszClassName = kHostClass;
    wc_host.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc_host);

    d.ctrl_hwnd = CreateWindowExW(0, kCtrlClass, L"LE LIVE Daemon", 0,
                                  0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
    if (!d.ctrl_hwnd) {
        log_msg(L"daemon: failed to create ctrl hwnd err=%lu", GetLastError());
        g_daemon = nullptr;
        if (com_ok) CoUninitialize();
        log_close();
        CloseHandle(mutex);
        return 1;
    }

    WTSRegisterSessionNotification(d.ctrl_hwnd, NOTIFY_FOR_THIS_SESSION);

    if (!d.renderer.init(d.ctrl_hwnd, WM_APP_MEDIA)) {
        WTSUnRegisterSessionNotification(d.ctrl_hwnd);
        DestroyWindow(d.ctrl_hwnd);
        g_daemon = nullptr;
        if (com_ok) CoUninitialize();
        log_close();
        CloseHandle(mutex);
        return 1;
    }

    d.watcher.start(d.ctrl_hwnd, WM_APP_EVAL_POWER);
    SetTimer(d.ctrl_hwnd, kTimerPower, 1500, nullptr);

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    d.frame_timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!d.frame_timer) {
        d.frame_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    d.ipc.start(&ipc_callback, &d);

    if (restore_last) {
        Settings saved = config_load_active();
        if (saved.file[0]) {
            wchar_t err[256]{};
            apply_settings_and_load(&d, saved, err, ARRAYSIZE(err));
        }
    }

    bool running = true;
    MSG msg{};
    while (running) {
        DWORD wait = d.frame_timer
            ? MsgWaitForMultipleObjects(1, &d.frame_timer, FALSE, INFINITE, QS_ALLINPUT)
            : WAIT_OBJECT_0 + 1;

        if (d.frame_timer && wait == WAIT_OBJECT_0) {
            if (!d.user_paused && d.auto_pause_reason == kPauseNone) {
                uint32_t next_ms = d.renderer.tick();
                schedule_frame_timer(&d, next_ms);
            } else {
                schedule_frame_timer(&d, 0);
            }
        }

        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    KillTimer(d.ctrl_hwnd, kTimerPower);
    schedule_frame_timer(&d, 0);
    if (d.frame_timer) {
        CloseHandle(d.frame_timer);
        d.frame_timer = nullptr;
    }
    d.ipc.stop();
    d.watcher.stop();
    WTSUnRegisterSessionNotification(d.ctrl_hwnd);

    DesktopTarget target = d.desktop;
    d.renderer.shutdown();
    destroy_hosts(&d);
    desktop_restore_wallpaper(target);

    g_daemon = nullptr;
    if (com_ok) CoUninitialize();
    log_msg(L"daemon: exited cleanly");
    log_close();
    CloseHandle(mutex);
    return 0;
}

static bool spawn_daemon_detached(bool debug) {
    wchar_t exe[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (n == 0 || n >= ARRAYSIZE(exe)) return false;

    wchar_t cmd[MAX_PATH + 64]{};
    swprintf_s(cmd, L"\"%s\" --daemon%s", exe, debug ? L" --debug" : L"");

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    BOOL ok = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
                             nullptr, nullptr, &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    // Wait up to 4s for IPC pipe readiness.
    IpcRequest ping{};
    ping.cmd = IpcCommand::Ping;
    IpcResponse resp{};
    return ipc_send(ping, &resp, 4000);
}

static const wchar_t* active_kind_name(uint32_t kind) {
    switch (static_cast<ActiveKind>(kind)) {
    case ActiveKind::Video: return L"video";
    case ActiveKind::ImageStatic: return L"image (static)";
    case ActiveKind::ImageAnimated: return L"image (animated)";
    case ActiveKind::SolidTest: return L"test pattern";
    default: return L"none";
    }
}

static void print_status(const IpcResponse& r) {
    wchar_t reasons[128]{};
    pause_reason_to_text(r.pause_reason, reasons, ARRAYSIZE(reasons));
    wprintf(L"LE LIVE status : %s\n", r.paused ? L"PAUSED" : L"PLAYING");
    if (r.paused) wprintf(L"Pause reason   : %s\n", reasons);
    wprintf(L"File           : %s\n", r.file[0] ? r.file : L"(none)");
    wprintf(L"Kind           : %s (%ux%u)\n", active_kind_name(r.active_kind), r.width, r.height);
    wprintf(L"FPS            : %.1f / %u cap (scale %d%%, vol %d%%)\n",
            r.actual_fps_x10 / 10.0, r.fps_cap, r.scale_pct, r.volume);
    wprintf(L"HW decode path : %s\n", r.hw_decode ? L"DXGI/D3D11" : L"software");
    wprintf(L"Monitors       : %u\n", r.monitor_count);
    wprintf(L"Desktop layout : %s\n", r.layout);
    wprintf(L"RAM            : %.1f MB working set | %.1f MB private\n",
            r.working_set_kb / 1024.0, r.private_kb / 1024.0);
    if (r.error[0]) {
        wprintf(L"Last error     : %s\n", r.error);
    }
}

static void print_os_version() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return;
    auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (!fn) return;
    OSVERSIONINFOEXW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (fn(&vi) == 0) {
        wprintf(L"OS             : Windows %lu.%lu Build %lu\n",
                vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
    }
}

static void print_hw_decoders() {
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(mf_hr)) {
        wprintf(L"Media Foundation: unavailable (hr=0x%08lX)\n", mf_hr);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return;
    }

    struct CodecDef { const wchar_t* name; GUID subtype; };
    const CodecDef codecs[] = {
        { L"H.264", MFVideoFormat_H264 },
        { L"HEVC ", MFVideoFormat_HEVC },
        { L"VP9  ", MFVideoFormat_VP90 },
        { L"WMV3 ", MFVideoFormat_WMV3 },
    };
    wprintf(L"Decoders       :\n");
    for (const auto& c : codecs) {
        MFT_REGISTER_TYPE_INFO in_type{ MFMediaType_Video, c.subtype };
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(
            MFT_CATEGORY_VIDEO_DECODER,
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE |
            MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &in_type, nullptr, &acts, &count);
        UINT32 d3d_ok = 0;
        wchar_t first_name[128]{};
        if (SUCCEEDED(hr) && acts) {
            for (UINT32 i = 0; i < count; ++i) {
                if (!acts[i]) continue;
                if (!first_name[0]) {
                    UINT32 len = 0;
                    acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, first_name, ARRAYSIZE(first_name), &len);
                }
                UINT32 flags = 0;
                acts[i]->GetUINT32(MF_TRANSFORM_FLAGS_Attribute, &flags);
                if (flags & MFT_ENUM_FLAG_HARDWARE) {
                    ++d3d_ok;
                }
                acts[i]->Release();
            }
            CoTaskMemFree(acts);
        }
        if (count == 0) {
            wprintf(L"  %s        : missing (0 MFT)\n", c.name);
        } else if (d3d_ok > 0) {
            wprintf(L"  %s        : HW MFT (%u/%u) - %s\n", c.name, d3d_ok, count, first_name);
        } else {
            wprintf(L"  %s        : inbox/DXVA-capable (%u MFT) - %s\n", c.name, count, first_name);
        }
    }

    MFShutdown();
    if (SUCCEEDED(com_hr)) CoUninitialize();
}

static int run_doctor() {
    enable_dpi_awareness();
    wprintf(L"=== LE LIVE doctor ===\n");
    print_os_version();

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        wprintf(L"System RAM     : %.1f MB free / %.1f MB total\n",
                ms.ullAvailPhys / (1024.0 * 1024.0), ms.ullTotalPhys / (1024.0 * 1024.0));
    }

    SYSTEM_POWER_STATUS pwr{};
    if (GetSystemPowerStatus(&pwr)) {
        const wchar_t* ac = (pwr.ACLineStatus == 1) ? L"AC" : (pwr.ACLineStatus == 0 ? L"Battery" : L"Unknown");
        wprintf(L"Power          : %s | BatterySaver=%s\n", ac, pwr.SystemStatusFlag ? L"ON" : L"off");
    }

    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
        IDXGIAdapter1* adp = nullptr;
        if (SUCCEEDED(factory->EnumAdapters1(0, &adp)) && adp) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adp->GetDesc1(&desc))) {
                wprintf(L"GPU[0]         : %s (VRAM %.0f MB, Shared %.0f MB)\n",
                        desc.Description,
                        desc.DedicatedVideoMemory / (1024.0 * 1024.0),
                        desc.SharedSystemMemory / (1024.0 * 1024.0));
            }
            adp->Release();
        }
        factory->Release();
    }

    auto mons = desktop_enum_monitors();
    wprintf(L"Monitors       : %zu\n", mons.size());
    for (const auto& m : mons) {
        wprintf(L"  [%d] %s %ldx%ld @ (%ld,%ld) DPI=%u %s\n",
                m.index, m.device,
                m.rect.right - m.rect.left, m.rect.bottom - m.rect.top,
                m.rect.left, m.rect.top, m.dpi, m.primary ? L"(primary)" : L"");
    }

    desktop_dump_layout();
    print_hw_decoders();

    bool auto_on = false;
    config_autostart_get(&auto_on);
    wprintf(L"Autostart      : %s\n", auto_on ? L"on" : L"off");

    if (ipc_is_daemon_running()) {
        IpcRequest req{};
        req.cmd = IpcCommand::Status;
        IpcResponse resp{};
        if (ipc_send(req, &resp, 2000)) {
            wprintf(L"\n");
            print_status(resp);
        }
    } else {
        wprintf(L"Daemon         : not running\n");
    }
    return 0;
}

static bool parse_on_off(const wchar_t* s, int32_t* out) {
    if (_wcsicmp(s, L"on") == 0 || _wcsicmp(s, L"1") == 0 || _wcsicmp(s, L"true") == 0) {
        *out = 1;
        return true;
    }
    if (_wcsicmp(s, L"off") == 0 || _wcsicmp(s, L"0") == 0 || _wcsicmp(s, L"false") == 0) {
        *out = 0;
        return true;
    }
    return false;
}

static int parse_and_send_set(const wchar_t* raw_path, int argc, wchar_t** argv, int opt_start) {
    Settings s = config_load_active();
    s.debug = 0;

    if (wcsncmp(raw_path, L"test:", 5) == 0) {
        wcscpy_s(s.file, raw_path);
    } else if (!normalize_file_path(raw_path, s.file, ARRAYSIZE(s.file))) {
        fwprintf(stderr, L"Error: invalid path '%s'\n", raw_path);
        return 1;
    }

    for (int i = opt_start; i < argc; ++i) {
        const wchar_t* flag = argv[i];
        auto need_val = [&]() -> const wchar_t* {
            if (i + 1 >= argc) {
                fwprintf(stderr, L"Error: missing value for %s\n", flag);
                return nullptr;
            }
            return argv[++i];
        };

        if (wcscmp(flag, L"--fps") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            int n = _wtoi(v);
            if (n < 1 || n > 120) { fwprintf(stderr, L"Error: --fps must be 1..120\n"); return 1; }
            s.fps = n;
        } else if (wcscmp(flag, L"--scale") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            double f = _wtof(v);
            if (f > 0.0 && f <= 1.0) s.scale_pct = static_cast<int32_t>(f * 100.0 + 0.5);
            else s.scale_pct = static_cast<int32_t>(f + 0.5);
            if (s.scale_pct < 25 || s.scale_pct > 100) {
                fwprintf(stderr, L"Error: --scale must be 0.25..1.0 (or 25..100)\n");
                return 1;
            }
        } else if (wcscmp(flag, L"--fit") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            if (_wcsicmp(v, L"cover") == 0) s.fit = static_cast<int32_t>(FitMode::Cover);
            else if (_wcsicmp(v, L"contain") == 0) s.fit = static_cast<int32_t>(FitMode::Contain);
            else if (_wcsicmp(v, L"stretch") == 0) s.fit = static_cast<int32_t>(FitMode::Stretch);
            else { fwprintf(stderr, L"Error: --fit must be cover|contain|stretch\n"); return 1; }
        } else if (wcscmp(flag, L"--volume") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            int n = _wtoi(v);
            if (n < 0 || n > 100) { fwprintf(stderr, L"Error: --volume must be 0..100\n"); return 1; }
            s.volume = n;
        } else if (wcscmp(flag, L"--mute") == 0) {
            s.volume = 0;
        } else if (wcscmp(flag, L"--monitor") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            if (_wcsicmp(v, L"all") == 0) {
                s.monitor = -1;
            } else {
                wchar_t* endp = nullptr;
                long idx = wcstol(v, &endp, 10);
                if (!endp || *endp != L'\0' || idx < 0 || idx > 32) {
                    fwprintf(stderr, L"Error: --monitor must be 'all' or a non-negative monitor index\n");
                    return 1;
                }
                s.monitor = static_cast<int32_t>(idx);
            }
        } else if (wcscmp(flag, L"--pause-fullscreen") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            if (!parse_on_off(v, &s.pause_fullscreen)) { fwprintf(stderr, L"Error: expected on|off\n"); return 1; }
        } else if (wcscmp(flag, L"--pause-maximized") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            if (!parse_on_off(v, &s.pause_maximized)) { fwprintf(stderr, L"Error: expected on|off\n"); return 1; }
        } else if (wcscmp(flag, L"--pause-battery") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            if (!parse_on_off(v, &s.pause_battery)) { fwprintf(stderr, L"Error: expected on|off\n"); return 1; }
        } else if (wcscmp(flag, L"--min-ram-mb") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            s.min_ram_mb = _wtoi(v);
            if (s.min_ram_mb < 0) s.min_ram_mb = 0;
        } else if (wcscmp(flag, L"--debug") == 0) {
            s.debug = 1;
        } else {
            fwprintf(stderr, L"Error: unknown option '%s'\n", flag);
            return 1;
        }
    }

    if (!ipc_is_daemon_running()) {
        if (!spawn_daemon_detached(s.debug != 0)) {
            fwprintf(stderr, L"Error: failed to start LE LIVE daemon\n");
            return 1;
        }
    }

    IpcRequest req{};
    req.cmd = IpcCommand::Set;
    req.settings = s;
    IpcResponse resp{};
    if (!ipc_send(req, &resp, 8000)) {
        fwprintf(stderr, L"Error: daemon did not respond\n");
        return 1;
    }
    if (!resp.ok) {
        fwprintf(stderr, L"Error: %s\n", resp.message);
        return 1;
    }
    print_status(resp);
    return 0;
}

static bool g_is_console = false;
static bool g_ansi = false;

static void con_init() {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode)) return;
    g_is_console = true;
    if (SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        g_ansi = true;
    } else if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) {
        g_ansi = true;
    }
}

static void con_write(const wchar_t* s) {
    if (!s || !s[0]) return;
    if (g_is_console) {
        DWORD written = 0;
        WriteConsoleW(GetStdHandle(STD_OUTPUT_HANDLE), s, static_cast<DWORD>(wcslen(s)), &written, nullptr);
    } else {
        wprintf(L"%s", s);
    }
}

static void con_printf(const wchar_t* fmt, ...) {
    wchar_t buf[4096]{};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    con_write(buf);
}

static void con_clear() {
    if (!g_is_console) return;
    if (g_ansi) {
        con_write(L"\x1b[2J\x1b[H");
        return;
    }
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO csbi{};
    if (!GetConsoleScreenBufferInfo(h, &csbi)) return;
    DWORD cells = static_cast<DWORD>(csbi.dwSize.X) * static_cast<DWORD>(csbi.dwSize.Y);
    COORD home{0, 0};
    DWORD written = 0;
    FillConsoleOutputCharacterW(h, L' ', cells, home, &written);
    FillConsoleOutputAttribute(h, csbi.wAttributes, cells, home, &written);
    SetConsoleCursorPosition(h, home);
}

static void con_ensure_size(SHORT min_w, SHORT min_h) {
    if (!g_is_console) return;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO csbi{};
    if (!GetConsoleScreenBufferInfo(h, &csbi)) return;
    SHORT cur_w = static_cast<SHORT>(csbi.srWindow.Right - csbi.srWindow.Left + 1);
    SHORT cur_h = static_cast<SHORT>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
    SHORT target_w = cur_w < min_w ? min_w : cur_w;
    SHORT target_h = cur_h < min_h ? min_h : cur_h;
    if (csbi.dwSize.X < target_w || csbi.dwSize.Y < target_h) {
        COORD buf{
            csbi.dwSize.X < target_w ? target_w : csbi.dwSize.X,
            csbi.dwSize.Y < target_h ? target_h : csbi.dwSize.Y
        };
        SetConsoleScreenBufferSize(h, buf);
    }
    if (cur_w < target_w || cur_h < target_h) {
        SMALL_RECT win{0, 0, static_cast<SHORT>(target_w - 1), static_cast<SHORT>(target_h - 1)};
        SetConsoleWindowInfo(h, TRUE, &win);
    }
}

static size_t visible_width(const wchar_t* s) {
    size_t n = 0;
    bool in_esc = false;
    for (const wchar_t* p = s; *p; ++p) {
        if (in_esc) {
            if (*p == L'm' || *p == L'H' || *p == L'J') in_esc = false;
            continue;
        }
        if (*p == L'\x1b') {
            in_esc = true;
            continue;
        }
        ++n;
    }
    return n;
}

static void print_rgb_gradient_line(const wchar_t* line, int indent) {
    int len = static_cast<int>(wcslen(line));
    wchar_t out[4096]{};
    size_t pos = 0;
    for (int k = 0; k < indent && pos + 2 < ARRAYSIZE(out); ++k) out[pos++] = L' ';

    if (!g_ansi) {
        wcsncat_s(out, line, _TRUNCATE);
        wcscat_s(out, L"\n");
        con_write(out);
        return;
    }

    // Smooth horizontal gradient: electric cyan -> sky blue -> neon violet -> hot magenta
    struct RGB { int r, g, b; };
    static const RGB stops[4] = {
        {   0, 229, 255 },
        {  59, 130, 246 },
        { 168,  85, 247 },
        { 236,  72, 153 },
    };

    for (int i = 0; i < len; ++i) {
        wchar_t ch = line[i];
        if (ch == L' ') {
            if (pos + 2 < ARRAYSIZE(out)) out[pos++] = L' ';
            continue;
        }
        double t = (len > 1) ? static_cast<double>(i) / static_cast<double>(len - 1) : 0.0;
        double seg = t * 3.0;
        int idx = static_cast<int>(seg);
        if (idx >= 3) idx = 2;
        double frac = seg - idx;
        int r = static_cast<int>(stops[idx].r + (stops[idx + 1].r - stops[idx].r) * frac + 0.5);
        int g = static_cast<int>(stops[idx].g + (stops[idx + 1].g - stops[idx].g) * frac + 0.5);
        int b = static_cast<int>(stops[idx].b + (stops[idx + 1].b - stops[idx].b) * frac + 0.5);
        if (pos + 32 >= ARRAYSIZE(out)) break;
        int n = swprintf_s(out + pos, ARRAYSIZE(out) - pos, L"\x1b[1;38;2;%d;%d;%dm%lc", r, g, b, ch);
        if (n > 0) pos += static_cast<size_t>(n);
    }
    wcscat_s(out, L"\x1b[0m\n");
    con_write(out);
}

static void print_banner() {
    if (!g_is_console) {
        con_write(L"LE LIVE - ultra-light live wallpaper engine\n");
        return;
    }

    static const wchar_t* const kLogo[6] = {
        L"██╗     ███████╗    ██╗     ██╗██╗   ██╗███████╗",
        L"██║     ██╔════╝    ██║     ██║██║   ██║██╔════╝",
        L"██║     █████╗      ██║     ██║██║   ██║█████╗  ",
        L"██║     ██╔══╝      ██║     ██║╚██╗ ██╔╝██╔══╝  ",
        L"███████╗███████╗    ███████╗██║ ╚████╔╝ ███████╗",
        L"╚══════╝╚══════╝    ╚══════╝╚═╝  ╚═══╝  ╚══════╝",
    };

    con_write(L"\n");
    for (int i = 0; i < 6; ++i) {
        print_rgb_gradient_line(kLogo[i], 11);
    }
    print_rgb_gradient_line(L"━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━", 11);
    if (g_ansi) {
        con_write(L"           \x1b[38;2;148;163;184mULTRA-LIGHT LIVE WALLPAPER ENGINE  \x1b[38;2;71;85;105m|\x1b[38;2;56;189;248m  D3D11 + HW DECODE\x1b[38;2;71;85;105m  |\x1b[38;2;192;132;252m  v1.0\x1b[0m\n\n");
    } else {
        con_write(L"           ULTRA-LIGHT LIVE WALLPAPER ENGINE | D3D11 + HW DECODE | v1.0\n\n");
    }
}

static void print_box_top(const wchar_t* title) {
    static constexpr size_t kInner = 62;
    if (g_ansi) {
        con_write(L"   \x1b[38;2;56;189;248m╔══ ");
        con_printf(L"\x1b[1;38;2;226;232;240m%s\x1b[0;38;2;56;189;248m ", title);
    } else {
        con_printf(L"   +-- %s ", title);
    }
    size_t used = 4 + wcslen(title);
    for (size_t i = used; i < kInner; ++i) {
        con_write(g_is_console ? L"═" : L"-");
    }
    con_write(g_ansi ? L"╗\x1b[0m\n" : (g_is_console ? L"╗\n" : L"+\n"));
}

static void print_box_bottom() {
    static constexpr size_t kInner = 62;
    con_write(g_ansi ? L"   \x1b[38;2;56;189;248m╚" : (g_is_console ? L"   ╚" : L"   +"));
    for (size_t i = 0; i < kInner; ++i) {
        con_write(g_is_console ? L"═" : L"-");
    }
    con_write(g_ansi ? L"╝\x1b[0m\n" : (g_is_console ? L"╝\n" : L"+\n"));
}

static void print_box_line(const wchar_t* content) {
    static constexpr size_t kInner = 62;
    size_t vw = visible_width(content);
    con_write(g_ansi ? L"   \x1b[38;2;56;189;248m║\x1b[0m" : (g_is_console ? L"   ║" : L"   |"));
    con_write(content);
    for (size_t i = vw; i < kInner; ++i) con_write(L" ");
    con_write(g_ansi ? L"\x1b[38;2;56;189;248m║\x1b[0m\n" : (g_is_console ? L"║\n" : L"|\n"));
}

static void format_short_path(const wchar_t* path, wchar_t* out, size_t cap, size_t max_chars) {
    if (!path || !path[0]) {
        wcscpy_s(out, cap, L"(none)");
        return;
    }
    size_t len = wcslen(path);
    if (len <= max_chars) {
        wcscpy_s(out, cap, path);
        return;
    }
    const wchar_t* slash = wcsrchr(path, L'\\');
    if (slash && wcslen(slash + 1) + 4 <= max_chars) {
        swprintf_s(out, cap, L"...%s", slash);
        return;
    }
    size_t keep = max_chars > 3 ? max_chars - 3 : 0;
    swprintf_s(out, cap, L"...%s", path + (len - keep));
}

static void print_usage() {
    print_banner();
    con_write(
        L"Usage:\n"
        L"  lelive set <file|test:gradient> [options]\n"
        L"    --fps <1..120>                 Frame rate cap (default: 30)\n"
        L"    --scale <0.25..1.0|25..100>    Backbuffer scale (default: 1.0)\n"
        L"    --fit <cover|contain|stretch>  Aspect fit mode (default: cover)\n"
        L"    --volume <0..100> | --mute     Audio volume (default: 0 / muted)\n"
        L"    --monitor <all|0|1|...>        Target monitor (default: 0)\n"
        L"    --pause-fullscreen <on|off>    Pause on fullscreen app (default: on)\n"
        L"    --pause-maximized <on|off>     Pause on maximized window (default: on)\n"
        L"    --pause-battery <on|off>       Pause on battery/saver (default: on)\n"
        L"    --min-ram-mb <N>               Auto-pause below N MB free RAM (default: 0)\n"
        L"    --debug                        Enable log file in %APPDATA%\\lelive\\lelive.log\n"
        L"\n"
        L"  lelive optimize <video> [options]\n"
        L"    --profile <perfect|ultra|lite> Target preset (default: perfect)\n"
        L"    --out <output.mp4>             Output path (default: %APPDATA%\\lelive\\optimized)\n"
        L"    --max-width <N> --max-height <N> --fps <N>\n"
        L"    --apply                        Set optimized video as wallpaper immediately\n"
        L"\n"
        L"  lelive pause                     Pause immediately (0% CPU/GPU)\n"
        L"  lelive resume                    Resume playback\n"
        L"  lelive stop                      Stop daemon & restore desktop wallpaper\n"
        L"  lelive status                    Show active wallpaper, FPS & RAM\n"
        L"\n"
        L"  lelive add <name> <file>         Save a custom wallpaper preset\n"
        L"  lelive use <name> [options]      Load a saved preset\n"
        L"  lelive list                      List saved presets\n"
        L"  lelive rm <name>                 Remove a saved preset\n"
        L"\n"
        L"  lelive autostart <on|off>        Toggle Windows logon startup\n"
        L"  lelive doctor                    Check OS layout, GPU, monitors & HW decoders\n"
    );
}

static int send_simple(IpcCommand cmd) {
    if (!ipc_is_daemon_running()) {
        wprintf(L"LE LIVE daemon is not running.\n");
        return 1;
    }
    IpcRequest req{};
    req.cmd = cmd;
    IpcResponse resp{};
    if (!ipc_send(req, &resp, 5000)) {
        fwprintf(stderr, L"Error: failed to talk to daemon\n");
        return 1;
    }
    if (cmd == IpcCommand::Stop) {
        wprintf(L"LE LIVE stopped.\n");
    } else {
        print_status(resp);
    }
    return resp.ok ? 0 : 1;
}

static bool is_standalone_console() {
    DWORD pids[2]{};
    DWORD count = GetConsoleProcessList(pids, 2);
    return count == 1;
}

static bool read_line_trim(wchar_t* buf, size_t cap) {
    if (!buf || cap == 0) return false;
    buf[0] = L'\0';
    if (!fgetws(buf, static_cast<int>(cap), stdin)) return false;
    size_t len = wcslen(buf);
    while (len > 0 && (buf[len - 1] == L'\n' || buf[len - 1] == L'\r' ||
                       buf[len - 1] == L' ' || buf[len - 1] == L'\t')) {
        buf[--len] = L'\0';
    }
    size_t start = 0;
    while (buf[start] == L' ' || buf[start] == L'\t') ++start;
    if (start > 0) {
        memmove(buf, buf + start, (len - start + 1) * sizeof(wchar_t));
        len -= start;
    }
    if (len >= 2 && buf[0] == L'"' && buf[len - 1] == L'"') {
        buf[--len] = L'\0';
        memmove(buf, buf + 1, len * sizeof(wchar_t));
    }
    return true;
}

static void set_cursor_visible(bool visible) {
    if (!g_is_console) return;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_CURSOR_INFO cci{};
    if (GetConsoleCursorInfo(h, &cci)) {
        cci.bVisible = visible ? TRUE : FALSE;
        SetConsoleCursorInfo(h, &cci);
    }
}

enum class MenuKey {
    Up,
    Down,
    Enter,
    Back,
    Home,
    End,
    Digit,
};

static MenuKey read_menu_key(int* digit_out) {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (!g_is_console || !hIn || hIn == INVALID_HANDLE_VALUE) {
        return MenuKey::Back;
    }
    INPUT_RECORD ir{};
    DWORD read = 0;
    for (;;) {
        if (!ReadConsoleInputW(hIn, &ir, 1, &read) || read == 0) {
            return MenuKey::Back;
        }
        if (ir.EventType != KEY_EVENT || !ir.Event.KeyEvent.bKeyDown) continue;
        WORD vk = ir.Event.KeyEvent.wVirtualKeyCode;
        wchar_t ch = ir.Event.KeyEvent.uChar.UnicodeChar;
        if (vk == VK_UP || ch == L'k' || ch == L'K' || ch == L'w' || ch == L'W') return MenuKey::Up;
        if (vk == VK_DOWN || ch == L'j' || ch == L'J' || ch == L's' || ch == L'S') return MenuKey::Down;
        if (vk == VK_RETURN || vk == VK_SPACE) return MenuKey::Enter;
        if (vk == VK_ESCAPE || ch == L'q' || ch == L'Q') return MenuKey::Back;
        if (vk == VK_HOME) return MenuKey::Home;
        if (vk == VK_END) return MenuKey::End;
        if (ch >= L'0' && ch <= L'9') {
            if (digit_out) *digit_out = ch - L'0';
            return MenuKey::Digit;
        }
    }
}

static bool esc_pressed_nonblocking() {
    if (!g_is_console) return false;
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD avail = 0;
    if (!GetNumberOfConsoleInputEvents(hIn, &avail) || avail == 0) return false;
    INPUT_RECORD recs[16]{};
    DWORD read = 0;
    if (!ReadConsoleInputW(hIn, recs, std::min<DWORD>(avail, 16), &read)) return false;
    for (DWORD i = 0; i < read; ++i) {
        if (recs[i].EventType == KEY_EVENT && recs[i].Event.KeyEvent.bKeyDown &&
            recs[i].Event.KeyEvent.wVirtualKeyCode == VK_ESCAPE) {
            return true;
        }
    }
    return false;
}

static bool optimize_progress_cb(int pct, uint32_t src_w, uint32_t src_h,
                                 uint32_t dst_w, uint32_t dst_h, uint32_t dst_fps,
                                 double eta_sec, void*) {
    if (esc_pressed_nonblocking()) return false;
    static constexpr int kBarW = 28;
    int filled = (pct * kBarW) / 100;
    wchar_t bar[kBarW + 1]{};
    for (int i = 0; i < kBarW; ++i) {
        bar[i] = (i < filled) ? (g_is_console ? L'█' : L'#') : (g_is_console ? L'░' : L'-');
    }
    bar[kBarW] = L'\0';
    if (g_ansi) {
        con_printf(L"\r   \x1b[38;2;0;229;255m[%s]\x1b[0m \x1b[1;38;2;241;245;249m%3d%%\x1b[0m  \x1b[38;2;148;163;184m%ux%u -> %ux%u@%u  ETA %.0fs   \x1b[0m",
                   bar, pct, src_w, src_h, dst_w, dst_h, dst_fps, eta_sec);
    } else {
        con_printf(L"\r   [%s] %3d%%  %ux%u -> %ux%u@%u  ETA %.0fs   ",
                   bar, pct, src_w, src_h, dst_w, dst_h, dst_fps, eta_sec);
    }
    fflush(stdout);
    return true;
}

static void print_optimize_result(const OptimizeResult& res) {
    con_write(L"\n");
    if (res.cancelled) {
        con_write(g_ansi ? L"   \x1b[38;2;245;158;11mCancelled by user. Original file untouched.\x1b[0m\n"
                         : L"   Cancelled by user. Original file untouched.\n");
        return;
    }
    if (!res.ok) {
        con_printf(g_ansi ? L"   \x1b[38;2;244;63;94mOptimize failed: %s\x1b[0m\n"
                          : L"   Optimize failed: %s\n",
                   res.error[0] ? res.error : L"unknown error");
        return;
    }
    double src_mb = res.src_bytes / (1024.0 * 1024.0);
    double dst_mb = res.dst_bytes / (1024.0 * 1024.0);
    double saved_pct = (res.src_bytes > 0)
        ? (1.0 - static_cast<double>(res.dst_bytes) / static_cast<double>(res.src_bytes)) * 100.0
        : 0.0;

    if (g_ansi) {
        con_write(L"\n   \x1b[1;38;2;34;197;94mDONE!\x1b[0m\n");
        con_printf(L"   \x1b[38;2;148;163;184mVideo   :\x1b[0m %ux%u @ %.0ffps  ->  \x1b[38;2;0;229;255m%ux%u @ %ufps\x1b[0m (%u kbps, %s)\n",
                   res.src_w, res.src_h, res.src_fps,
                   res.dst_w, res.dst_h, res.dst_fps,
                   res.dst_bitrate_kbps,
                   res.used_hw_encode ? L"HW encode" : L"SW encode");
        con_printf(L"   \x1b[38;2;148;163;184mSize    :\x1b[0m %.2f MB  ->  \x1b[1;38;2;34;197;94m%.2f MB\x1b[0m  (%.0f%% %s, took %.1fs)\n",
                   src_mb, dst_mb, saved_pct >= 0 ? saved_pct : -saved_pct,
                   saved_pct >= 0 ? L"smaller" : L"larger", res.elapsed_sec);
        con_printf(L"   \x1b[38;2;148;163;184mSaved   :\x1b[0m %s\n", res.out_path);
    } else {
        con_printf(L"\n   DONE!\n");
        con_printf(L"   Video   : %ux%u @ %.0ffps -> %ux%u @ %ufps (%u kbps, %s)\n",
                   res.src_w, res.src_h, res.src_fps,
                   res.dst_w, res.dst_h, res.dst_fps,
                   res.dst_bitrate_kbps,
                   res.used_hw_encode ? L"HW encode" : L"SW encode");
        con_printf(L"   Size    : %.2f MB -> %.2f MB (%.0f%% %s, took %.1fs)\n",
                   src_mb, dst_mb, saved_pct >= 0 ? saved_pct : -saved_pct,
                   saved_pct >= 0 ? L"smaller" : L"larger", res.elapsed_sec);
        con_printf(L"   Saved   : %s\n", res.out_path);
    }
}

static int run_optimize_cli(const wchar_t* raw_path, int argc, wchar_t** argv, int opt_start) {
    wchar_t norm[MAX_PATH * 2]{};
    if (!normalize_file_path(raw_path, norm, ARRAYSIZE(norm))) {
        fwprintf(stderr, L"Error: invalid path '%s'\n", raw_path);
        return 1;
    }
    if (Renderer::is_image_ext(norm)) {
        fwprintf(stderr, L"Error: images do not need video optimization.\n");
        return 1;
    }

    OptimizeOptions opts{};
    bool apply_after = false;

    for (int i = opt_start; i < argc; ++i) {
        const wchar_t* flag = argv[i];
        auto need_val = [&]() -> const wchar_t* {
            if (i + 1 >= argc) {
                fwprintf(stderr, L"Error: missing value for %s\n", flag);
                return nullptr;
            }
            return argv[++i];
        };
        if (wcscmp(flag, L"--profile") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            if (_wcsicmp(v, L"perfect") == 0 || _wcsicmp(v, L"balanced") == 0) opts.profile = OptimizeProfile::Perfect;
            else if (_wcsicmp(v, L"ultra") == 0) opts.profile = OptimizeProfile::Ultra;
            else if (_wcsicmp(v, L"lite") == 0 || _wcsicmp(v, L"low") == 0) opts.profile = OptimizeProfile::Lite;
            else { fwprintf(stderr, L"Error: --profile must be perfect|ultra|lite\n"); return 1; }
        } else if (wcscmp(flag, L"--out") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            if (!normalize_file_path(v, opts.out_path, ARRAYSIZE(opts.out_path))) {
                fwprintf(stderr, L"Error: invalid output path\n");
                return 1;
            }
        } else if (wcscmp(flag, L"--max-width") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            opts.max_width = static_cast<uint32_t>(std::max(0, _wtoi(v)));
        } else if (wcscmp(flag, L"--max-height") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            opts.max_height = static_cast<uint32_t>(std::max(0, _wtoi(v)));
        } else if (wcscmp(flag, L"--fps") == 0) {
            const wchar_t* v = need_val(); if (!v) return 1;
            opts.target_fps = static_cast<uint32_t>(std::clamp(_wtoi(v), 1, 120));
        } else if (wcscmp(flag, L"--apply") == 0) {
            apply_after = true;
        } else {
            fwprintf(stderr, L"Error: unknown option '%s'\n", flag);
            return 1;
        }
    }

    VideoProbeInfo probe = optimize_probe_video(norm);
    if (!probe.ok) {
        fwprintf(stderr, L"Error: %s\n", probe.error[0] ? probe.error : L"cannot probe video");
        return 1;
    }

    con_printf(L"   Source  : %ux%u @ %.1ffps | %s | %.2f MB | %.1fs | audio=%s\n",
               probe.width, probe.height, probe.fps,
               probe.codec[0] ? probe.codec : L"Video",
               probe.file_bytes / (1024.0 * 1024.0), probe.duration_sec,
               probe.has_audio ? L"yes (stripped)" : L"none");
    con_printf(L"   Profile : %s (press Esc to cancel)\n\n", optimize_profile_name(opts.profile));

    OptimizeResult res = optimize_video(norm, opts, &optimize_progress_cb, nullptr);
    print_optimize_result(res);
    if (!res.ok) return 1;

    if (apply_after) {
        con_write(L"\n");
        wchar_t flag_fps[] = L"--fps";
        wchar_t fps_str[16]{};
        swprintf_s(fps_str, L"%u", res.dst_fps);
        wchar_t* fake_argv[] = { nullptr, nullptr, res.out_path, flag_fps, fps_str };
        return parse_and_send_set(res.out_path, 5, fake_argv, 3);
    }
    return 0;
}

static int pick_with_arrows(const wchar_t* title, const std::vector<std::wstring>& labels,
                            const std::vector<std::wstring>& hints, int initial = 0) {
    if (labels.empty()) return -1;
    int sel = std::clamp(initial, 0, static_cast<int>(labels.size()) - 1);
    set_cursor_visible(false);
    con_clear();
    for (;;) {
        if (g_ansi) con_write(L"\x1b[H");
        else con_clear();
        print_banner();
        print_box_top(title);
        for (size_t i = 0; i < labels.size(); ++i) {
            bool active = (static_cast<int>(i) == sel);
            wchar_t lbl[60]{};
            wcsncpy_s(lbl, labels[i].c_str(), 58);
            if (labels[i].size() > 58) wcscpy_s(lbl + 55, 4, L"...");
            wchar_t row[512]{};
            if (active) {
                if (g_ansi) {
                    swprintf_s(row, L"\x1b[48;2;20;52;86;1;38;2;0;229;255m > %-59s\x1b[0m", lbl);
                } else {
                    swprintf_s(row, L" > %-59s", lbl);
                }
            } else {
                if (g_ansi) {
                    swprintf_s(row, L"\x1b[38;2;203;213;225m   %-59s\x1b[0m", lbl);
                } else {
                    swprintf_s(row, L"   %-59s", lbl);
                }
            }
            print_box_line(row);
        }
        print_box_bottom();
        if (sel >= 0 && static_cast<size_t>(sel) < hints.size() && !hints[static_cast<size_t>(sel)].empty()) {
            con_printf(g_ansi ? L"\n   \x1b[38;2;148;163;184m%-62s\x1b[0m\n"
                              : L"\n   %-62s\n",
                       hints[static_cast<size_t>(sel)].c_str());
        }
        con_write(g_ansi ? L"\n   \x1b[38;2;100;116;139mUp/Down: move   Enter: select   Esc: back\x1b[0m"
                         : L"\n   Up/Down: move   Enter: select   Esc: back");

        int digit = -1;
        MenuKey k = read_menu_key(&digit);
        int count = static_cast<int>(labels.size());
        if (k == MenuKey::Up) sel = (sel + count - 1) % count;
        else if (k == MenuKey::Down) sel = (sel + 1) % count;
        else if (k == MenuKey::Home) sel = 0;
        else if (k == MenuKey::End) sel = count - 1;
        else if (k == MenuKey::Enter) {
            set_cursor_visible(true);
            return sel;
        } else if (k == MenuKey::Back) {
            set_cursor_visible(true);
            return -1;
        }
    }
}

static void pause_enter();

static void menu_action_optimize() {
    con_clear();
    print_banner();
    print_box_top(L"OPTIMIZE VIDEO");
    print_box_line(L"  Shrinks 4K/60fps/heavy videos into crisp, ultra-light H.264");
    print_box_line(L"  tuned for your monitor & PC. Original file is never changed.");
    print_box_bottom();
    con_write(L"\n   Drag & drop or paste video path (blank to cancel): ");
    fflush(stdout);

    wchar_t raw[MAX_PATH * 2]{};
    if (!read_line_trim(raw, ARRAYSIZE(raw)) || !raw[0]) return;
    wchar_t norm[MAX_PATH * 2]{};
    if (!normalize_file_path(raw, norm, ARRAYSIZE(norm))) {
        con_write(L"   Invalid path.\n");
        pause_enter();
        return;
    }
    if (Renderer::is_image_ext(norm)) {
        con_write(L"   Images already use ~0% CPU - no video optimization needed.\n");
        pause_enter();
        return;
    }

    VideoProbeInfo probe = optimize_probe_video(norm);
    if (!probe.ok) {
        con_printf(L"   Error: %s\n", probe.error[0] ? probe.error : L"cannot open video");
        pause_enter();
        return;
    }

    std::vector<std::wstring> profs = {
        L"Perfect  (monitor res <=1080p, 30fps, crisp ~6 Mbps)",
        L"Ultra    (monitor res <=1080p, 60fps, ~9 Mbps)",
        L"Lite     (720p, 24fps, ~2.4 Mbps - weakest PCs / 2GB RAM)",
    };
    wchar_t info_hint[160]{};
    swprintf_s(info_hint, L"Source: %ux%u @ %.1ffps | %s | %.1f MB | %.1fs",
               probe.width, probe.height, probe.fps,
               probe.codec[0] ? probe.codec : L"Video",
               probe.file_bytes / (1024.0 * 1024.0), probe.duration_sec);
    std::vector<std::wstring> hints = { info_hint, info_hint, info_hint };

    int pick = pick_with_arrows(L"OPTIMIZE PROFILE", profs, hints, 0);
    if (pick < 0) return;

    con_clear();
    print_banner();
    print_box_top(L"OPTIMIZING");
    wchar_t sf[64]{};
    format_short_path(norm, sf, ARRAYSIZE(sf), 50);
    wchar_t line[128]{};
    swprintf_s(line, L"  FILE  %s", sf);
    print_box_line(line);
    print_box_bottom();
    con_write(L"\n   Press Esc anytime to cancel...\n\n");

    OptimizeOptions opts{};
    opts.profile = static_cast<OptimizeProfile>(pick);
    OptimizeResult res = optimize_video(norm, opts, &optimize_progress_cb, nullptr);
    print_optimize_result(res);

    if (res.ok) {
        FlushConsoleInputBuffer(GetStdHandle(STD_INPUT_HANDLE));
        con_write(g_ansi ? L"\n   \x1b[1;38;2;0;229;255mApply this optimized wallpaper now? [Y/n]:\x1b[0m "
                         : L"\n   Apply this optimized wallpaper now? [Y/n]: ");
        fflush(stdout);
        wchar_t ans[32]{};
        if (read_line_trim(ans, ARRAYSIZE(ans))) {
            if (!ans[0] || ans[0] == L'y' || ans[0] == L'Y') {
                wchar_t flag_fps[] = L"--fps";
                wchar_t fps_str[16]{};
                swprintf_s(fps_str, L"%u", res.dst_fps);
                wchar_t* fake_argv[] = { nullptr, nullptr, res.out_path, flag_fps, fps_str };
                con_write(L"\n");
                parse_and_send_set(res.out_path, 5, fake_argv, 3);
            }
        }
    }
    pause_enter();
}

static void pause_enter() {
    FlushConsoleInputBuffer(GetStdHandle(STD_INPUT_HANDLE));
    if (g_ansi) {
        con_write(L"\n   \x1b[38;2;100;116;139mPress Enter to continue...\x1b[0m");
    } else {
        con_write(L"\n   Press Enter to continue...");
    }
    fflush(stdout);
    wchar_t tmp[64]{};
    fgetws(tmp, ARRAYSIZE(tmp), stdin);
}

static int run_interactive_menu() {
    SetConsoleTitleW(L"LE LIVE - Ultra-Light Live Wallpaper Engine");
    con_ensure_size(74, 32);

    struct MenuItem {
        const wchar_t* label;
        const wchar_t* hint;
        int r, g, b;
    };

    static const MenuItem kItems[] = {
        { L"Set wallpaper",           L"Drag & drop or paste any MP4 / GIF / PNG / JPG / WebP",   0, 229, 255 },
        { L"Optimize video",          L"Shrink 4K/60fps clips to crisp, ultra-light H.264",      236,  72, 153 },
        { L"Use saved preset",        L"Switch to one of your bookmarked wallpapers",              0, 229, 255 },
        { L"Save new preset",         L"Bookmark a wallpaper file by a short name",                0, 229, 255 },
        { L"Try test animation",      L"Launch built-in smooth gradient behind desktop icons",   192, 132, 252 },
        { L"Pause",                   L"Freeze rendering immediately (0% CPU / 0% GPU)",         245, 158,  11 },
        { L"Resume",                  L"Resume active live wallpaper",                            34, 197,  94 },
        { L"Stop & restore desktop",  L"Stop daemon and bring back normal Windows wallpaper",    244,  63,  94 },
        { L"Toggle autostart",        L"Start LE LIVE automatically when Windows signs in",      168,  85, 247 },
        { L"Doctor (PC & GPU check)", L"Show OS layout, GPU, monitors & video decoders",          56, 189, 248 },
        { L"Exit",                    L"Close menu (active wallpaper stays running)",            148, 163, 184 },
    };
    static constexpr int kCount = static_cast<int>(ARRAYSIZE(kItems));

    int sel = 0;
    bool full_clear = true;
    set_cursor_visible(false);

    for (;;) {
        if (full_clear || !g_ansi) {
            con_clear();
            full_clear = false;
        } else {
            con_write(L"\x1b[H");
        }
        print_banner();

        print_box_top(L"LIVE STATUS");
        if (ipc_is_daemon_running()) {
            IpcRequest req{};
            req.cmd = IpcCommand::Status;
            IpcResponse r{};
            if (ipc_send(req, &r, 1500) && r.ok) {
                wchar_t reasons[128]{};
                pause_reason_to_text(r.pause_reason, reasons, ARRAYSIZE(reasons));
                if (wcslen(reasons) > 46) {
                    wcscpy_s(reasons + 43, ARRAYSIZE(reasons) - 43, L"...");
                }
                wchar_t short_file[64]{};
                format_short_path(r.file, short_file, ARRAYSIZE(short_file), 50);

                wchar_t line1[256]{};
                if (r.paused) {
                    if (g_ansi) {
                        swprintf_s(line1, L"  \x1b[1;38;2;245;158;11m● PAUSED\x1b[0m  \x1b[38;2;253;224;71m(%s)\x1b[0m", reasons);
                    } else {
                        swprintf_s(line1, L"  * PAUSED (%s)", reasons);
                    }
                } else {
                    if (g_ansi) {
                        swprintf_s(line1, L"  \x1b[1;38;2;34;197;94m● PLAYING\x1b[0m  \x1b[38;2;148;163;184m[%s]\x1b[0m", active_kind_name(r.active_kind));
                    } else {
                        swprintf_s(line1, L"  * PLAYING [%s]", active_kind_name(r.active_kind));
                    }
                }
                print_box_line(line1);

                wchar_t line2[256]{};
                if (g_ansi) {
                    swprintf_s(line2, L"  \x1b[38;2;100;116;139mFILE\x1b[0m  \x1b[38;2;241;245;249m%s\x1b[0m", short_file);
                } else {
                    swprintf_s(line2, L"  FILE  %s", short_file);
                }
                print_box_line(line2);

                wchar_t line3[256]{};
                if (g_ansi) {
                    swprintf_s(line3,
                               L"  \x1b[38;2;100;116;139mRAM \x1b[0m  \x1b[38;2;56;189;248m%.1f MB WS\x1b[38;2;71;85;105m | \x1b[38;2;192;132;252m%.1f/%u FPS\x1b[38;2;71;85;105m | \x1b[38;2;34;197;94m%s\x1b[0m",
                               r.working_set_kb / 1024.0,
                               r.actual_fps_x10 / 10.0, r.fps_cap,
                               r.hw_decode ? L"DXGI/GPU" : L"SW");
                } else {
                    swprintf_s(line3, L"  RAM   %.1f MB WS | %.1f/%u FPS | %s",
                               r.working_set_kb / 1024.0,
                               r.actual_fps_x10 / 10.0, r.fps_cap,
                               r.hw_decode ? L"DXGI/GPU" : L"SW");
                }
                print_box_line(line3);
            } else {
                print_box_line(g_ansi ? L"  \x1b[38;2;245;158;11m● DAEMON BUSY\x1b[0m" : L"  * DAEMON BUSY");
            }
        } else {
            print_box_line(g_ansi ? L"  \x1b[38;2;148;163;184m○ STOPPED\x1b[0m  \x1b[38;2;100;116;139m- press Enter on Set wallpaper or Test\x1b[0m"
                                  : L"  o STOPPED - press Enter on Set wallpaper or Test");
        }
        print_box_bottom();
        con_write(L"\n");

        bool auto_on = false;
        config_autostart_get(&auto_on);

        print_box_top(L"ACTIONS");
        for (int i = 0; i < kCount; ++i) {
            bool active = (i == sel);
            wchar_t text[128]{};
            if (i == 8) {
                swprintf_s(text, L"%s  [%s]", kItems[i].label, auto_on ? L"ON" : L"OFF");
            } else if (i == 1) {
                swprintf_s(text, L"%s  [NEW]", kItems[i].label);
            } else {
                wcscpy_s(text, kItems[i].label);
            }

            wchar_t row[512]{};
            if (active) {
                if (g_ansi) {
                    swprintf_s(row,
                               L"\x1b[48;2;20;52;86;1;38;2;%d;%d;%dm  %lc %-57s\x1b[0m",
                               kItems[i].r, kItems[i].g, kItems[i].b, L'▸', text);
                } else {
                    swprintf_s(row, L" > %-59s", text);
                }
            } else {
                if (g_ansi) {
                    swprintf_s(row,
                               L"    \x1b[38;2;%d;%d;%dm%lc\x1b[0m \x1b[38;2;203;213;225m%-56s\x1b[0m",
                               kItems[i].r, kItems[i].g, kItems[i].b, L'•', text);
                } else {
                    swprintf_s(row, L"   %-59s", text);
                }
            }
            print_box_line(row);
        }
        print_box_bottom();

        con_printf(g_ansi ? L"\n   \x1b[38;2;148;163;184m%-62s\x1b[0m\n"
                          : L"\n   %-62s\n",
                   kItems[sel].hint);
        con_write(g_ansi ? L"   \x1b[38;2;100;116;139mUp/Down: move   Enter: open   Esc/Q: exit\x1b[0m   "
                         : L"   Up/Down: move   Enter: open   Esc/Q: exit   ");

        int digit = -1;
        MenuKey k = read_menu_key(&digit);
        if (k == MenuKey::Up) {
            sel = (sel + kCount - 1) % kCount;
            continue;
        }
        if (k == MenuKey::Down) {
            sel = (sel + 1) % kCount;
            continue;
        }
        if (k == MenuKey::Home) {
            sel = 0;
            continue;
        }
        if (k == MenuKey::End) {
            sel = kCount - 1;
            continue;
        }
        if (k == MenuKey::Back) {
            break;
        }
        if (k == MenuKey::Digit) {
            if (digit == 0) sel = 10;
            else if (digit >= 1 && digit <= 9) sel = digit - 1;
        }

        // Execute selected item.
        set_cursor_visible(true);
        full_clear = true;
        FlushConsoleInputBuffer(GetStdHandle(STD_INPUT_HANDLE));

        switch (sel) {
        case 0: { // Set wallpaper
            con_clear();
            print_banner();
            print_box_top(L"SET WALLPAPER");
            print_box_line(L"  Drag & drop or paste MP4 / MOV / WMV / GIF / PNG / JPG");
            print_box_bottom();
            con_write(L"\n   File path (blank to cancel): ");
            fflush(stdout);
            wchar_t path[MAX_PATH * 2]{};
            if (read_line_trim(path, ARRAYSIZE(path)) && path[0]) {
                wchar_t fps_buf[32]{};
                con_write(L"   FPS cap [Enter=30, or 15/24/30/60]: ");
                fflush(stdout);
                read_line_trim(fps_buf, ARRAYSIZE(fps_buf));
                con_write(L"\n");
                if (fps_buf[0]) {
                    wchar_t flag_fps[] = L"--fps";
                    wchar_t* fake_argv[] = { nullptr, nullptr, path, flag_fps, fps_buf };
                    parse_and_send_set(path, 5, fake_argv, 3);
                } else {
                    wchar_t* fake_argv[] = { nullptr, nullptr, path };
                    parse_and_send_set(path, 3, fake_argv, 3);
                }
                pause_enter();
            }
            break;
        }
        case 1: // Optimize video
            menu_action_optimize();
            break;
        case 2: { // Use saved preset
            auto list = config_preset_list();
            if (list.empty()) {
                con_clear();
                print_banner();
                con_write(L"\n   (no saved presets yet - use 'Save new preset')\n");
                pause_enter();
                break;
            }
            std::vector<std::wstring> labels, hints;
            for (const auto& e : list) {
                labels.push_back(e.name);
                wchar_t sf[64]{};
                format_short_path(e.file.c_str(), sf, ARRAYSIZE(sf), 58);
                hints.push_back(sf);
            }
            int idx = pick_with_arrows(L"SAVED PRESETS", labels, hints, 0);
            if (idx >= 0) {
                con_clear();
                print_banner();
                wchar_t path[MAX_PATH * 2]{};
                wcscpy_s(path, list[static_cast<size_t>(idx)].file.c_str());
                wchar_t* fake_argv[] = { nullptr, nullptr, path };
                parse_and_send_set(path, 3, fake_argv, 3);
                pause_enter();
            }
            break;
        }
        case 3: { // Save new preset
            con_clear();
            print_banner();
            wchar_t name[128]{};
            wchar_t path[MAX_PATH * 2]{};
            con_write(L"\n   Preset name (letters, digits, -, _, .): ");
            fflush(stdout);
            if (!read_line_trim(name, ARRAYSIZE(name)) || !name[0]) break;
            if (!config_sanitize_preset_name(name)) {
                con_write(L"   Invalid preset name.\n");
                pause_enter();
                break;
            }
            con_write(L"   File path (drag & drop): ");
            fflush(stdout);
            if (!read_line_trim(path, ARRAYSIZE(path)) || !path[0]) break;
            wchar_t norm[MAX_PATH * 2]{};
            if (!normalize_file_path(path, norm, ARRAYSIZE(norm))) {
                con_write(L"   Invalid path.\n");
                pause_enter();
                break;
            }
            DWORD attrs = GetFileAttributesW(norm);
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                con_printf(L"   File not found: %s\n", norm);
            } else if (config_preset_set(name, norm)) {
                con_printf(L"   Saved preset '%s' -> %s\n", name, norm);
            } else {
                con_write(L"   Failed to save preset.\n");
            }
            pause_enter();
            break;
        }
        case 4: { // Test animation
            con_clear();
            print_banner();
            wchar_t test[] = L"test:gradient";
            wchar_t* fake_argv[] = { nullptr, nullptr, test };
            parse_and_send_set(test, 3, fake_argv, 3);
            con_write(L"\n   Tip: minimize maximized windows to see behind desktop icons.\n");
            pause_enter();
            break;
        }
        case 5:
            con_clear();
            print_banner();
            send_simple(IpcCommand::Pause);
            pause_enter();
            break;
        case 6:
            con_clear();
            print_banner();
            send_simple(IpcCommand::Resume);
            pause_enter();
            break;
        case 7:
            con_clear();
            print_banner();
            send_simple(IpcCommand::Stop);
            pause_enter();
            break;
        case 8: {
            bool target = !auto_on;
            config_autostart_set(target);
            break; // instant refresh without requiring Enter!
        }
        case 9:
            con_clear();
            print_banner();
            run_doctor();
            pause_enter();
            break;
        case 10:
            set_cursor_visible(true);
            con_clear();
            return 0;
        }
        set_cursor_visible(false);
    }

    set_cursor_visible(true);
    con_clear();
    return 0;
}

} // namespace lelive

int wmain(int argc, wchar_t** argv) {
    using namespace lelive;

    if (argc >= 2 && wcscmp(argv[1], L"--daemon") == 0) {
        bool restore = false, debug = false;
        for (int i = 2; i < argc; ++i) {
            if (wcscmp(argv[i], L"--restore") == 0) restore = true;
            else if (wcscmp(argv[i], L"--debug") == 0) debug = true;
        }
        return run_daemon(restore, debug);
    }

    con_init();
    enable_dpi_awareness();

    if (argc < 2) {
        if (is_standalone_console()) {
            return run_interactive_menu();
        }
        print_usage();
        return 0;
    }

    const wchar_t* cmd = argv[1];
    if (_wcsicmp(cmd, L"help") == 0 || wcscmp(cmd, L"-h") == 0 || wcscmp(cmd, L"--help") == 0) {
        print_usage();
        return 0;
    }
    if (_wcsicmp(cmd, L"doctor") == 0) {
        return run_doctor();
    }
    if (_wcsicmp(cmd, L"set") == 0) {
        if (argc < 3) {
            fwprintf(stderr, L"Error: usage: lelive set <file> [options]\n");
            return 1;
        }
        return parse_and_send_set(argv[2], argc, argv, 3);
    }
    if (_wcsicmp(cmd, L"optimize") == 0) {
        if (argc < 3) {
            fwprintf(stderr, L"Error: usage: lelive optimize <video> [--profile perfect|ultra|lite] [--out <file>] [--apply]\n");
            return 1;
        }
        return run_optimize_cli(argv[2], argc, argv, 3);
    }
    if (_wcsicmp(cmd, L"use") == 0) {
        if (argc < 3) {
            fwprintf(stderr, L"Error: usage: lelive use <name> [options]\n");
            return 1;
        }
        wchar_t path[MAX_PATH * 2]{};
        if (!config_preset_get(argv[2], path, ARRAYSIZE(path))) {
            fwprintf(stderr, L"Error: preset '%s' not found\n", argv[2]);
            return 1;
        }
        return parse_and_send_set(path, argc, argv, 3);
    }
    if (_wcsicmp(cmd, L"pause") == 0) return send_simple(IpcCommand::Pause);
    if (_wcsicmp(cmd, L"resume") == 0) return send_simple(IpcCommand::Resume);
    if (_wcsicmp(cmd, L"stop") == 0) return send_simple(IpcCommand::Stop);
    if (_wcsicmp(cmd, L"status") == 0) return send_simple(IpcCommand::Status);
    if (_wcsicmp(cmd, L"reload") == 0) return send_simple(IpcCommand::Reload);

    if (_wcsicmp(cmd, L"add") == 0) {
        if (argc < 4) {
            fwprintf(stderr, L"Error: usage: lelive add <name> <file>\n");
            return 1;
        }
        if (!config_sanitize_preset_name(argv[2])) {
            fwprintf(stderr, L"Error: invalid preset name (use letters, digits, -, _, .)\n");
            return 1;
        }
        wchar_t norm[MAX_PATH * 2]{};
        if (!normalize_file_path(argv[3], norm, ARRAYSIZE(norm))) {
            fwprintf(stderr, L"Error: invalid path '%s'\n", argv[3]);
            return 1;
        }
        DWORD attrs = GetFileAttributesW(norm);
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            fwprintf(stderr, L"Error: file not found '%s'\n", norm);
            return 1;
        }
        if (!config_preset_set(argv[2], norm)) {
            fwprintf(stderr, L"Error: failed to save preset\n");
            return 1;
        }
        wprintf(L"Saved preset '%s' -> %s\n", argv[2], norm);
        return 0;
    }
    if (_wcsicmp(cmd, L"rm") == 0) {
        if (argc < 3) {
            fwprintf(stderr, L"Error: usage: lelive rm <name>\n");
            return 1;
        }
        if (!config_preset_remove(argv[2])) {
            fwprintf(stderr, L"Error: failed to remove preset '%s'\n", argv[2]);
            return 1;
        }
        wprintf(L"Removed preset '%s'\n", argv[2]);
        return 0;
    }
    if (_wcsicmp(cmd, L"list") == 0) {
        auto list = config_preset_list();
        if (list.empty()) {
            wprintf(L"(no presets saved yet - use: lelive add <name> <file>)\n");
            return 0;
        }
        for (const auto& e : list) {
            wprintf(L"  %-20s %s\n", e.name.c_str(), e.file.c_str());
        }
        return 0;
    }
    if (_wcsicmp(cmd, L"autostart") == 0) {
        if (argc < 3) {
            bool on = false;
            config_autostart_get(&on);
            wprintf(L"Autostart: %s\n", on ? L"on" : L"off");
            return 0;
        }
        int32_t enable = 0;
        if (!parse_on_off(argv[2], &enable)) {
            fwprintf(stderr, L"Error: usage: lelive autostart <on|off>\n");
            return 1;
        }
        if (!config_autostart_set(enable != 0)) {
            fwprintf(stderr, L"Error: failed to update autostart registry entry\n");
            return 1;
        }
        wprintf(L"Autostart: %s\n", enable ? L"on" : L"off");
        return 0;
    }

    // Support dragging a wallpaper file directly onto lelive.exe in Explorer.
    DWORD attrs = GetFileAttributesW(cmd);
    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        int rc = parse_and_send_set(cmd, argc, argv, 2);
        if (is_standalone_console()) {
            pause_enter();
        }
        return rc;
    }

    fwprintf(stderr, L"Error: unknown command '%s'\n\n", cmd);
    print_usage();
    if (is_standalone_console()) {
        pause_enter();
    }
    return 1;
}
