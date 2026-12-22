// src/renderer.h
#pragma once

#include "config.h"
#include "ipc.h"
#include "desktop.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wincodec.h>

#include <cstdint>
#include <vector>

namespace lelive {

struct OutputTarget {
    HWND hwnd = nullptr;
    RECT screen_rect{};
    UINT width = 0;       // backbuffer width (scaled)
    UINT height = 0;      // backbuffer height (scaled)
    IDXGISwapChain1* swapchain = nullptr;
};

struct GifFrame {
    std::vector<uint8_t> rgba; // BGRA 32-bit pixels (canvas_w * canvas_h * 4)
    UINT delay_ms = 100;
};

struct MediaInfo {
    ActiveKind kind = ActiveKind::None;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t actual_fps_x10 = 0;
    bool hw_decode = false;
    bool paused = false;
    wchar_t last_error[128]{};
};

class MediaEngineNotify;

class Renderer {
public:
    Renderer() = default;
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool init(HWND notify_hwnd, UINT media_event_msg);
    void shutdown();

    bool set_outputs(const std::vector<HWND>& hwnds,
                     const std::vector<RECT>& screen_rects,
                     int32_t scale_pct);
    void clear_outputs();

    bool load_media(const Settings& s, wchar_t* err_out, size_t err_cap);
    void unload_media();

    void set_paused(bool paused);
    void apply_volume(int32_t volume);
    void apply_fit(int32_t fit_mode);

    void on_media_event(DWORD event, DWORD_PTR param1);
    // Returns suggested sleep/timer interval in ms (0 = stop timer, static frame already presented).
    uint32_t tick();

    MediaInfo info() const { return info_; }
    bool has_media() const { return info_.kind != ActiveKind::None; }

    static bool is_image_ext(const wchar_t* path);
    static bool is_video_ext(const wchar_t* path);

private:
    void release_mf_if_unused();
    void release_wic_if_unused();
    bool ensure_mf();
    bool ensure_wic();
    bool init_d3d();
    void shutdown_d3d();
    bool init_video_processor(UINT src_w, UINT src_h, UINT dst_w, UINT dst_h);
    void release_video_processor();

    bool load_video(const Settings& s, wchar_t* err_out, size_t err_cap);
    bool load_image(const Settings& s, wchar_t* err_out, size_t err_cap);
    bool load_test_pattern(const Settings& s);

    bool present_static_rgba(const uint8_t* bgra, UINT img_w, UINT img_h, OutputTarget& out);
    bool blit_texture_to_output(ID3D11Texture2D* src_tex, UINT src_w, UINT src_h, OutputTarget& out);
    void compute_fit_rects(UINT src_w, UINT src_h, UINT dst_w, UINT dst_h,
                           FitMode mode, MFVideoNormalizedRect* src_norm, RECT* dst_rect) const;
    void record_presented_frame();

    HWND notify_hwnd_ = nullptr;
    UINT media_event_msg_ = 0;

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    IDXGIFactory2* dxgi_factory_ = nullptr;
    ID3D11VideoDevice* video_device_ = nullptr;
    ID3D11VideoContext* video_ctx_ = nullptr;

    // Video processor cache for animated images / scaling
    ID3D11VideoProcessorEnumerator* vp_enum_ = nullptr;
    ID3D11VideoProcessor* vp_ = nullptr;
    UINT vp_src_w_ = 0, vp_src_h_ = 0, vp_dst_w_ = 0, vp_dst_h_ = 0;

    // Media Foundation
    bool mf_started_ = false;
    UINT mf_reset_token_ = 0;
    IMFDXGIDeviceManager* dxgi_mgr_ = nullptr;
    IMFMediaEngineClassFactory* me_factory_ = nullptr;
    IMFMediaEngine* media_engine_ = nullptr;
    MediaEngineNotify* me_notify_ = nullptr;
    bool media_ready_ = false;

    // WIC image / GIF
    IWICImagingFactory* wic_ = nullptr;
    ID3D11Texture2D* img_tex_ = nullptr;
    UINT img_w_ = 0;
    UINT img_h_ = 0;
    std::vector<GifFrame> gif_frames_;
    size_t gif_index_ = 0;
    ULONGLONG gif_next_tick_ = 0;

    // Solid / gradient test pattern
    uint32_t test_tick_ = 0;
    bool wic_tried_ = false;
    bool mf_tried_ = false;

    std::vector<OutputTarget> outputs_;
    Settings settings_{};
    MediaInfo info_{};

    // FPS measurement
    ULONGLONG fps_window_start_ = 0;
    uint32_t fps_frames_ = 0;
};

} // namespace lelive
