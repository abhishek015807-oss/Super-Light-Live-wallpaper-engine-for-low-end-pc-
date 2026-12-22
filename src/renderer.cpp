// src/renderer.cpp
#include "renderer.h"
#include "log.h"

#include <mfidl.h>
#include <mferror.h>
#include <oleauto.h>
#include <shlwapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>

namespace lelive {

template <typename T>
static void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

class MediaEngineNotify final : public IMFMediaEngineNotify {
public:
    MediaEngineNotify(HWND hwnd, UINT msg) : hwnd_(hwnd), msg_(msg) {
        InitializeCriticalSection(&cs_);
    }
    ~MediaEngineNotify() {
        DeleteCriticalSection(&cs_);
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&refs_));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&refs_));
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IMFMediaEngineNotify) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR param1, DWORD) override {
        HWND h = nullptr;
        UINT m = 0;
        EnterCriticalSection(&cs_);
        h = hwnd_;
        m = msg_;
        if (h && m && IsWindow(h)) {
            PostMessageW(h, m, static_cast<WPARAM>(event), static_cast<LPARAM>(param1));
        }
        LeaveCriticalSection(&cs_);
        return S_OK;
    }

    void detach() {
        EnterCriticalSection(&cs_);
        hwnd_ = nullptr;
        msg_ = 0;
        LeaveCriticalSection(&cs_);
    }

private:
    volatile LONG refs_ = 1;
    CRITICAL_SECTION cs_{};
    HWND hwnd_ = nullptr;
    UINT msg_ = 0;
};

static std::wstring get_lower_ext(const wchar_t* path) {
    if (!path) return {};
    const wchar_t* dot = wcsrchr(path, L'.');
    if (!dot) return {};
    std::wstring ext(dot);
    for (wchar_t& c : ext) c = static_cast<wchar_t>(towlower(c));
    return ext;
}

bool Renderer::is_image_ext(const wchar_t* path) {
    std::wstring e = get_lower_ext(path);
    return e == L".gif" || e == L".png" || e == L".jpg" || e == L".jpeg" ||
           e == L".bmp" || e == L".webp" || e == L".tif" || e == L".tiff";
}

bool Renderer::is_video_ext(const wchar_t* path) {
    std::wstring e = get_lower_ext(path);
    return e == L".mp4" || e == L".m4v" || e == L".mov" || e == L".wmv" ||
           e == L".mkv" || e == L".webm" || e == L".avi" || e == L".asf";
}

Renderer::~Renderer() {
    shutdown();
}

bool Renderer::init(HWND notify_hwnd, UINT media_event_msg) {
    notify_hwnd_ = notify_hwnd;
    media_event_msg_ = media_event_msg;

    if (!init_d3d()) {
        log_msg(L"renderer: D3D11 init failed");
        return false;
    }
    // Lazy-init Media Foundation and WIC only when loading video or image media
    // so unused subsystems never consume RAM on weak PCs.
    return true;
}

bool Renderer::ensure_mf() {
    if (mf_started_ && me_factory_) return true;
    if (mf_tried_) return false;
    mf_tried_ = true;

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        log_msg(L"renderer: MFStartup failed hr=0x%08lX", hr);
        return false;
    }
    mf_started_ = true;

    hr = MFCreateDXGIDeviceManager(&mf_reset_token_, &dxgi_mgr_);
    if (SUCCEEDED(hr) && dxgi_mgr_) {
        hr = dxgi_mgr_->ResetDevice(device_, mf_reset_token_);
        if (FAILED(hr)) {
            log_msg(L"renderer: ResetDevice failed hr=0x%08lX", hr);
            safe_release(dxgi_mgr_);
        }
    }

    hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&me_factory_));
    if (FAILED(hr) || !me_factory_) {
        log_msg(L"renderer: MFMediaEngineClassFactory failed hr=0x%08lX", hr);
        return false;
    }
    return true;
}

bool Renderer::ensure_wic() {
    if (wic_) return true;
    if (wic_tried_) return false;
    wic_tried_ = true;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_));
    if (FAILED(hr)) {
        log_msg(L"renderer: WIC init failed hr=0x%08lX", hr);
        return false;
    }
    return true;
}

void Renderer::release_mf_if_unused() {
    if (media_engine_) return;
    safe_release(me_factory_);
    safe_release(dxgi_mgr_);
    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    mf_tried_ = false;
}

void Renderer::release_wic_if_unused() {
    if (img_tex_ || !gif_frames_.empty()) return;
    safe_release(wic_);
    wic_tried_ = false;
}

bool Renderer::init_d3d() {
    static const D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
    };

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        kLevels, ARRAYSIZE(kLevels), D3D11_SDK_VERSION,
        &device_, &level, &ctx_);

    if (FAILED(hr)) {
        // Fallback for older GPUs/drivers that reject VIDEO_SUPPORT flag.
        flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            kLevels, ARRAYSIZE(kLevels), D3D11_SDK_VERSION,
            &device_, &level, &ctx_);
    }
    if (FAILED(hr)) {
        // Last resort WARP software renderer (still functional on headless/ancient GPUs).
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            kLevels, ARRAYSIZE(kLevels), D3D11_SDK_VERSION,
            &device_, &level, &ctx_);
    }
    if (FAILED(hr) || !device_ || !ctx_) {
        return false;
    }

    ID3D10Multithread* mt = nullptr;
    if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }

    IDXGIDevice* dxgi_dev = nullptr;
    if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) && dxgi_dev) {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
            adapter->GetParent(IID_PPV_ARGS(&dxgi_factory_));
            adapter->Release();
        }
        dxgi_dev->Release();
    }
    if (!dxgi_factory_) return false;

    device_->QueryInterface(IID_PPV_ARGS(&video_device_));
    ctx_->QueryInterface(IID_PPV_ARGS(&video_ctx_));

    log_msg(L"renderer: D3D11 ready feature_level=0x%X video_dev=%d",
            static_cast<unsigned>(level), video_device_ ? 1 : 0);
    return true;
}

void Renderer::shutdown_d3d() {
    release_video_processor();
    clear_outputs();
    safe_release(img_tex_);
    safe_release(video_ctx_);
    safe_release(video_device_);
    safe_release(dxgi_factory_);
    safe_release(ctx_);
    safe_release(device_);
}

void Renderer::shutdown() {
    unload_media();
    safe_release(wic_);
    safe_release(me_factory_);
    safe_release(dxgi_mgr_);
    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    wic_tried_ = false;
    mf_tried_ = false;
    shutdown_d3d();
}

void Renderer::clear_outputs() {
    for (auto& o : outputs_) {
        safe_release(o.swapchain);
    }
    outputs_.clear();
}

bool Renderer::set_outputs(const std::vector<HWND>& hwnds,
                           const std::vector<RECT>& screen_rects,
                           int32_t scale_pct) {
    clear_outputs();
    if (!dxgi_factory_ || !device_ || hwnds.size() != screen_rects.size()) return false;
    if (scale_pct < 25) scale_pct = 25;
    if (scale_pct > 100) scale_pct = 100;

    for (size_t i = 0; i < hwnds.size(); ++i) {
        int raw_w = screen_rects[i].right - screen_rects[i].left;
        int raw_h = screen_rects[i].bottom - screen_rects[i].top;
        if (raw_w <= 0 || raw_h <= 0) continue;

        UINT bb_w = static_cast<UINT>(std::max(16, (raw_w * scale_pct) / 100));
        UINT bb_h = static_cast<UINT>(std::max(16, (raw_h * scale_pct) / 100));

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = bb_w;
        scd.Height = bb_h;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        IDXGISwapChain1* sc = nullptr;
        HRESULT hr = dxgi_factory_->CreateSwapChainForHwnd(device_, hwnds[i], &scd, nullptr, nullptr, &sc);
        if (FAILED(hr)) {
            scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            scd.Scaling = DXGI_SCALING_STRETCH;
            hr = dxgi_factory_->CreateSwapChainForHwnd(device_, hwnds[i], &scd, nullptr, nullptr, &sc);
        }
        if (FAILED(hr) || !sc) {
            log_msg(L"renderer: CreateSwapChainForHwnd failed hr=0x%08lX", hr);
            return false;
        }
        dxgi_factory_->MakeWindowAssociation(hwnds[i], DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

        OutputTarget out{};
        out.hwnd = hwnds[i];
        out.screen_rect = screen_rects[i];
        out.width = bb_w;
        out.height = bb_h;
        out.swapchain = sc;
        outputs_.push_back(out);
    }
    return !outputs_.empty();
}

void Renderer::unload_media() {
    media_ready_ = false;
    if (me_notify_) {
        me_notify_->detach();
        safe_release(me_notify_);
    }
    if (media_engine_) {
        media_engine_->Shutdown();
        safe_release(media_engine_);
    }
    // Drain any queued events from the previous video so they never affect the next one.
    if (notify_hwnd_ && media_event_msg_ && IsWindow(notify_hwnd_)) {
        MSG stale{};
        while (PeekMessageW(&stale, notify_hwnd_, media_event_msg_, media_event_msg_, PM_REMOVE)) {}
    }
    safe_release(img_tex_);
    release_video_processor();
    gif_frames_.clear();
    gif_index_ = 0;
    gif_next_tick_ = 0;
    fps_frames_ = 0;
    fps_window_start_ = 0;
    info_ = {};
}

bool Renderer::load_media(const Settings& s, wchar_t* err_out, size_t err_cap) {
    unload_media();
    settings_ = s;

    if (outputs_.empty()) {
        if (err_out) wcscpy_s(err_out, err_cap, L"No output window attached");
        return false;
    }

    if (wcsncmp(s.file, L"test:", 5) == 0) {
        return load_test_pattern(s);
    }

    DWORD attrs = GetFileAttributesW(s.file);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        if (err_out) swprintf_s(err_out, err_cap, L"File not found: %s", s.file);
        return false;
    }

    if (is_image_ext(s.file)) {
        release_mf_if_unused();
        return load_image(s, err_out, err_cap);
    }
    release_wic_if_unused();
    return load_video(s, err_out, err_cap);
}

bool Renderer::load_test_pattern(const Settings& s) {
    (void)s;
    info_.kind = ActiveKind::SolidTest;
    info_.width = outputs_[0].width;
    info_.height = outputs_[0].height;
    info_.hw_decode = true;
    info_.paused = false;
    test_tick_ = 0;
    fps_window_start_ = GetTickCount64();
    tick();
    return true;
}

bool Renderer::load_video(const Settings& s, wchar_t* err_out, size_t err_cap) {
    if (!ensure_mf()) {
        if (err_out) wcscpy_s(err_out, err_cap, L"Media Foundation not available on this system");
        return false;
    }

    IMFAttributes* attrs = nullptr;
    HRESULT hr = MFCreateAttributes(&attrs, 4);
    if (FAILED(hr) || !attrs) {
        if (err_out) wcscpy_s(err_out, err_cap, L"MFCreateAttributes failed");
        return false;
    }

    me_notify_ = new MediaEngineNotify(notify_hwnd_, media_event_msg_);
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, me_notify_);
    attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    if (dxgi_mgr_) {
        attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, dxgi_mgr_);
    }

    hr = me_factory_->CreateInstance(0, attrs, &media_engine_);
    attrs->Release();
    if (FAILED(hr) || !media_engine_) {
        unload_media();
        if (err_out) swprintf_s(err_out, err_cap, L"CreateInstance(MediaEngine) failed hr=0x%08lX", hr);
        return false;
    }

    media_engine_->SetLoop(TRUE);
    media_engine_->SetAutoPlay(FALSE);
    apply_volume(s.volume);

    wchar_t uri[MAX_PATH * 4]{};
    DWORD uri_len = ARRAYSIZE(uri);
    hr = UrlCreateFromPathW(s.file, uri, &uri_len, 0);
    BSTR bstr = SysAllocString(SUCCEEDED(hr) ? uri : s.file);
    if (!bstr) {
        unload_media();
        if (err_out) wcscpy_s(err_out, err_cap, L"Out of memory");
        return false;
    }

    hr = media_engine_->SetSource(bstr);
    SysFreeString(bstr);
    if (FAILED(hr)) {
        unload_media();
        if (err_out) swprintf_s(err_out, err_cap, L"SetSource failed hr=0x%08lX", hr);
        return false;
    }

    info_.kind = ActiveKind::Video;
    info_.hw_decode = (dxgi_mgr_ != nullptr);
    info_.paused = false;
    fps_window_start_ = GetTickCount64();
    log_msg(L"renderer: video source set: %s (hw_dxgi=%d)", s.file, dxgi_mgr_ ? 1 : 0);
    return true;
}

void Renderer::on_media_event(DWORD event, DWORD_PTR param1) {
    if (!media_engine_ || info_.kind != ActiveKind::Video) return;

    switch (event) {
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
    case MF_MEDIA_ENGINE_EVENT_LOADEDDATA: {
        DWORD vw = 0, vh = 0;
        if (SUCCEEDED(media_engine_->GetNativeVideoSize(&vw, &vh))) {
            info_.width = vw;
            info_.height = vh;
        }
        bool first_ready = !media_ready_;
        media_ready_ = true;
        info_.last_error[0] = L'\0';
        if (first_ready) {
            apply_volume(settings_.volume);
            if (!info_.paused) {
                media_engine_->Play();
            }
            log_msg(L"renderer: video ready %ux%u", info_.width, info_.height);
        }
        tick();
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_CANPLAY:
        if (!media_ready_) {
            media_ready_ = true;
            if (!info_.paused) media_engine_->Play();
        }
        break;
    case MF_MEDIA_ENGINE_EVENT_ENDED:
        // Backup in case a container ignores SetLoop.
        media_engine_->SetCurrentTime(0.0);
        if (!info_.paused) media_engine_->Play();
        break;
    case MF_MEDIA_ENGINE_EVENT_ERROR: {
        const wchar_t* reason = L"playback error";
        switch (param1) {
        case 1: reason = L"aborted"; break;
        case 2: reason = L"network/read error"; break;
        case 3: reason = L"decode error (unsupported codec?)"; break;
        case 4: reason = L"source format not supported"; break;
        default: break;
        }
        swprintf_s(info_.last_error, L"video error (%lu): %s",
                   static_cast<unsigned long>(param1), reason);
        log_msg(L"renderer: %s", info_.last_error);
        break;
    }
    default:
        break;
    }
}

void Renderer::set_paused(bool paused) {
    if (info_.paused == paused) return;
    info_.paused = paused;
    if (info_.kind == ActiveKind::Video && media_engine_) {
        if (paused) {
            media_engine_->Pause();
        } else if (media_ready_) {
            media_engine_->Play();
        }
    } else if (info_.kind == ActiveKind::ImageAnimated && !paused) {
        gif_next_tick_ = GetTickCount64();
    }
}

void Renderer::apply_volume(int32_t volume) {
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    settings_.volume = volume;
    if (media_engine_) {
        media_engine_->SetMuted(volume == 0 ? TRUE : FALSE);
        media_engine_->SetVolume(static_cast<double>(volume) / 100.0);
    }
}

void Renderer::apply_fit(int32_t fit_mode) {
    if (fit_mode < 0 || fit_mode > 2) fit_mode = 0;
    settings_.fit = fit_mode;
    if (info_.kind == ActiveKind::ImageStatic && img_tex_) {
        for (auto& out : outputs_) {
            blit_texture_to_output(img_tex_, img_w_, img_h_, out);
            out.swapchain->Present(0, 0);
        }
    }
}

void Renderer::compute_fit_rects(UINT src_w, UINT src_h, UINT dst_w, UINT dst_h,
                                 FitMode mode, MFVideoNormalizedRect* src_norm, RECT* dst_rect) const {
    if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0) {
        if (src_norm) *src_norm = {0.f, 0.f, 1.f, 1.f};
        if (dst_rect) *dst_rect = {0, 0, static_cast<LONG>(dst_w), static_cast<LONG>(dst_h)};
        return;
    }

    float src_ar = static_cast<float>(src_w) / static_cast<float>(src_h);
    float dst_ar = static_cast<float>(dst_w) / static_cast<float>(dst_h);

    if (mode == FitMode::Stretch) {
        if (src_norm) *src_norm = {0.f, 0.f, 1.f, 1.f};
        if (dst_rect) *dst_rect = {0, 0, static_cast<LONG>(dst_w), static_cast<LONG>(dst_h)};
        return;
    }

    if (mode == FitMode::Cover) {
        if (src_norm) {
            if (src_ar > dst_ar) {
                float keep = dst_ar / src_ar;
                float pad = (1.f - keep) * 0.5f;
                *src_norm = {pad, 0.f, 1.f - pad, 1.f};
            } else {
                float keep = src_ar / dst_ar;
                float pad = (1.f - keep) * 0.5f;
                *src_norm = {0.f, pad, 1.f, 1.f - pad};
            }
        }
        if (dst_rect) *dst_rect = {0, 0, static_cast<LONG>(dst_w), static_cast<LONG>(dst_h)};
        return;
    }

    // Contain (letterbox)
    if (src_norm) *src_norm = {0.f, 0.f, 1.f, 1.f};
    if (dst_rect) {
        if (src_ar > dst_ar) {
            LONG h = static_cast<LONG>(std::lround(static_cast<float>(dst_w) / src_ar));
            LONG y = (static_cast<LONG>(dst_h) - h) / 2;
            *dst_rect = {0, y, static_cast<LONG>(dst_w), y + h};
        } else {
            LONG w = static_cast<LONG>(std::lround(static_cast<float>(dst_h) * src_ar));
            LONG x = (static_cast<LONG>(dst_w) - w) / 2;
            *dst_rect = {x, 0, x + w, static_cast<LONG>(dst_h)};
        }
    }
}

void Renderer::record_presented_frame() {
    ULONGLONG now = GetTickCount64();
    if (fps_window_start_ == 0) {
        fps_window_start_ = now;
        fps_frames_ = 1;
        return;
    }
    ++fps_frames_;
    ULONGLONG elapsed = now - fps_window_start_;
    if (elapsed >= 1000) {
        info_.actual_fps_x10 = static_cast<uint32_t>((static_cast<uint64_t>(fps_frames_) * 10000ULL) / elapsed);
        fps_frames_ = 0;
        fps_window_start_ = now;
    }
}

bool Renderer::init_video_processor(UINT src_w, UINT src_h, UINT dst_w, UINT dst_h) {
    if (!video_device_ || !video_ctx_) return false;
    if (vp_ && vp_src_w_ == src_w && vp_src_h_ == src_h && vp_dst_w_ == dst_w && vp_dst_h_ == dst_h) {
        return true;
    }
    release_video_processor();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = src_w;
    desc.InputHeight = src_h;
    desc.OutputWidth = dst_w;
    desc.OutputHeight = dst_h;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    HRESULT hr = video_device_->CreateVideoProcessorEnumerator(&desc, &vp_enum_);
    if (FAILED(hr) || !vp_enum_) return false;

    hr = video_device_->CreateVideoProcessor(vp_enum_, 0, &vp_);
    if (FAILED(hr) || !vp_) {
        safe_release(vp_enum_);
        return false;
    }
    vp_src_w_ = src_w;
    vp_src_h_ = src_h;
    vp_dst_w_ = dst_w;
    vp_dst_h_ = dst_h;
    return true;
}

void Renderer::release_video_processor() {
    safe_release(vp_);
    safe_release(vp_enum_);
    vp_src_w_ = vp_src_h_ = vp_dst_w_ = vp_dst_h_ = 0;
}

bool Renderer::blit_texture_to_output(ID3D11Texture2D* src_tex, UINT src_w, UINT src_h, OutputTarget& out) {
    ID3D11Texture2D* backbuf = nullptr;
    if (FAILED(out.swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuf))) || !backbuf) return false;

    bool ok = false;
    if (init_video_processor(src_w, src_h, out.width, out.height)) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ID3D11VideoProcessorInputView* in_view = nullptr;

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ID3D11VideoProcessorOutputView* out_view = nullptr;

        if (SUCCEEDED(video_device_->CreateVideoProcessorInputView(src_tex, vp_enum_, &ivd, &in_view)) &&
            SUCCEEDED(video_device_->CreateVideoProcessorOutputView(backbuf, vp_enum_, &ovd, &out_view))) {

            MFVideoNormalizedRect src_norm{};
            RECT dst_rect{};
            compute_fit_rects(src_w, src_h, out.width, out.height,
                              static_cast<FitMode>(settings_.fit), &src_norm, &dst_rect);

            RECT src_rect{};
            src_rect.left = std::clamp(static_cast<LONG>(std::lround(src_norm.left * src_w)), 0L, static_cast<LONG>(src_w));
            src_rect.top = std::clamp(static_cast<LONG>(std::lround(src_norm.top * src_h)), 0L, static_cast<LONG>(src_h));
            src_rect.right = std::clamp(static_cast<LONG>(std::lround(src_norm.right * src_w)), src_rect.left + 1L, static_cast<LONG>(src_w));
            src_rect.bottom = std::clamp(static_cast<LONG>(std::lround(src_norm.bottom * src_h)), src_rect.top + 1L, static_cast<LONG>(src_h));
            dst_rect.left = std::clamp(dst_rect.left, 0L, static_cast<LONG>(out.width));
            dst_rect.top = std::clamp(dst_rect.top, 0L, static_cast<LONG>(out.height));
            dst_rect.right = std::clamp(dst_rect.right, dst_rect.left + 1L, static_cast<LONG>(out.width));
            dst_rect.bottom = std::clamp(dst_rect.bottom, dst_rect.top + 1L, static_cast<LONG>(out.height));

            RECT full_dst{0, 0, static_cast<LONG>(out.width), static_cast<LONG>(out.height)};
            D3D11_VIDEO_COLOR bg{};
            bg.RGBA = {0.f, 0.f, 0.f, 1.f};
            video_ctx_->VideoProcessorSetOutputBackgroundColor(vp_, FALSE, &bg);
            video_ctx_->VideoProcessorSetOutputTargetRect(vp_, TRUE, &full_dst);
            video_ctx_->VideoProcessorSetStreamSourceRect(vp_, 0, TRUE, &src_rect);
            video_ctx_->VideoProcessorSetStreamDestRect(vp_, 0, TRUE, &dst_rect);

            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = in_view;
            if (SUCCEEDED(video_ctx_->VideoProcessorBlt(vp_, out_view, 0, 1, &stream))) {
                ok = true;
            }
        }
        safe_release(in_view);
        safe_release(out_view);
    }

    if (!ok) {
        // Fallback when VideoProcessor isn't available: direct clipped copy to origin.
        ID3D11RenderTargetView* rtv = nullptr;
        if (SUCCEEDED(device_->CreateRenderTargetView(backbuf, nullptr, &rtv)) && rtv) {
            float black[4] = {0.f, 0.f, 0.f, 1.f};
            ctx_->ClearRenderTargetView(rtv, black);
            rtv->Release();
        }
        D3D11_BOX box{0, 0, 0, std::min(src_w, out.width), std::min(src_h, out.height), 1};
        ctx_->CopySubresourceRegion(backbuf, 0, 0, 0, 0, src_tex, 0, &box);
        ok = true;
    }

    backbuf->Release();
    return ok;
}

static UINT read_prop_uint(IWICMetadataQueryReader* qr, const wchar_t* name, UINT fallback) {
    if (!qr) return fallback;
    PROPVARIANT var;
    PropVariantInit(&var);
    UINT val = fallback;
    if (SUCCEEDED(qr->GetMetadataByName(name, &var))) {
        if (var.vt == VT_UI1) val = var.bVal;
        else if (var.vt == VT_UI2) val = var.uiVal;
        else if (var.vt == VT_UI4) val = var.ulVal;
    }
    PropVariantClear(&var);
    return val;
}

static void composite_rgba(std::vector<uint8_t>& canvas, UINT cw, UINT ch,
                           const std::vector<uint8_t>& sub, UINT sx, UINT sy, UINT sw, UINT sh) {
    for (UINT y = 0; y < sh; ++y) {
        UINT dy = sy + y;
        if (dy >= ch) break;
        const uint8_t* src_row = sub.data() + static_cast<size_t>(y) * sw * 4;
        uint8_t* dst_row = canvas.data() + static_cast<size_t>(dy) * cw * 4;
        for (UINT x = 0; x < sw; ++x) {
            UINT dx = sx + x;
            if (dx >= cw) break;
            const uint8_t* sp = src_row + x * 4;
            uint8_t* dp = dst_row + dx * 4;
            uint32_t a = sp[3];
            if (a == 255) {
                memcpy(dp, sp, 4);
            } else if (a > 0) {
                uint32_t inv = 255 - a;
                dp[0] = static_cast<uint8_t>((sp[0] * a + dp[0] * inv + 127) / 255);
                dp[1] = static_cast<uint8_t>((sp[1] * a + dp[1] * inv + 127) / 255);
                dp[2] = static_cast<uint8_t>((sp[2] * a + dp[2] * inv + 127) / 255);
                dp[3] = static_cast<uint8_t>(a + (dp[3] * inv + 127) / 255);
            }
        }
    }
}

bool Renderer::load_image(const Settings& s, wchar_t* err_out, size_t err_cap) {
    if (!ensure_wic()) {
        if (err_out) wcscpy_s(err_out, err_cap, L"WIC imaging factory unavailable");
        return false;
    }

    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = wic_->CreateDecoderFromFilename(
        s.file, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr) || !decoder) {
        if (err_out) swprintf_s(err_out, err_cap, L"Failed to decode image hr=0x%08lX", hr);
        return false;
    }

    UINT frame_count = 0;
    decoder->GetFrameCount(&frame_count);
    if (frame_count == 0) {
        decoder->Release();
        if (err_out) wcscpy_s(err_out, err_cap, L"Image has no frames");
        return false;
    }

    // Read logical canvas size if GIF metadata present; else frame 0 size.
    UINT canvas_w = 0, canvas_h = 0;
    IWICMetadataQueryReader* global_qr = nullptr;
    if (SUCCEEDED(decoder->GetMetadataQueryReader(&global_qr)) && global_qr) {
        canvas_w = read_prop_uint(global_qr, L"/logscrdesc/Width", 0);
        canvas_h = read_prop_uint(global_qr, L"/logscrdesc/Height", 0);
        global_qr->Release();
    }

    IWICBitmapFrameDecode* frame0 = nullptr;
    if (FAILED(decoder->GetFrame(0, &frame0)) || !frame0) {
        decoder->Release();
        if (err_out) wcscpy_s(err_out, err_cap, L"Failed to read frame 0");
        return false;
    }
    if (canvas_w == 0 || canvas_h == 0) {
        frame0->GetSize(&canvas_w, &canvas_h);
    }
    if (canvas_w == 0 || canvas_h == 0 || canvas_w > 8192 || canvas_h > 8192) {
        frame0->Release();
        decoder->Release();
        if (err_out) wcscpy_s(err_out, err_cap, L"Unsupported image dimensions");
        return false;
    }

    if (frame_count == 1) {
        // Static image: single upload, zero timer ticks afterwards.
        IWICFormatConverter* conv = nullptr;
        if (FAILED(wic_->CreateFormatConverter(&conv)) || !conv ||
            FAILED(conv->Initialize(frame0, GUID_WICPixelFormat32bppBGRA,
                                    WICBitmapDitherTypeNone, nullptr, 0.0,
                                    WICBitmapPaletteTypeCustom))) {
            safe_release(conv);
            frame0->Release();
            decoder->Release();
            if (err_out) wcscpy_s(err_out, err_cap, L"Failed to convert image to BGRA");
            return false;
        }
        std::vector<uint8_t> pixels(static_cast<size_t>(canvas_w) * canvas_h * 4);
        hr = conv->CopyPixels(nullptr, canvas_w * 4, static_cast<UINT>(pixels.size()), pixels.data());
        conv->Release();
        frame0->Release();
        decoder->Release();
        if (FAILED(hr)) {
            if (err_out) wcscpy_s(err_out, err_cap, L"CopyPixels failed");
            return false;
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width = canvas_w;
        td.Height = canvas_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = pixels.data();
        init.SysMemPitch = canvas_w * 4;
        hr = device_->CreateTexture2D(&td, &init, &img_tex_);
        if (FAILED(hr) || !img_tex_) {
            if (err_out) swprintf_s(err_out, err_cap, L"CreateTexture2D failed hr=0x%08lX", hr);
            return false;
        }
        img_w_ = canvas_w;
        img_h_ = canvas_h;
        info_.kind = ActiveKind::ImageStatic;
        info_.width = canvas_w;
        info_.height = canvas_h;
        info_.hw_decode = true;

        for (auto& out : outputs_) {
            blit_texture_to_output(img_tex_, img_w_, img_h_, out);
            out.swapchain->Present(0, 0);
        }
        return true;
    }

    // Animated GIF / WebP: guard memory budget on low-RAM PCs (cap decoded frame cache at ~128 MB).
    frame0->Release();
    size_t frame_bytes = static_cast<size_t>(canvas_w) * canvas_h * 4;
    if (frame_bytes > 64ULL * 1024ULL * 1024ULL) {
        decoder->Release();
        if (err_out) wcscpy_s(err_out, err_cap, L"Animated image frame dimensions exceed memory limit");
        return false;
    }
    size_t max_frames = std::max<size_t>(1, (128ULL * 1024ULL * 1024ULL) / frame_bytes);
    UINT count = std::min<UINT>(frame_count, static_cast<UINT>(max_frames));

    std::vector<uint8_t> canvas(frame_bytes, 0);
    std::vector<uint8_t> prev_canvas;

    for (UINT i = 0; i < count; ++i) {
        IWICBitmapFrameDecode* fr = nullptr;
        if (FAILED(decoder->GetFrame(i, &fr)) || !fr) break;

        UINT fw = 0, fh = 0;
        fr->GetSize(&fw, &fh);
        UINT left = 0, top = 0, delay_cs = 10, disposal = 1;
        IWICMetadataQueryReader* qr = nullptr;
        if (SUCCEEDED(fr->GetMetadataQueryReader(&qr)) && qr) {
            left = read_prop_uint(qr, L"/imgdesc/Left", 0);
            top = read_prop_uint(qr, L"/imgdesc/Top", 0);
            delay_cs = read_prop_uint(qr, L"/grctlext/Delay", 10);
            disposal = read_prop_uint(qr, L"/grctlext/Disposal", 1);
            qr->Release();
        }
        if (disposal == 3) prev_canvas = canvas;

        IWICFormatConverter* conv = nullptr;
        if (SUCCEEDED(wic_->CreateFormatConverter(&conv)) && conv &&
            SUCCEEDED(conv->Initialize(fr, GUID_WICPixelFormat32bppBGRA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom))) {
            std::vector<uint8_t> sub(static_cast<size_t>(fw) * fh * 4);
            if (SUCCEEDED(conv->CopyPixels(nullptr, fw * 4, static_cast<UINT>(sub.size()), sub.data()))) {
                composite_rgba(canvas, canvas_w, canvas_h, sub, left, top, fw, fh);
            }
        }
        safe_release(conv);
        fr->Release();

        GifFrame gf{};
        gf.rgba = canvas;
        UINT ms = delay_cs * 10;
        if (ms < 20) ms = 100; // avoid 0ms GIF busy loops
        gf.delay_ms = ms;
        gif_frames_.push_back(std::move(gf));

        if (disposal == 2 && left < canvas_w) {
            UINT clear_w = std::min(fw, canvas_w - left);
            if (clear_w > 0) {
                for (UINT y = 0; y < fh && (top + y) < canvas_h; ++y) {
                    uint8_t* row = canvas.data() + static_cast<size_t>(top + y) * canvas_w * 4;
                    memset(row + static_cast<size_t>(left) * 4, 0, static_cast<size_t>(clear_w) * 4);
                }
            }
        } else if (disposal == 3 && !prev_canvas.empty()) {
            canvas = prev_canvas;
        }
    }
    decoder->Release();

    if (gif_frames_.empty()) {
        if (err_out) wcscpy_s(err_out, err_cap, L"No animated frames decoded");
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = canvas_w;
    td.Height = canvas_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    hr = device_->CreateTexture2D(&td, nullptr, &img_tex_);
    if (FAILED(hr) || !img_tex_) {
        if (err_out) swprintf_s(err_out, err_cap, L"CreateTexture2D failed hr=0x%08lX", hr);
        gif_frames_.clear();
        return false;
    }

    img_w_ = canvas_w;
    img_h_ = canvas_h;
    gif_index_ = 0;
    gif_next_tick_ = GetTickCount64();
    info_.kind = ActiveKind::ImageAnimated;
    info_.width = canvas_w;
    info_.height = canvas_h;
    info_.hw_decode = true;
    fps_window_start_ = GetTickCount64();
    tick();
    return true;
}

uint32_t Renderer::tick() {
    if (info_.kind == ActiveKind::None || info_.paused || outputs_.empty()) return 0;

    uint32_t min_interval = static_cast<uint32_t>(std::max(8, 1000 / std::max(1, settings_.fps)));

    if (info_.kind == ActiveKind::ImageStatic) {
        return 0; // Static wallpaper already presented -> zero timer wakeups!
    }

    if (info_.kind == ActiveKind::SolidTest) {
        ++test_tick_;
        float t = static_cast<float>(test_tick_ % 360) * (3.14159265f / 180.0f);
        float c[4] = {
            0.12f + 0.10f * sinf(t),
            0.22f + 0.16f * sinf(t + 2.094f),
            0.38f + 0.22f * sinf(t + 4.188f),
            1.0f
        };
        for (auto& out : outputs_) {
            ID3D11Texture2D* backbuf = nullptr;
            if (SUCCEEDED(out.swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuf))) && backbuf) {
                ID3D11RenderTargetView* rtv = nullptr;
                if (SUCCEEDED(device_->CreateRenderTargetView(backbuf, nullptr, &rtv)) && rtv) {
                    ctx_->ClearRenderTargetView(rtv, c);
                    rtv->Release();
                }
                backbuf->Release();
                out.swapchain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
            }
        }
        record_presented_frame();
        return min_interval;
    }

    if (info_.kind == ActiveKind::ImageAnimated) {
        if (!img_tex_ || gif_frames_.empty()) return 0;
        ULONGLONG now = GetTickCount64();
        if (now < gif_next_tick_) {
            return static_cast<uint32_t>(std::max<ULONGLONG>(min_interval, gif_next_tick_ - now));
        }
        const GifFrame& gf = gif_frames_[gif_index_];
        ctx_->UpdateSubresource(img_tex_, 0, nullptr, gf.rgba.data(), img_w_ * 4, 0);
        for (auto& out : outputs_) {
            blit_texture_to_output(img_tex_, img_w_, img_h_, out);
            out.swapchain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
        }
        record_presented_frame();
        uint32_t wait_ms = std::max(min_interval, gf.delay_ms);
        gif_index_ = (gif_index_ + 1) % gif_frames_.size();
        gif_next_tick_ = now + wait_ms;
        return wait_ms;
    }

    if (info_.kind == ActiveKind::Video) {
        if (!media_engine_ || !media_ready_) return min_interval;
        LONGLONG pts = 0;
        HRESULT hr = media_engine_->OnVideoStreamTick(&pts);
        if (hr == S_OK) {
            DWORD vw = info_.width, vh = info_.height;
            if (vw == 0 || vh == 0) {
                media_engine_->GetNativeVideoSize(&vw, &vh);
                info_.width = vw;
                info_.height = vh;
            }
            MFARGB border{0, 0, 0, 255};
            bool any_ok = false;
            for (auto& out : outputs_) {
                ID3D11Texture2D* backbuf = nullptr;
                if (SUCCEEDED(out.swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuf))) && backbuf) {
                    MFVideoNormalizedRect src_norm{};
                    RECT dst_rect{};
                    compute_fit_rects(vw, vh, out.width, out.height,
                                      static_cast<FitMode>(settings_.fit), &src_norm, &dst_rect);
                    HRESULT tr = media_engine_->TransferVideoFrame(backbuf, &src_norm, &dst_rect, &border);
                    backbuf->Release();
                    if (SUCCEEDED(tr)) {
                        out.swapchain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
                        any_ok = true;
                    }
                }
            }
            if (any_ok) record_presented_frame();
        }
        return min_interval;
    }

    return 0;
}

} // namespace lelive
