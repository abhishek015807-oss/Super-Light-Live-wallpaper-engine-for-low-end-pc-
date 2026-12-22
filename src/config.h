// src/config.h
#pragma once

#include <windows.h>
#include <cstdint>
#include <vector>
#include <string>

namespace lelive {

enum class FitMode : int32_t {
    Cover = 0,
    Contain = 1,
    Stretch = 2,
};

struct Settings {
    wchar_t file[MAX_PATH * 2]{};
    int32_t fps = 30;               // 15, 24, 30, 60 (clamped 1..120)
    int32_t scale_pct = 100;        // 25..100
    int32_t fit = static_cast<int32_t>(FitMode::Cover);
    int32_t volume = 0;             // 0..100 (0 = muted)
    int32_t monitor = 0;            // -1 = all, 0..N = monitor index
    int32_t pause_fullscreen = 1;   // 0/1
    int32_t pause_maximized = 1;    // 0/1
    int32_t pause_battery = 1;      // 0/1
    int32_t min_ram_mb = 0;         // 0 = disabled
    int32_t debug = 0;              // 0/1
};

struct PresetEntry {
    std::wstring name;
    std::wstring file;
};

bool config_get_dir(wchar_t* out, size_t cap);
bool config_get_ini_path(wchar_t* out, size_t cap);

Settings config_load_active();
bool config_save_active(const Settings& s);

bool config_sanitize_preset_name(const wchar_t* name);
bool config_preset_set(const wchar_t* name, const wchar_t* file_path);
bool config_preset_get(const wchar_t* name, wchar_t* out, size_t cap);
bool config_preset_remove(const wchar_t* name);
std::vector<PresetEntry> config_preset_list();

bool config_autostart_set(bool enable);
bool config_autostart_get(bool* enabled_out);

bool normalize_file_path(const wchar_t* input, wchar_t* out, size_t cap);

} // namespace lelive
