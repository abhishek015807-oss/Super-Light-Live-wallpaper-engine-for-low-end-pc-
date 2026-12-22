// src/optimizer.cpp
#include "optimizer.h"
#include "config.h"
#include "desktop.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <shlwapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>

namespace lelive {

template <typename T>
static void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

const wchar_t* optimize_profile_name(OptimizeProfile p) {
    switch (p) {
    case OptimizeProfile::Ultra: return L"ultra";
    case OptimizeProfile::Lite: return L"lite";
    default: return L"perfect";
    }
}

static uint64_t get_file_size_bytes(const wchar_t* path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

static void subtype_to_name(const GUID& g, wchar_t* out, size_t cap) {
    if (g == MFVideoFormat_H264) wcscpy_s(out, cap, L"H.264");
    else if (g == MFVideoFormat_HEVC) wcscpy_s(out, cap, L"HEVC/H.265");
    else if (g == MFVideoFormat_VP90) wcscpy_s(out, cap, L"VP9");
    else if (g == MFVideoFormat_VP80) wcscpy_s(out, cap, L"VP8");
    else if (g == MFVideoFormat_WMV3) wcscpy_s(out, cap, L"WMV3");
    else if (g == MFVideoFormat_MJPG) wcscpy_s(out, cap, L"MJPEG");
    else wcscpy_s(out, cap, L"Video");
}

bool optimize_default_output_path(const wchar_t* input_path, OptimizeProfile profile,
                                  wchar_t* out, size_t cap) {
    if (!input_path || !input_path[0] || !out || cap < 32) return false;
    wchar_t dir[MAX_PATH * 2]{};
    if (!config_get_dir(dir, ARRAYSIZE(dir))) return false;
    if (wcscat_s(dir, L"\\optimized") != 0) return false;
    CreateDirectoryW(dir, nullptr);

    const wchar_t* base = wcsrchr(input_path, L'\\');
    base = base ? base + 1 : input_path;
    const wchar_t* slash = wcsrchr(base, L'/');
    if (slash) base = slash + 1;

    wchar_t stem[MAX_PATH]{};
    wcsncpy_s(stem, base, _TRUNCATE);
    wchar_t* dot = wcsrchr(stem, L'.');
    if (dot) *dot = L'\0';

    // Replace unsafe filename characters if any.
    for (wchar_t* p = stem; *p; ++p) {
        if (*p == L':' || *p == L'*' || *p == L'?' || *p == L'"' || *p == L'<' || *p == L'>' || *p == L'|') {
            *p = L'_';
        }
    }

    return swprintf_s(out, cap, L"%s\\%s_%s.mp4", dir, stem, optimize_profile_name(profile)) > 0;
}

static bool probe_reader_info(IMFSourceReader* reader, VideoProbeInfo* info) {
    IMFMediaType* type = nullptr;
    HRESULT hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &type);
    if (FAILED(hr) || !type) {
        wcscpy_s(info->error, L"No readable video stream found");
        return false;
    }

    UINT32 w = 0, h = 0;
    MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &w, &h);
    info->width = w;
    info->height = h;

    UINT32 num = 0, den = 1;
    if (SUCCEEDED(MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &num, &den)) && den > 0) {
        info->fps = static_cast<double>(num) / static_cast<double>(den);
    }

    GUID sub{};
    if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &sub))) {
        subtype_to_name(sub, info->codec, ARRAYSIZE(info->codec));
    }
    type->Release();

    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &var))) {
        if (var.vt == VT_UI8) {
            info->duration_sec = static_cast<double>(var.uhVal.QuadPart) / 10000000.0;
        } else if (var.vt == VT_I8) {
            info->duration_sec = static_cast<double>(var.hVal.QuadPart) / 10000000.0;
        }
    }
    PropVariantClear(&var);

    // Check if an audio stream exists.
    IMFMediaType* aud = nullptr;
    if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &aud)) && aud) {
        info->has_audio = true;
        aud->Release();
    }

    if (info->duration_sec > 0.05 && info->file_bytes > 0) {
        double kbps = (static_cast<double>(info->file_bytes) * 8.0) / (info->duration_sec * 1000.0);
        if (kbps > 500000.0) kbps = 500000.0;
        info->bitrate_kbps = static_cast<uint32_t>(kbps);
    }
    return info->width > 0 && info->height > 0;
}

VideoProbeInfo optimize_probe_video(const wchar_t* input_path) {
    VideoProbeInfo info{};
    info.file_bytes = get_file_size_bytes(input_path);
    if (info.file_bytes == 0) {
        wcscpy_s(info.error, L"File not found or empty");
        return info;
    }

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(mf_hr)) {
        wcscpy_s(info.error, L"Media Foundation unavailable");
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return info;
    }

    IMFSourceReader* reader = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(input_path, nullptr, &reader);
    if (SUCCEEDED(hr) && reader) {
        info.ok = probe_reader_info(reader, &info);
        reader->Release();
    } else {
        swprintf_s(info.error, L"Cannot open video (hr=0x%08lX)", hr);
    }

    MFShutdown();
    if (SUCCEEDED(com_hr)) CoUninitialize();
    return info;
}

static uint32_t round_even(double v) {
    int32_t n = static_cast<int32_t>(std::lround(v));
    if (n < 16) n = 16;
    return static_cast<uint32_t>((n + 1) & ~1);
}

static void compute_target_params(const VideoProbeInfo& src, const OptimizeOptions& opts,
                                  uint32_t* dst_w, uint32_t* dst_h,
                                  uint32_t* dst_fps, uint32_t* dst_bps) {
    uint32_t max_w = opts.max_width;
    uint32_t max_h = opts.max_height;
    uint32_t cap_fps = opts.target_fps;

    if (max_w == 0 || max_h == 0) {
        uint32_t mon_w = 1920, mon_h = 1080;
        auto mons = desktop_enum_monitors();
        if (!mons.empty()) {
            mon_w = static_cast<uint32_t>(std::max<LONG>(640, mons[0].rect.right - mons[0].rect.left));
            mon_h = static_cast<uint32_t>(std::max<LONG>(360, mons[0].rect.bottom - mons[0].rect.top));
        }
        if (opts.profile == OptimizeProfile::Lite) {
            max_w = std::min<uint32_t>(mon_w, 1280);
            max_h = std::min<uint32_t>(mon_h, 720);
        } else {
            max_w = std::min<uint32_t>(mon_w, 1920);
            max_h = std::min<uint32_t>(mon_h, 1080);
        }
    }

    // Handle portrait wallpapers cleanly without needlessly squashing them.
    if (src.height > src.width && max_w > max_h) {
        std::swap(max_w, max_h);
    }

    double sx = static_cast<double>(max_w) / static_cast<double>(src.width);
    double sy = static_cast<double>(max_h) / static_cast<double>(src.height);
    double scale = std::min({1.0, sx, sy});
    *dst_w = round_even(src.width * scale);
    *dst_h = round_even(src.height * scale);

    if (cap_fps == 0) {
        if (opts.profile == OptimizeProfile::Lite) cap_fps = 24;
        else if (opts.profile == OptimizeProfile::Ultra) cap_fps = 60;
        else cap_fps = 30;
    }
    uint32_t src_fps_int = src.fps > 1.0 ? static_cast<uint32_t>(std::lround(src.fps)) : 30;
    *dst_fps = std::max<uint32_t>(1, std::min(src_fps_int, cap_fps));

    // Crisp desktop-wallpaper bitrate curve (bits per pixel * fps).
    double px_per_sec = static_cast<double>(*dst_w) * static_cast<double>(*dst_h) * static_cast<double>(*dst_fps);
    double bpp = (opts.profile == OptimizeProfile::Ultra) ? 0.080
               : (opts.profile == OptimizeProfile::Lite)  ? 0.105
               : 0.100;
    uint32_t bps = static_cast<uint32_t>(px_per_sec * bpp);
    uint32_t min_bps = 1000000u;
    uint32_t max_bps = (opts.profile == OptimizeProfile::Ultra) ? 12000000u
                     : (opts.profile == OptimizeProfile::Lite)  ? 4000000u
                     : 8000000u;
    bps = std::clamp(bps, min_bps, max_bps);

    // Don't bloat a video that already had a lower bitrate than our target.
    if (src.bitrate_kbps > 300) {
        uint64_t src_bps64 = static_cast<uint64_t>(src.bitrate_kbps) * 1000ULL;
        if (src_bps64 < bps) bps = static_cast<uint32_t>(src_bps64);
    }
    *dst_bps = bps;
}

static bool try_open_reader(const wchar_t* path, bool hw_decode, IMFSourceReader** reader_out) {
    IMFAttributes* attr = nullptr;
    if (FAILED(MFCreateAttributes(&attr, 3)) || !attr) return false;
    attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    if (hw_decode) {
        attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    }
    HRESULT hr = MFCreateSourceReaderFromURL(path, attr, reader_out);
    attr->Release();
    return SUCCEEDED(hr) && *reader_out;
}

static bool configure_reader_nv12(IMFSourceReader* reader, uint32_t w, uint32_t h, bool set_size) {
    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

    IMFMediaType* in_t = nullptr;
    if (FAILED(MFCreateMediaType(&in_t)) || !in_t) return false;
    in_t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (set_size) {
        MFSetAttributeSize(in_t, MF_MT_FRAME_SIZE, w, h);
    }
    HRESULT hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, in_t);
    in_t->Release();
    return SUCCEEDED(hr);
}

static bool configure_writer(const wchar_t* tmp_path, uint32_t w, uint32_t h,
                             uint32_t fps, uint32_t bps, bool hw_encode,
                             IMFSinkWriter** writer_out, DWORD* stream_out,
                             wchar_t* err_out, size_t err_cap) {
    IMFAttributes* wattr = nullptr;
    if (FAILED(MFCreateAttributes(&wattr, 4)) || !wattr) {
        if (err_out) wcscpy_s(err_out, err_cap, L"MFCreateAttributes failed");
        return false;
    }
    wattr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    wattr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    if (hw_encode) {
        wattr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    }
    HRESULT hr = MFCreateSinkWriterFromURL(tmp_path, nullptr, wattr, writer_out);
    wattr->Release();
    if (FAILED(hr) || !*writer_out) {
        if (err_out) swprintf_s(err_out, err_cap, L"SinkWriter open failed (hr=0x%08lX)", hr);
        return false;
    }

    IMFSinkWriter* writer = *writer_out;

    auto set_output_type = [&](bool high_profile) -> HRESULT {
        IMFMediaType* out_t = nullptr;
        if (FAILED(MFCreateMediaType(&out_t)) || !out_t) return E_OUTOFMEMORY;
        out_t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out_t->SetUINT32(MF_MT_AVG_BITRATE, bps);
        out_t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (high_profile) {
            out_t->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        }
        MFSetAttributeSize(out_t, MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(out_t, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(out_t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        HRESULT r = writer->AddStream(out_t, stream_out);
        out_t->Release();
        return r;
    };

    hr = set_output_type(true);
    if (FAILED(hr)) {
        hr = set_output_type(false);
    }
    if (FAILED(hr)) {
        if (err_out) swprintf_s(err_out, err_cap, L"AddStream(H264) failed (hr=0x%08lX)", hr);
        safe_release(*writer_out);
        return false;
    }

    IMFMediaType* in_t = nullptr;
    hr = MFCreateMediaType(&in_t);
    if (FAILED(hr) || !in_t) {
        if (err_out) wcscpy_s(err_out, err_cap, L"MFCreateMediaType(NV12) failed");
        safe_release(*writer_out);
        return false;
    }
    in_t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in_t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(in_t, MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(in_t, MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(in_t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = writer->SetInputMediaType(*stream_out, in_t, nullptr);
    in_t->Release();
    if (FAILED(hr)) {
        if (err_out) swprintf_s(err_out, err_cap, L"SetInputMediaType(NV12) failed (hr=0x%08lX)", hr);
        safe_release(*writer_out);
        return false;
    }

    // Tune encoder for crisp wallpaper quality & 2-second GOP (fast clean loops).
    ICodecAPI* codec = nullptr;
    if (SUCCEEDED(writer->GetServiceForStream(*stream_out, GUID_NULL, IID_PPV_ARGS(&codec))) && codec) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = fps * 2;
        codec->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        v.ulVal = 70; // quality/speed balance
        codec->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);
        codec->Release();
    }

    hr = writer->BeginWriting();
    if (FAILED(hr)) {
        if (err_out) swprintf_s(err_out, err_cap, L"BeginWriting failed (hr=0x%08lX)", hr);
        safe_release(*writer_out);
        return false;
    }
    return true;
}

OptimizeResult optimize_video(const wchar_t* input_path, const OptimizeOptions& opts,
                              OptimizeProgressFn progress_cb, void* ctx) {
    OptimizeResult res{};
    res.src_bytes = get_file_size_bytes(input_path);
    if (res.src_bytes == 0) {
        wcscpy_s(res.error, L"Input file not found or empty");
        return res;
    }

    if (opts.out_path[0]) {
        wcscpy_s(res.out_path, opts.out_path);
    } else if (!optimize_default_output_path(input_path, opts.profile, res.out_path, ARRAYSIZE(res.out_path))) {
        wcscpy_s(res.error, L"Could not build output path");
        return res;
    }

    wchar_t tmp_path[MAX_PATH * 2 + 16]{};
    if (swprintf_s(tmp_path, L"%s.tmp.mp4", res.out_path) <= 0) {
        wcscpy_s(res.error, L"Output path is too long");
        return res;
    }
    DeleteFileW(tmp_path);

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(mf_hr)) {
        wcscpy_s(res.error, L"Media Foundation unavailable");
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return res;
    }

    IMFSourceReader* reader = nullptr;
    IMFSinkWriter* writer = nullptr;
    IMFMediaType* cur = nullptr;
    VideoProbeInfo probe{};
    uint32_t dst_w = 0, dst_h = 0, dst_fps = 30, dst_bps = 6000000;
    DWORD out_stream = 0;
    wchar_t enc_err[128]{};
    bool ok = false;
    bool cancelled = false;
    ULONGLONG t_start = GetTickCount64();

    // Open reader (try HW decode first, fallback to software inbox decoder).
    if (!try_open_reader(input_path, true, &reader) &&
        !try_open_reader(input_path, false, &reader)) {
        wcscpy_s(res.error, L"Failed to open input video");
        goto cleanup;
    }

    probe.file_bytes = res.src_bytes;
    if (!probe_reader_info(reader, &probe)) {
        wcscpy_s(res.error, probe.error[0] ? probe.error : L"Invalid video metadata");
        goto cleanup;
    }
    res.src_w = probe.width;
    res.src_h = probe.height;
    res.src_fps = probe.fps;

    compute_target_params(probe, opts, &dst_w, &dst_h, &dst_fps, &dst_bps);
    res.dst_w = dst_w;
    res.dst_h = dst_h;
    res.dst_fps = dst_fps;
    res.dst_bitrate_kbps = dst_bps / 1000u;

    // Configure NV12 scaled output from reader (handles 4K->1080p/720p via VideoProcessorMFT).
    if (!configure_reader_nv12(reader, dst_w, dst_h, true)) {
        // Retry without hardware transforms in case GPU decoder resists AVP scaling.
        safe_release(reader);
        if (!try_open_reader(input_path, false, &reader) ||
            !configure_reader_nv12(reader, dst_w, dst_h, true)) {
            // Last fallback: keep native dimensions and still optimize bitrate/FPS.
            safe_release(reader);
            if (!try_open_reader(input_path, false, &reader) ||
                !configure_reader_nv12(reader, probe.width, probe.height, false)) {
                wcscpy_s(res.error, L"Failed to configure NV12 video decoder/scaler");
                goto cleanup;
            }
            dst_w = round_even(probe.width);
            dst_h = round_even(probe.height);
            res.dst_w = dst_w;
            res.dst_h = dst_h;
        }
    }

    // Read back negotiated frame size to stay 100% synced with SinkWriter.
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
        UINT32 cw = 0, ch = 0;
        if (SUCCEEDED(MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &cw, &ch)) && cw > 0 && ch > 0) {
            dst_w = cw;
            dst_h = ch;
            res.dst_w = cw;
            res.dst_h = ch;
        }
        cur->Release();
        cur = nullptr;
    }

    if (configure_writer(tmp_path, dst_w, dst_h, dst_fps, dst_bps, true, &writer, &out_stream, enc_err, ARRAYSIZE(enc_err))) {
        res.used_hw_encode = true;
    } else if (configure_writer(tmp_path, dst_w, dst_h, dst_fps, dst_bps, false, &writer, &out_stream, enc_err, ARRAYSIZE(enc_err))) {
        res.used_hw_encode = false;
    } else {
        swprintf_s(res.error, L"H.264 encoder init failed: %s", enc_err[0] ? enc_err : L"unknown");
        goto cleanup;
    }

    {
        const LONGLONG frame_dur = 10000000LL / static_cast<LONGLONG>(dst_fps);
        const LONGLONG half_step = frame_dur / 2;
        const LONGLONG total_dur = static_cast<LONGLONG>(probe.duration_sec * 10000000.0);
        LONGLONG next_pts = 0;
        LONGLONG out_index = 0;
        LONGLONG first_ts = 0;
        bool have_first_ts = false;
        int last_pct = -1;
        ULONGLONG last_cb = 0;

        for (;;) {
            DWORD stream_idx = 0, flags = 0;
            LONGLONG sample_ts = 0;
            IMFSample* sample = nullptr;
            HRESULT hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                            &stream_idx, &flags, &sample_ts, &sample);
            if (FAILED(hr)) {
                safe_release(sample);
                swprintf_s(res.error, L"Decode failed (hr=0x%08lX)", hr);
                goto cleanup;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                safe_release(sample);
                break;
            }
            if (!sample) continue;

            if (!have_first_ts) {
                first_ts = sample_ts;
                have_first_ts = true;
            }
            LONGLONG rel_ts = sample_ts - first_ts;
            if (rel_ts < 0) rel_ts = 0;

            // Clean FPS decimation (e.g. 60fps -> 30fps drops every other frame smoothly).
            if (out_index == 0 || rel_ts + half_step >= next_pts) {
                LONGLONG out_ts = out_index * frame_dur;
                sample->SetSampleTime(out_ts);
                sample->SetSampleDuration(frame_dur);
                hr = writer->WriteSample(out_stream, sample);
                safe_release(sample);
                if (FAILED(hr)) {
                    swprintf_s(res.error, L"Encode failed (hr=0x%08lX)", hr);
                    goto cleanup;
                }
                ++out_index;
                next_pts = out_index * frame_dur;

                if (progress_cb) {
                    ULONGLONG now = GetTickCount64();
                    int pct = (total_dur > 0)
                        ? std::clamp(static_cast<int>((rel_ts * 100) / total_dur), 0, 99)
                        : 0;
                    if (pct != last_pct && (now - last_cb >= 120 || pct >= 99)) {
                        last_pct = pct;
                        last_cb = now;
                        double elapsed = (now - t_start) / 1000.0;
                        double eta = (pct > 2) ? (elapsed * (100.0 - pct) / pct) : 0.0;
                        if (!progress_cb(pct, res.src_w, res.src_h, dst_w, dst_h, dst_fps, eta, ctx)) {
                            cancelled = true;
                            goto cleanup;
                        }
                    }
                }
            } else {
                safe_release(sample);
            }
        }

        if (out_index == 0) {
            wcscpy_s(res.error, L"No video frames decoded");
            goto cleanup;
        }

        HRESULT fhr = writer->Finalize();
        safe_release(writer);
        if (FAILED(fhr)) {
            swprintf_s(res.error, L"Finalize failed (hr=0x%08lX)", fhr);
            goto cleanup;
        }

        if (!MoveFileExW(tmp_path, res.out_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            swprintf_s(res.error, L"Could not move output file (err=%lu)", GetLastError());
            goto cleanup;
        }

        res.dst_bytes = get_file_size_bytes(res.out_path);
        res.elapsed_sec = (GetTickCount64() - t_start) / 1000.0;
        if (progress_cb) {
            progress_cb(100, res.src_w, res.src_h, dst_w, dst_h, dst_fps, 0.0, ctx);
        }
        ok = true;
    }

cleanup:
    safe_release(writer);
    safe_release(reader);
    if (!ok) {
        DeleteFileW(tmp_path);
    }
    MFShutdown();
    if (SUCCEEDED(com_hr)) CoUninitialize();
    res.ok = ok;
    res.cancelled = cancelled;
    return res;
}

} // namespace lelive
