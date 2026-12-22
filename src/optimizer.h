// src/optimizer.h
#pragma once

#include <windows.h>
#include <cstdint>

namespace lelive {

enum class OptimizeProfile : int32_t {
    Perfect = 0, // Matches monitor (max 1920x1080), 30 fps, crisp ~6 Mbps H.264
    Ultra   = 1, // Matches monitor (max 1920x1080), up to 60 fps, ~9 Mbps H.264
    Lite    = 2, // Max 1280x720, 24 fps, ~2.4 Mbps H.264 (weakest PCs / 2 GB RAM)
};

struct VideoProbeInfo {
    bool ok = false;
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 0.0;
    double duration_sec = 0.0;
    uint64_t file_bytes = 0;
    uint32_t bitrate_kbps = 0;
    bool has_audio = false;
    wchar_t codec[32]{};
    wchar_t error[256]{};
};

struct OptimizeOptions {
    OptimizeProfile profile = OptimizeProfile::Perfect;
    uint32_t max_width = 0;     // 0 = auto from profile & primary monitor
    uint32_t max_height = 0;    // 0 = auto
    uint32_t target_fps = 0;    // 0 = auto
    wchar_t out_path[MAX_PATH * 2]{}; // empty = %APPDATA%\lelive\optimized\<name>_<prof>.mp4
};

struct OptimizeResult {
    bool ok = false;
    bool cancelled = false;
    bool used_hw_encode = false;
    uint32_t src_w = 0, src_h = 0;
    double src_fps = 0.0;
    uint64_t src_bytes = 0;
    uint32_t dst_w = 0, dst_h = 0;
    uint32_t dst_fps = 0;
    uint32_t dst_bitrate_kbps = 0;
    uint64_t dst_bytes = 0;
    double elapsed_sec = 0.0;
    wchar_t out_path[MAX_PATH * 2]{};
    wchar_t error[256]{};
};

// Return false from callback to cancel cleanly.
using OptimizeProgressFn = bool (*)(int pct, uint32_t src_w, uint32_t src_h,
                                    uint32_t dst_w, uint32_t dst_h, uint32_t dst_fps,
                                    double eta_sec, void* ctx);

const wchar_t* optimize_profile_name(OptimizeProfile p);
bool optimize_default_output_path(const wchar_t* input_path, OptimizeProfile profile,
                                  wchar_t* out, size_t cap);
VideoProbeInfo optimize_probe_video(const wchar_t* input_path);
OptimizeResult optimize_video(const wchar_t* input_path, const OptimizeOptions& opts,
                              OptimizeProgressFn progress_cb, void* ctx);

} // namespace lelive
