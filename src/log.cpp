// src/log.cpp
#include "log.h"
#include "config.h"

#include <cstdarg>
#include <cstdio>

namespace lelive {

static HANDLE g_log_file = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_log_cs;
static bool g_cs_init = false;
static bool g_enabled = false;

void log_init(bool enabled) {
    if (!g_cs_init) {
        InitializeCriticalSection(&g_log_cs);
        g_cs_init = true;
    }
    g_enabled = enabled;
    if (!enabled) return;

    wchar_t path[MAX_PATH * 2]{};
    if (!config_get_dir(path, ARRAYSIZE(path))) return;
    wcscat_s(path, L"\\lelive.log");

    g_log_file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void log_close() {
    if (g_cs_init) EnterCriticalSection(&g_log_cs);
    if (g_log_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_log_file);
        g_log_file = INVALID_HANDLE_VALUE;
    }
    g_enabled = false;
    if (g_cs_init) LeaveCriticalSection(&g_log_cs);
}

void log_msg(const wchar_t* fmt, ...) {
    if (!g_enabled || g_log_file == INVALID_HANDLE_VALUE) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);

    wchar_t body[1024]{};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(body, ARRAYSIZE(body), _TRUNCATE, fmt, ap);
    va_end(ap);

    wchar_t line[1152]{};
    int n = swprintf_s(line, L"[%02u:%02u:%02u.%03u] %s\r\n",
                       st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, body);
    if (n <= 0) return;

    char utf8[2304]{};
    int bytes = WideCharToMultiByte(CP_UTF8, 0, line, n, utf8, sizeof(utf8), nullptr, nullptr);
    if (bytes <= 0) return;

    EnterCriticalSection(&g_log_cs);
    DWORD written = 0;
    WriteFile(g_log_file, utf8, static_cast<DWORD>(bytes), &written, nullptr);
    LeaveCriticalSection(&g_log_cs);
}

} // namespace lelive
