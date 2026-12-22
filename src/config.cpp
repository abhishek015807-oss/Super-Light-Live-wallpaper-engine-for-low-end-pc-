// src/config.cpp
#include "config.h"

#include <shlobj.h>
#include <cstdio>
#include <cwctype>

namespace lelive {

static constexpr const wchar_t* kRunSubkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static constexpr const wchar_t* kRunValue = L"LE LIVE";

bool config_get_dir(wchar_t* out, size_t cap) {
    if (!out || cap < 16) return false;
    DWORD len = GetEnvironmentVariableW(L"APPDATA", out, static_cast<DWORD>(cap));
    if (len == 0 || len >= cap - 16) {
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, out))) {
            return false;
        }
    }
    if (wcscat_s(out, cap, L"\\lelive") != 0) return false;
    CreateDirectoryW(out, nullptr);
    return true;
}

bool config_get_ini_path(wchar_t* out, size_t cap) {
    if (!config_get_dir(out, cap)) return false;
    return wcscat_s(out, cap, L"\\config.ini") == 0;
}

static void write_int(const wchar_t* ini, const wchar_t* section, const wchar_t* key, int32_t value) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"%d", value);
    WritePrivateProfileStringW(section, key, buf, ini);
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

Settings config_load_active() {
    Settings s{};
    wchar_t ini[MAX_PATH * 2]{};
    if (!config_get_ini_path(ini, ARRAYSIZE(ini))) return s;

    GetPrivateProfileStringW(L"active", L"file", L"", s.file, ARRAYSIZE(s.file), ini);
    s.fps = clamp_i32(static_cast<int32_t>(GetPrivateProfileIntW(L"active", L"fps", 30, ini)), 1, 120);
    s.scale_pct = clamp_i32(static_cast<int32_t>(GetPrivateProfileIntW(L"active", L"scale_pct", 100, ini)), 25, 100);
    s.fit = clamp_i32(static_cast<int32_t>(GetPrivateProfileIntW(L"active", L"fit", 0, ini)), 0, 2);
    s.volume = clamp_i32(static_cast<int32_t>(GetPrivateProfileIntW(L"active", L"volume", 0, ini)), 0, 100);
    s.monitor = static_cast<int32_t>(GetPrivateProfileIntW(L"active", L"monitor", 0, ini));
    if (s.monitor < -1) s.monitor = 0;
    s.pause_fullscreen = GetPrivateProfileIntW(L"active", L"pause_fullscreen", 1, ini) ? 1 : 0;
    s.pause_maximized = GetPrivateProfileIntW(L"active", L"pause_maximized", 1, ini) ? 1 : 0;
    s.pause_battery = GetPrivateProfileIntW(L"active", L"pause_battery", 1, ini) ? 1 : 0;
    s.min_ram_mb = clamp_i32(static_cast<int32_t>(GetPrivateProfileIntW(L"active", L"min_ram_mb", 0, ini)), 0, 65536);
    s.debug = GetPrivateProfileIntW(L"active", L"debug", 0, ini) ? 1 : 0;
    return s;
}

bool config_save_active(const Settings& s) {
    wchar_t ini[MAX_PATH * 2]{};
    if (!config_get_ini_path(ini, ARRAYSIZE(ini))) return false;

    if (!WritePrivateProfileStringW(L"active", L"file", s.file, ini)) return false;
    write_int(ini, L"active", L"fps", clamp_i32(s.fps, 1, 120));
    write_int(ini, L"active", L"scale_pct", clamp_i32(s.scale_pct, 25, 100));
    write_int(ini, L"active", L"fit", clamp_i32(s.fit, 0, 2));
    write_int(ini, L"active", L"volume", clamp_i32(s.volume, 0, 100));
    write_int(ini, L"active", L"monitor", s.monitor < -1 ? 0 : s.monitor);
    write_int(ini, L"active", L"pause_fullscreen", s.pause_fullscreen ? 1 : 0);
    write_int(ini, L"active", L"pause_maximized", s.pause_maximized ? 1 : 0);
    write_int(ini, L"active", L"pause_battery", s.pause_battery ? 1 : 0);
    write_int(ini, L"active", L"min_ram_mb", clamp_i32(s.min_ram_mb, 0, 65536));
    write_int(ini, L"active", L"debug", s.debug ? 1 : 0);
    return true;
}

bool config_sanitize_preset_name(const wchar_t* name) {
    if (!name || !name[0]) return false;
    size_t len = 0;
    for (const wchar_t* p = name; *p; ++p) {
        if (++len > 64) return false;
        if (!(iswalnum(*p) || *p == L'-' || *p == L'_' || *p == L'.')) return false;
    }
    return true;
}

bool config_preset_set(const wchar_t* name, const wchar_t* file_path) {
    if (!config_sanitize_preset_name(name) || !file_path || !file_path[0]) return false;
    wchar_t ini[MAX_PATH * 2]{};
    if (!config_get_ini_path(ini, ARRAYSIZE(ini))) return false;
    return WritePrivateProfileStringW(L"presets", name, file_path, ini) != FALSE;
}

bool config_preset_get(const wchar_t* name, wchar_t* out, size_t cap) {
    if (!config_sanitize_preset_name(name) || !out || cap == 0) return false;
    out[0] = L'\0';
    wchar_t ini[MAX_PATH * 2]{};
    if (!config_get_ini_path(ini, ARRAYSIZE(ini))) return false;
    DWORD n = GetPrivateProfileStringW(L"presets", name, L"", out, static_cast<DWORD>(cap), ini);
    return n > 0;
}

bool config_preset_remove(const wchar_t* name) {
    if (!config_sanitize_preset_name(name)) return false;
    wchar_t ini[MAX_PATH * 2]{};
    if (!config_get_ini_path(ini, ARRAYSIZE(ini))) return false;
    return WritePrivateProfileStringW(L"presets", name, nullptr, ini) != FALSE;
}

std::vector<PresetEntry> config_preset_list() {
    std::vector<PresetEntry> entries;
    wchar_t ini[MAX_PATH * 2]{};
    if (!config_get_ini_path(ini, ARRAYSIZE(ini))) return entries;

    std::vector<wchar_t> buf(32768);
    DWORD n = GetPrivateProfileSectionW(L"presets", buf.data(), static_cast<DWORD>(buf.size()), ini);
    if (n == 0) return entries;

    const wchar_t* p = buf.data();
    while (*p) {
        std::wstring kv(p);
        size_t eq = kv.find(L'=');
        if (eq != std::wstring::npos && eq > 0) {
            entries.push_back({kv.substr(0, eq), kv.substr(eq + 1)});
        }
        p += wcslen(p) + 1;
    }
    return entries;
}

bool config_autostart_set(bool enable) {
    HKEY key = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, KEY_SET_VALUE, &key);
    if (rc != ERROR_SUCCESS) return false;

    if (!enable) {
        rc = RegDeleteValueW(key, kRunValue);
        RegCloseKey(key);
        return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
    }

    wchar_t exe[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (n == 0 || n >= ARRAYSIZE(exe)) {
        RegCloseKey(key);
        return false;
    }

    wchar_t cmd[MAX_PATH + 64]{};
    swprintf_s(cmd, L"\"%s\" --daemon --restore", exe);
    DWORD bytes = static_cast<DWORD>((wcslen(cmd) + 1) * sizeof(wchar_t));
    rc = RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd), bytes);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

bool config_autostart_get(bool* enabled_out) {
    if (!enabled_out) return false;
    *enabled_out = false;
    HKEY key = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, KEY_QUERY_VALUE, &key);
    if (rc != ERROR_SUCCESS) return false;

    DWORD type = 0;
    DWORD size = 0;
    rc = RegQueryValueExW(key, kRunValue, nullptr, &type, nullptr, &size);
    RegCloseKey(key);
    if (rc == ERROR_SUCCESS && type == REG_SZ && size > sizeof(wchar_t)) {
        *enabled_out = true;
    }
    return true;
}

bool normalize_file_path(const wchar_t* input, wchar_t* out, size_t cap) {
    if (!input || !input[0] || !out || cap == 0) return false;
    std::wstring clean(input);
    while (!clean.empty() && (clean.front() == L'"' || clean.front() == L' ')) clean.erase(clean.begin());
    while (!clean.empty() && (clean.back() == L'"' || clean.back() == L' ')) clean.pop_back();
    if (clean.empty()) return false;

    DWORD n = GetFullPathNameW(clean.c_str(), static_cast<DWORD>(cap), out, nullptr);
    return n > 0 && n < cap;
}

} // namespace lelive
