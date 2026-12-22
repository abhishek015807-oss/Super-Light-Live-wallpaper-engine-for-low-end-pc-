// src/watcher.h
#pragma once

#include "config.h"
#include <windows.h>
#include <cstdint>
#include <vector>

namespace lelive {

enum PauseReason : uint32_t {
    kPauseNone       = 0,
    kPauseUser       = 1u << 0,
    kPauseFullscreen = 1u << 1,
    kPauseMaximized  = 1u << 2,
    kPauseLocked     = 1u << 3,
    kPauseBattery    = 1u << 4,
    kPauseLowRam     = 1u << 5,
    kPauseRemote     = 1u << 6,
};

void pause_reason_to_text(uint32_t mask, wchar_t* out, size_t cap);

class PowerWatcher {
public:
    PowerWatcher() = default;
    ~PowerWatcher();

    PowerWatcher(const PowerWatcher&) = delete;
    PowerWatcher& operator=(const PowerWatcher&) = delete;

    void start(HWND notify_hwnd, UINT notify_msg);
    void stop();

    void set_session_locked(bool locked) { session_locked_ = locked; }
    void set_remote_session(bool remote) { remote_session_ = remote; }

    uint32_t evaluate(const Settings& s, const std::vector<RECT>& target_rects, DWORD self_pid) const;

private:
    static void CALLBACK winevent_proc(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);

    HWINEVENTHOOK hook_fg_ = nullptr;
    HWINEVENTHOOK hook_move_ = nullptr;
    bool session_locked_ = false;
    bool remote_session_ = false;
};

} // namespace lelive
