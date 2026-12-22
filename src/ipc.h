// src/ipc.h
#pragma once

#include "config.h"
#include <windows.h>
#include <cstdint>

namespace lelive {

static constexpr uint32_t kIpcMagic = 0x4C454C31u; // "LEL1"

enum class IpcCommand : uint32_t {
    Ping = 0,
    Set = 1,
    Pause = 2,
    Resume = 3,
    Stop = 4,
    Status = 5,
    Reload = 6,
};

enum class ActiveKind : uint32_t {
    None = 0,
    Video = 1,
    ImageStatic = 2,
    ImageAnimated = 3,
    SolidTest = 4,
};

struct IpcRequest {
    uint32_t magic = kIpcMagic;
    IpcCommand cmd = IpcCommand::Ping;
    Settings settings{};
};

struct IpcResponse {
    uint32_t magic = kIpcMagic;
    int32_t ok = 0;
    uint32_t paused = 0;
    uint32_t pause_reason = 0;
    uint32_t active_kind = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_cap = 0;
    uint32_t actual_fps_x10 = 0;
    uint32_t monitor_count = 0;
    uint32_t working_set_kb = 0;
    uint32_t private_kb = 0;
    uint32_t hw_decode = 0;
    int32_t volume = 0;
    int32_t scale_pct = 100;
    wchar_t layout[64]{};
    wchar_t file[MAX_PATH * 2]{};
    wchar_t message[256]{};
    wchar_t error[128]{};
};

void ipc_pipe_name(wchar_t* out, size_t cap);
void ipc_mutex_name(wchar_t* out, size_t cap);

bool ipc_is_daemon_running();
bool ipc_send(const IpcRequest& req, IpcResponse* resp_out, DWORD timeout_ms = 5000);

using IpcHandlerFn = void (*)(const IpcRequest& req, IpcResponse* resp, void* ctx);

class IpcServer {
public:
    IpcServer() = default;
    ~IpcServer();

    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    bool start(IpcHandlerFn handler, void* ctx);
    void stop();

private:
    static DWORD WINAPI thread_proc(LPVOID param);
    void run();

    HANDLE thread_ = nullptr;
    HANDLE stop_event_ = nullptr;
    IpcHandlerFn handler_ = nullptr;
    void* ctx_ = nullptr;
    volatile LONG stopping_ = 0;
};

} // namespace lelive
