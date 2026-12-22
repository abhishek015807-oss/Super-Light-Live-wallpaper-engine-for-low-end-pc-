// src/ipc.cpp
#include "ipc.h"
#include "log.h"

#include <cstdio>

namespace lelive {

static DWORD current_session_id() {
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    return sid;
}

void ipc_pipe_name(wchar_t* out, size_t cap) {
    swprintf_s(out, cap, L"\\\\.\\pipe\\lelive_s%lu", current_session_id());
}

void ipc_mutex_name(wchar_t* out, size_t cap) {
    swprintf_s(out, cap, L"Local\\lelive_daemon_s%lu", current_session_id());
}

bool ipc_is_daemon_running() {
    wchar_t name[128]{};
    ipc_mutex_name(name, ARRAYSIZE(name));
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (h) {
        CloseHandle(h);
        return true;
    }
    return false;
}

bool ipc_send(const IpcRequest& req, IpcResponse* resp_out, DWORD timeout_ms) {
    wchar_t pipe_name[128]{};
    ipc_pipe_name(pipe_name, ARRAYSIZE(pipe_name));

    DWORD start = GetTickCount();
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (;;) {
        pipe = CreateFileW(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) break;
        DWORD err = GetLastError();
        if (err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND) return false;
        if (GetTickCount() - start >= timeout_ms) return false;
        if (err == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(pipe_name, 200);
        } else {
            Sleep(50);
        }
    }

    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);

    DWORD written = 0;
    BOOL ok = WriteFile(pipe, &req, sizeof(req), &written, nullptr);
    if (!ok || written != sizeof(req)) {
        CloseHandle(pipe);
        return false;
    }

    IpcResponse resp{};
    DWORD read = 0;
    ok = ReadFile(pipe, &resp, sizeof(resp), &read, nullptr);
    CloseHandle(pipe);
    if (!ok || read != sizeof(resp) || resp.magic != kIpcMagic) return false;

    if (resp_out) *resp_out = resp;
    return true;
}

IpcServer::~IpcServer() {
    stop();
}

bool IpcServer::start(IpcHandlerFn handler, void* ctx) {
    handler_ = handler;
    ctx_ = ctx;
    stopping_ = 0;
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) return false;
    thread_ = CreateThread(nullptr, 0, &IpcServer::thread_proc, this, 0, nullptr);
    if (!thread_) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
        return false;
    }
    return true;
}

void IpcServer::stop() {
    if (InterlockedExchange(&stopping_, 1) == 1) return;
    if (stop_event_) SetEvent(stop_event_);

    // Wake blocking ConnectNamedPipe if waiting.
    wchar_t pipe_name[128]{};
    ipc_pipe_name(pipe_name, ARRAYSIZE(pipe_name));
    HANDLE wake = CreateFileW(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (wake != INVALID_HANDLE_VALUE) {
        CloseHandle(wake);
    }

    if (thread_) {
        WaitForSingleObject(thread_, 2000);
        CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stop_event_) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

DWORD WINAPI IpcServer::thread_proc(LPVOID param) {
    static_cast<IpcServer*>(param)->run();
    return 0;
}

void IpcServer::run() {
    wchar_t pipe_name[128]{};
    ipc_pipe_name(pipe_name, ARRAYSIZE(pipe_name));

    while (!stopping_) {
        DWORD pipe_mode = PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;
        HANDLE pipe = CreateNamedPipeW(
            pipe_name,
            PIPE_ACCESS_DUPLEX,
            pipe_mode,
            4,
            sizeof(IpcResponse),
            sizeof(IpcRequest),
            2000,
            nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            log_msg(L"ipc: CreateNamedPipeW failed err=%lu", GetLastError());
            if (WaitForSingleObject(stop_event_, 200) == WAIT_OBJECT_0) break;
            continue;
        }

        BOOL connected = ConnectNamedPipe(pipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (stopping_) {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            break;
        }

        if (connected) {
            IpcRequest req{};
            DWORD read = 0;
            if (ReadFile(pipe, &req, sizeof(req), &read, nullptr) &&
                read == sizeof(req) &&
                req.magic == kIpcMagic) {
                IpcResponse resp{};
                resp.magic = kIpcMagic;
                if (handler_) {
                    handler_(req, &resp, ctx_);
                }
                DWORD written = 0;
                WriteFile(pipe, &resp, sizeof(resp), &written, nullptr);
                FlushFileBuffers(pipe);
            }
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(pipe);
    }
}

} // namespace lelive
