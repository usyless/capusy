#pragma once

#include "audio_capture.hpp"
#include "capture.hpp"
#include "common.hpp"
#include "recording_logic.hpp"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <strmif.h>
#include <wincodec.h>
#include <wil/com.h>
#include <wil/resource.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace capusy {

struct RecordingConfig {
    RecordFormat format = RecordFormat::Mp4;
    VideoCodec codec = VideoCodec::H264;
    H264Profile h264_profile = H264Profile::High;
    RateControlMode rate_control = RateControlMode::Vbr;
    uint32_t fps = 30;
    uint32_t bitrate_mbps = 12;
    uint32_t quality = 80;
    uint32_t scale_pct = 100;
    uint32_t keyframe_s = RECORD_KEYFRAME_AUTO;
    bool hw_accel = true;
    bool fragmented_mp4 = false;
    uint32_t audio_bitrate_kbps = 192;
    uint32_t audio_sample_rate = 48000;
    uint32_t audio_channels = 2;
    uint32_t gif_colors = 256;
    bool gif_dither = false;
    bool include_cursor = true;
    bool record_desktop_audio = true;
    bool record_mic_audio = false;
    std::string desktop_device_id;
    std::string mic_device_id;
};

struct RecordingResult {
    bool ok = false;
    bool cancelled = false;
    fs::path path;
    std::string format_label;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t duration_ms = 0;
    uint64_t size_bytes = 0;
    std::optional<ui::Raster> first_frame; // top-down 32bpp BGRA thumbnail for corner toast
    std::string error;
};

struct CodecEncoderSupport {
    bool hardware = false;
    bool software = false;
    [[nodiscard]] constexpr bool any() const noexcept { return hardware || software; }
};

/// Probes whether Windows Media Foundation has hardware and/or software video encoder MFTs for `subtype`.
/// Safe to call from STA (UI thread) or MTA (worker threads).
[[nodiscard]] inline CodecEncoderSupport probe_video_encoder_support(const GUID& subtype) noexcept {
    CodecEncoderSupport sup{};
    bool com_inited = false;
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(com_hr)) com_inited = true;
    const auto com_guard = wil::scope_exit([&] {
        if (com_inited) CoUninitialize();
    });

    if (FAILED(MFStartup(MF_VERSION))) return sup;
    const auto mf_guard = wil::scope_exit([] { MFShutdown(); });

    MFT_REGISTER_TYPE_INFO out_info{};
    out_info.guidMajorType = MFMediaType_Video;
    out_info.guidSubtype = subtype;

    const auto has_mft = [&](DWORD flags) noexcept -> bool {
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, &out_info, &activates, &count);
        if (SUCCEEDED(hr) && activates) {
            for (UINT32 i = 0; i < count; ++i) {
                if (activates[i]) activates[i]->Release();
            }
            CoTaskMemFree(static_cast<void*>(activates));
        }
        return SUCCEEDED(hr) && count > 0;
    };

    sup.hardware = has_mft(static_cast<DWORD>(MFT_ENUM_FLAG_HARDWARE) | static_cast<DWORD>(MFT_ENUM_FLAG_SORTANDFILTER));
    sup.software = has_mft(static_cast<DWORD>(MFT_ENUM_FLAG_SYNCMFT) | static_cast<DWORD>(MFT_ENUM_FLAG_ASYNCMFT) |
                           static_cast<DWORD>(MFT_ENUM_FLAG_SORTANDFILTER));
    return sup;
}

/// Probes whether Windows Media Foundation has at least one HEVC (H.265) video encoder MFT available.
/// Safe to call from STA (UI thread) or MTA (worker threads).
[[nodiscard]] inline bool is_hevc_encoder_available(bool allow_hw = true) noexcept {
    const CodecEncoderSupport sup = probe_video_encoder_support(MFVideoFormat_HEVC);
    return allow_hw ? sup.any() : sup.software;
}

/// Probes whether Windows Media Foundation has hardware and/or software AV1 video encoder MFTs available.
/// Safe to call from STA (UI thread) or MTA (worker threads).
[[nodiscard]] inline CodecEncoderSupport probe_av1_encoder_support() noexcept {
    return probe_video_encoder_support(MFVideoFormat_AV1);
}

/// Temporarily opts the current process out of Windows 11 EcoQoS / background timer-resolution throttling
/// while a recording is active (critical for tray-only full-screen recordings with no visible window).
class RecordingPowerThrottleGuard {
public:
    RecordingPowerThrottleGuard() noexcept {
        constexpr ULONG kExecSpeed = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        constexpr ULONG kIgnoreTimer = 0x4u; // PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION (Win11 22H2+)
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        state.ControlMask = kExecSpeed | kIgnoreTimer;
        state.StateMask = 0u;
        if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state))) {
            applied_ = true;
            return;
        }
        state.ControlMask = kExecSpeed;
        state.StateMask = 0u;
        if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state))) {
            applied_ = true;
        }
    }
    RecordingPowerThrottleGuard(const RecordingPowerThrottleGuard&) = delete;
    RecordingPowerThrottleGuard& operator=(const RecordingPowerThrottleGuard&) = delete;
    RecordingPowerThrottleGuard(RecordingPowerThrottleGuard&&) = delete;
    RecordingPowerThrottleGuard& operator=(RecordingPowerThrottleGuard&&) = delete;
    ~RecordingPowerThrottleGuard() {
        if (!applied_) return;
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        state.ControlMask = 0u;
        state.StateMask = 0u;
        (void)SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
    }

private:
    bool applied_ = false;
};

/// Registers the current thread with Windows MMCSS (e.g. `L"Capture"` or `L"Pro Audio"`) for deterministic
/// multimedia scheduling even behind fullscreen games, reverting automatically on scope exit.
class MmcssThreadGuard {
public:
    explicit MmcssThreadGuard(const wchar_t* task_name) noexcept {
        mod_ = LoadLibraryW(L"avrt.dll");
        if (!mod_) return;
        using SetFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
        auto* set_fn = reinterpret_cast<SetFn>(GetProcAddress(mod_, "AvSetMmThreadCharacteristicsW"));
        revert_fn_ = reinterpret_cast<RevertFn>(GetProcAddress(mod_, "AvRevertMmThreadCharacteristics"));
        if (set_fn && revert_fn_) {
            DWORD task_idx = 0u;
            handle_ = set_fn(task_name, &task_idx);
        }
        if (!handle_) {
            FreeLibrary(mod_);
            mod_ = nullptr;
            revert_fn_ = nullptr;
        }
    }
    MmcssThreadGuard(const MmcssThreadGuard&) = delete;
    MmcssThreadGuard& operator=(const MmcssThreadGuard&) = delete;
    MmcssThreadGuard(MmcssThreadGuard&&) = delete;
    MmcssThreadGuard& operator=(MmcssThreadGuard&&) = delete;
    ~MmcssThreadGuard() {
        if (handle_ && revert_fn_) (void)revert_fn_(handle_);
        if (mod_) FreeLibrary(mod_);
    }

private:
    using RevertFn = BOOL(WINAPI*)(HANDLE);
    HMODULE mod_ = nullptr;
    RevertFn revert_fn_ = nullptr;
    HANDLE handle_ = nullptr;
};

/// High-resolution frame pacer using Windows 10 1803+ `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` (~0.5 ms granularity)
/// plus a brief final yield window so 60–240 FPS recordings hit accurate frame intervals without global `timeBeginPeriod`.
/// Falls back to scoped `timeBeginPeriod(1)` only if high-resolution waitable timer creation fails.
class HighResFramePacer {
public:
    HighResFramePacer() noexcept {
        timer_.reset(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
        if (!timer_) {
            winmm_ = LoadLibraryW(L"winmm.dll");
            if (winmm_) {
                using PeriodFn = UINT(WINAPI*)(UINT);
                auto* begin_fn = reinterpret_cast<PeriodFn>(GetProcAddress(winmm_, "timeBeginPeriod"));
                end_period_fn_ = reinterpret_cast<PeriodFn>(GetProcAddress(winmm_, "timeEndPeriod"));
                if (begin_fn && end_period_fn_ && begin_fn(1u) == 0u) {
                    period_active_ = true;
                } else {
                    FreeLibrary(winmm_);
                    winmm_ = nullptr;
                    end_period_fn_ = nullptr;
                }
            }
        }
    }
    HighResFramePacer(const HighResFramePacer&) = delete;
    HighResFramePacer& operator=(const HighResFramePacer&) = delete;
    HighResFramePacer(HighResFramePacer&&) = delete;
    HighResFramePacer& operator=(HighResFramePacer&&) = delete;
    ~HighResFramePacer() {
        if (period_active_ && end_period_fn_) (void)end_period_fn_(1u);
        if (winmm_) FreeLibrary(winmm_);
    }

    void wait_until(std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& stop_flag) noexcept {
        using namespace std::chrono;
        constexpr auto SPIN_WINDOW = microseconds{500};
        constexpr auto MAX_SLICE = milliseconds{25};
        for (;;) {
            if (stop_flag.load(std::memory_order_acquire)) return;
            const auto now = steady_clock::now();
            if (now >= deadline) return;
            const auto rem = deadline - now;
            if (timer_ && rem > SPIN_WINDOW) {
                const auto sleep_dur = std::min(rem - SPIN_WINDOW, duration_cast<steady_clock::duration>(MAX_SLICE));
                const auto sleep_100ns = duration_cast<nanoseconds>(sleep_dur).count() / 100ll;
                if (sleep_100ns > 0) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -sleep_100ns;
                    if (SetWaitableTimerEx(timer_.get(), &due, 0, nullptr, nullptr, nullptr, 0)) {
                        WaitForSingleObject(timer_.get(), INFINITE);
                        continue;
                    }
                }
            }
            if (rem > milliseconds{2}) {
                std::this_thread::sleep_until(std::min(deadline, now + milliseconds{10}));
            } else {
                YieldProcessor();
            }
        }
    }

private:
    using PeriodFn = UINT(WINAPI*)(UINT);
    wil::unique_handle timer_;
    HMODULE winmm_ = nullptr;
    PeriodFn end_period_fn_ = nullptr;
    bool period_active_ = false;
};

/// Native Windows Media Foundation (MP4 H.264/HEVC/AV1 + AAC, WMV9 + WMA) and WIC Animated GIF region screen recorder.
/// Zero external binaries; captures video via Windows.Graphics.Capture + Direct3D 11 GPU pipeline (zero-copy DXGI NV12
/// for hardware MP4 encoding, GPU-scaled staging readback for SW/WMV/GIF) and desktop/mic audio via WASAPI.
class RegionRecorder {
public:
    RegionRecorder() = default;
    RegionRecorder(const RegionRecorder&) = delete;
    RegionRecorder& operator=(const RegionRecorder&) = delete;
    RegionRecorder(RegionRecorder&&) = delete;
    RegionRecorder& operator=(RegionRecorder&&) = delete;
    ~RegionRecorder() { stop_sync(); }

    std::function<void(RecordingResult&&)> on_finished;

    [[nodiscard]] bool recording() const noexcept { return active_.load(std::memory_order_acquire); }
    [[nodiscard]] bool desktop_audio_active() const noexcept { return desktop_audio_active_.load(std::memory_order_acquire); }
    [[nodiscard]] bool mic_audio_active() const noexcept { return mic_audio_active_.load(std::memory_order_acquire); }
    [[nodiscard]] RECT region() const noexcept { return region_; }

    [[nodiscard]] uint64_t elapsed_ms() const noexcept {
        if (!active_.load(std::memory_order_acquire)) return 0;
        const auto now = std::chrono::steady_clock::now();
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time_).count());
    }

    bool start(RECT region, const fs::path& output_path, RecordingConfig cfg = {}) {
        if (active_.load(std::memory_order_acquire)) return false;
        stop_sync();

        cfg.fps = effective_record_fps(cfg.fps, cfg.format);
        cfg.bitrate_mbps = clamp_record_bitrate_mbps(cfg.bitrate_mbps);
        cfg.quality = clamp_record_quality(cfg.quality);
        cfg.scale_pct = clamp_record_scale_pct(cfg.scale_pct);
        cfg.keyframe_s = clamp_record_keyframe_s(cfg.keyframe_s);
        cfg.audio_bitrate_kbps = normalize_audio_bitrate_kbps(cfg.audio_bitrate_kbps);
        cfg.audio_sample_rate = normalize_audio_sample_rate(cfg.audio_sample_rate);
        cfg.audio_channels = normalize_audio_channels(cfg.audio_channels);
        cfg.gif_colors = normalize_gif_colors(cfg.gif_colors);

        const bool require_even = record_format_uses_mf(cfg.format);
        uint32_t src_w = static_cast<uint32_t>(std::max<LONG>(0, region.right - region.left));
        uint32_t src_h = static_cast<uint32_t>(std::max<LONG>(0, region.bottom - region.top));
        if (require_even) {
            src_w &= ~1u;
            src_h &= ~1u;
        }
        src_w = std::max(src_w, 16u);
        src_h = std::max(src_h, 16u);

        region_ = RECT{
            .left = region.left,
            .top = region.top,
            .right = region.left + static_cast<LONG>(src_w),
            .bottom = region.top + static_cast<LONG>(src_h),
        };
        const auto [out_w, out_h] = compute_scaled_video_dimensions(src_w, src_h, cfg.scale_pct, require_even);

        const bool want_audio = record_format_supports_audio(cfg.format);
        stop_requested_.store(false, std::memory_order_release);
        cancel_requested_.store(false, std::memory_order_release);
        desktop_audio_active_.store(want_audio && cfg.record_desktop_audio, std::memory_order_release);
        mic_audio_active_.store(want_audio && cfg.record_mic_audio, std::memory_order_release);
        active_.store(true, std::memory_order_release);
        start_time_ = std::chrono::steady_clock::now();

        worker_ = std::jthread([this, r = region_, src_w, src_h, out_w, out_h, output_path, cfg = std::move(cfg)] { // NOLINT(bugprone-exception-escape)
            RecordingResult res;
            try {
                res = (cfg.format == RecordFormat::Gif)
                    ? run_gif_worker(r, src_w, src_h, out_w, out_h, output_path, cfg)
                    : run_mf_worker(r, src_w, src_h, out_w, out_h, output_path, cfg);
            } catch (...) {
                res.ok = false;
                res.error = "Recording worker failed unexpectedly";
            }
            desktop_audio_active_.store(false, std::memory_order_release);
            mic_audio_active_.store(false, std::memory_order_release);
            active_.store(false, std::memory_order_release);
            if (on_finished) on_finished(std::move(res));
            // Purge large video/GIF buffers freed on this worker thread immediately,
            // even while HistoryWindow or SettingsWindow remains open.
            collect_heap_memory(true);
        });
        return true;
    }

    void request_stop() noexcept {
        stop_requested_.store(true, std::memory_order_release);
    }

    void request_cancel() noexcept {
        cancel_requested_.store(true, std::memory_order_release);
        stop_requested_.store(true, std::memory_order_release);
    }

    void stop_sync() noexcept {
        stop_requested_.store(true, std::memory_order_release);
        if (worker_.joinable()) worker_.join();
        desktop_audio_active_.store(false, std::memory_order_release);
        mic_audio_active_.store(false, std::memory_order_release);
        active_.store(false, std::memory_order_release);
    }

private:
    static std::vector<WgcMonitorRect> enumerate_wgc_monitors() {
        const auto mons = enumerate_monitors();
        std::vector<WgcMonitorRect> out;
        out.reserve(mons.size());
        for (const MonitorInfo& m : mons) {
            if (m.hmon) out.push_back(WgcMonitorRect{.hmon = m.hmon, .rect = m.rect});
        }
        return out;
    }

    static UINT32 to_mf_h264_profile(H264Profile p) noexcept {
        switch (p) {
            case H264Profile::Baseline: return eAVEncH264VProfile_Base;
            case H264Profile::Main: return eAVEncH264VProfile_Main;
            case H264Profile::High: return eAVEncH264VProfile_High;
        }
        return eAVEncH264VProfile_High;
    }

    static UINT32 to_mf_rate_control(RateControlMode m) noexcept {
        switch (m) {
            case RateControlMode::Vbr: return eAVEncCommonRateControlMode_UnconstrainedVBR;
            case RateControlMode::Quality: return eAVEncCommonRateControlMode_Quality;
            case RateControlMode::Cbr: return eAVEncCommonRateControlMode_CBR;
        }
        return eAVEncCommonRateControlMode_UnconstrainedVBR;
    }

    static void apply_codec_api_best_effort(IMFSinkWriter* writer, DWORD stream_idx,
                                            const RecordingConfig& cfg, uint32_t fps,
                                            uint32_t bitrate, uint32_t eff_quality) noexcept {
        wil::com_ptr<ICodecAPI> codec_api;
        if (FAILED(writer->GetServiceForStream(stream_idx, GUID_NULL, IID_PPV_ARGS(&codec_api))) || !codec_api) {
            return;
        }
        const auto set_u32 = [&](const GUID& prop, UINT32 val) noexcept -> HRESULT {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = val;
            return codec_api->SetValue(&prop, &v);
        };
        if (cfg.rate_control == RateControlMode::Quality) {
            const HRESULT rc_hr = set_u32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
            const HRESULT q_hr = SUCCEEDED(rc_hr) ? set_u32(CODECAPI_AVEncCommonQuality, eff_quality) : E_FAIL;
            if (FAILED(rc_hr) || FAILED(q_hr)) {
                // Encoder MFT rejected Quality mode: explicitly fall back to resolution-scaled VBR.
                (void)set_u32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_UnconstrainedVBR);
                (void)set_u32(CODECAPI_AVEncCommonMeanBitRate, bitrate);
            }
        } else {
            (void)set_u32(CODECAPI_AVEncCommonRateControlMode, to_mf_rate_control(cfg.rate_control));
            (void)set_u32(CODECAPI_AVEncCommonMeanBitRate, bitrate);
        }
        if (cfg.keyframe_s > RECORD_KEYFRAME_AUTO) {
            (void)set_u32(CODECAPI_AVEncMPVGOPSize, std::max<uint32_t>(1u, fps * cfg.keyframe_s));
        }
    }

    /// Probes the active encoder MFT's `AVEncCommonQuality` -> `AVEncVideoEncodeQP` endpoints
    /// (`q=0` and `q=100`) and calibrates `AVEncCommonQuality` to hit `target_qp` consistently across
    /// AMD, NVIDIA, Intel, and Microsoft software encoders. Always restores `fallback_quality` if
    /// the encoder does not expose a valid H.264/HEVC QP range.
    static void calibrate_quality_mode_qp(IMFSinkWriter* writer, DWORD stream_idx,
                                          uint32_t target_qp, uint32_t fallback_quality) noexcept {
        wil::com_ptr<ICodecAPI> codec_api;
        if (FAILED(writer->GetServiceForStream(stream_idx, GUID_NULL, IID_PPV_ARGS(&codec_api))) || !codec_api) {
            return;
        }

        // Only calibrate if the encoder is actually in Quality rate-control mode.
        {
            VARIANT vrc{};
            VariantInit(&vrc);
            const HRESULT hr_rc = codec_api->GetValue(&CODECAPI_AVEncCommonRateControlMode, &vrc);
            const bool in_quality_mode = SUCCEEDED(hr_rc) && vrc.vt == VT_UI4 &&
                                         vrc.ulVal == eAVEncCommonRateControlMode_Quality;
            VariantClear(&vrc);
            if (!in_quality_mode) return;
        }

        const auto set_u32 = [&](const GUID& prop, UINT32 val) noexcept -> HRESULT {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = val;
            return codec_api->SetValue(&prop, &v);
        };

        const auto probe_qp_at = [&](UINT32 q) noexcept -> std::optional<uint32_t> {
            if (FAILED(set_u32(CODECAPI_AVEncCommonQuality, q))) return std::nullopt;
            VARIANT vqp{};
            VariantInit(&vqp);
            const HRESULT hr = codec_api->GetValue(&CODECAPI_AVEncVideoEncodeQP, &vqp);
            std::optional<uint32_t> qp;
            if (SUCCEEDED(hr)) {
                if (vqp.vt == VT_UI8) {
                    qp = static_cast<uint32_t>(vqp.ullVal & 0xFFFFull);
                } else if (vqp.vt == VT_UI4) {
                    qp = static_cast<uint32_t>(vqp.ulVal & 0xFFFFu);
                }
            }
            VariantClear(&vqp);
            return qp;
        };

        uint32_t final_quality = fallback_quality;
        if (const auto qp_at_0 = probe_qp_at(0u)) {
            if (const auto qp_at_100 = probe_qp_at(100u)) {
                if (const auto solved = solve_mf_quality_for_target_qp(target_qp, *qp_at_0, *qp_at_100)) {
                    final_quality = *solved;
                }
            }
        }
        (void)set_u32(CODECAPI_AVEncCommonQuality, final_quality);
    }

    enum class VideoInputMode : uint8_t {
        DxgiNv12,
        CpuNv12,
        CpuRgb32,
    };

    static bool configure_video_stream(IMFSinkWriter* writer, uint32_t w, uint32_t h, uint32_t fps,
                                       const RecordingConfig& cfg, VideoCodec effective_codec, VideoInputMode input_mode,
                                       DWORD& out_stream_idx, std::string& err) {
        const bool use_nv12 = (input_mode != VideoInputMode::CpuRgb32);
        const uint32_t eff_quality = compute_effective_mf_quality(cfg.quality, w, h);
        const uint32_t target_qp = compute_target_encode_qp(cfg.quality, w, h);
        const uint32_t target_bitrate = (cfg.rate_control == RateControlMode::Quality)
            ? estimate_quality_hint_bitrate_bps(cfg.quality, w, h, fps, effective_codec, cfg.format)
            : (cfg.bitrate_mbps * 1'000'000u);

        wil::com_ptr<IMFMediaType> out_type;
        if (FAILED(MFCreateMediaType(&out_type)) || !out_type) {
            err = "MFCreateMediaType (video output) failed";
            return false;
        }
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (cfg.format == RecordFormat::Wmv) {
            out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_WMV3);
        } else if (effective_codec == VideoCodec::Av1) {
            out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_AV1);
        } else if (effective_codec == VideoCodec::Hevc) {
            out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_HEVC);
        } else {
            out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            out_type->SetUINT32(MF_MT_MPEG2_PROFILE, to_mf_h264_profile(cfg.h264_profile));
        }
        out_type->SetUINT32(MF_MT_AVG_BITRATE, target_bitrate);
        out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (use_nv12 && cfg.format == RecordFormat::Mp4) {
            out_type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            out_type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            out_type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            out_type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        }
        MFSetAttributeSize(out_type.get(), MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(out_type.get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(out_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        if (FAILED(writer->AddStream(out_type.get(), &out_stream_idx))) {
            if (cfg.format == RecordFormat::Wmv) {
                err = "Failed to add WMV9 output stream";
            } else if (effective_codec == VideoCodec::Av1) {
                err = "Failed to add AV1 output stream";
            } else if (effective_codec == VideoCodec::Hevc) {
                err = "Failed to add HEVC output stream";
            } else {
                err = "Failed to add H.264 output stream";
            }
            return false;
        }

        // Input stream: GPU NV12 surface (zero-copy HW path), GPU-converted CPU NV12 (SW / WMV), or RGB32 fallback.
        wil::com_ptr<IMFMediaType> in_type;
        if (FAILED(MFCreateMediaType(&in_type)) || !in_type) {
            err = "MFCreateMediaType (video input) failed";
            return false;
        }
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (use_nv12) {
            in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, w);
            in_type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            in_type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            in_type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            in_type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        } else {
            in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, w * 4u);
        }
        in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(in_type.get(), MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(in_type.get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(in_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        wil::com_ptr<IMFAttributes> enc_params;
        if (SUCCEEDED(MFCreateAttributes(&enc_params, 4)) && enc_params) {
            enc_params->SetUINT32(CODECAPI_AVEncCommonRateControlMode, to_mf_rate_control(cfg.rate_control));
            if (cfg.rate_control == RateControlMode::Quality) {
                enc_params->SetUINT32(CODECAPI_AVEncCommonQuality, eff_quality);
            } else {
                enc_params->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, target_bitrate);
            }
            if (cfg.keyframe_s > RECORD_KEYFRAME_AUTO) {
                enc_params->SetUINT32(CODECAPI_AVEncMPVGOPSize, std::max<uint32_t>(1u, fps * cfg.keyframe_s));
            }
        }

        if (FAILED(writer->SetInputMediaType(out_stream_idx, in_type.get(), enc_params.get()))) {
            // Some hardware or WMV MFTs reject CodecAPI attributes during SetInputMediaType; retry cleanly and apply best-effort.
            if (FAILED(writer->SetInputMediaType(out_stream_idx, in_type.get(), nullptr))) {
                if (input_mode == VideoInputMode::DxgiNv12) {
                    err = "Failed to configure NV12 DXGI input media type";
                } else if (input_mode == VideoInputMode::CpuNv12) {
                    err = "Failed to configure NV12 input media type";
                } else {
                    err = "Failed to configure RGB32 input media type";
                }
                return false;
            }
            apply_codec_api_best_effort(writer, out_stream_idx, cfg, fps, target_bitrate, eff_quality);
        }

        if (cfg.rate_control == RateControlMode::Quality &&
            cfg.format == RecordFormat::Mp4 &&
            effective_codec != VideoCodec::Av1) {
            calibrate_quality_mode_qp(writer, out_stream_idx, target_qp, eff_quality);
        }
        return true;
    }

    static bool configure_aac_audio_stream(IMFSinkWriter* writer, uint32_t bitrate_kbps, uint32_t sample_rate,
                                           uint32_t channels, DWORD& out_stream_idx,
                                           uint32_t& actual_sample_rate, uint32_t& actual_channels) {
        wil::com_ptr<IMFMediaType> out_type;
        if (FAILED(MFCreateMediaType(&out_type)) || !out_type) return false;
        const uint32_t bytes_per_sec = (bitrate_kbps * 1000u) / 8u;
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        out_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        out_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        out_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sample_rate);
        out_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
        out_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bytes_per_sec);
        out_type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        out_type->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);

        if (FAILED(writer->AddStream(out_type.get(), &out_stream_idx))) return false;

        wil::com_ptr<IMFMediaType> in_type;
        if (FAILED(MFCreateMediaType(&in_type)) || !in_type) return false;
        const uint32_t block_align = channels * 2u;
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        in_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        in_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        in_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sample_rate);
        in_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
        in_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align);
        in_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sample_rate * block_align);

        if (FAILED(writer->SetInputMediaType(out_stream_idx, in_type.get(), nullptr))) return false;
        actual_sample_rate = sample_rate;
        actual_channels = channels;
        return true;
    }

    static bool configure_wma_audio_stream(IMFSinkWriter* writer, uint32_t bitrate_kbps, uint32_t sample_rate,
                                           uint32_t channels, DWORD& out_stream_idx,
                                           uint32_t& actual_sample_rate, uint32_t& actual_channels) {
        const DWORD flags = (static_cast<DWORD>(MFT_ENUM_FLAG_ALL) & ~static_cast<DWORD>(MFT_ENUM_FLAG_FIELDOFUSE)) |
                            static_cast<DWORD>(MFT_ENUM_FLAG_SORTANDFILTER);
        const uint32_t target_bps = (bitrate_kbps * 1000u) / 8u;

        wil::com_ptr<IMFMediaType> best_type;
        uint64_t best_score = std::numeric_limits<uint64_t>::max();
        uint32_t best_sr = sample_rate;
        uint32_t best_ch = channels;

        const std::array<GUID, 2> subtypes = {MFAudioFormat_WMAudioV9, MFAudioFormat_WMAudioV8};
        for (const GUID& sub : subtypes) {
            wil::com_ptr<IMFCollection> coll;
            if (FAILED(MFTranscodeGetAudioOutputAvailableTypes(sub, flags, nullptr, &coll)) || !coll) continue;
            DWORD count = 0;
            if (FAILED(coll->GetElementCount(&count))) continue;
            for (DWORD i = 0; i < count; ++i) {
                wil::com_ptr<IUnknown> unk;
                if (FAILED(coll->GetElement(i, &unk)) || !unk) continue;
                wil::com_ptr<IMFMediaType> mt;
                if (FAILED(unk->QueryInterface(IID_PPV_ARGS(&mt))) || !mt) continue;
                UINT32 ch = 0;
                UINT32 sr = 0;
                UINT32 bps = 0;
                UINT32 bits = 16;
                (void)mt->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
                (void)mt->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
                (void)mt->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &bps);
                (void)mt->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
                if ((ch != 1u && ch != 2u) || sr == 0 || bits != 16u) continue;

                const uint64_t ch_pen = (ch == channels) ? 0ull : 10'000'000ull;
                const uint64_t sr_pen = (sr == sample_rate) ? 0ull : 1'000'000ull;
                const uint64_t bps_diff = (bps > target_bps) ? (bps - target_bps) : (target_bps - bps);
                const uint64_t score = ch_pen + sr_pen + bps_diff;
                if (score < best_score) {
                    best_score = score;
                    best_type = mt;
                    best_sr = sr;
                    best_ch = ch;
                }
            }
            if (best_type) break;
        }
        if (!best_type) return false;

        if (FAILED(writer->AddStream(best_type.get(), &out_stream_idx))) return false;

        wil::com_ptr<IMFMediaType> in_type;
        if (FAILED(MFCreateMediaType(&in_type)) || !in_type) return false;
        const uint32_t block_align = best_ch * 2u;
        in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        in_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        in_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        in_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, best_sr);
        in_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, best_ch);
        in_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_align);
        in_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, best_sr * block_align);

        if (FAILED(writer->SetInputMediaType(out_stream_idx, in_type.get(), nullptr))) return false;
        actual_sample_rate = best_sr;
        actual_channels = best_ch;
        return true;
    }

    static bool configure_audio_stream(IMFSinkWriter* writer, const RecordingConfig& cfg, DWORD& out_stream_idx,
                                       uint32_t& actual_sample_rate, uint32_t& actual_channels) {
        if (cfg.format == RecordFormat::Wmv) {
            return configure_wma_audio_stream(writer, cfg.audio_bitrate_kbps, cfg.audio_sample_rate,
                                              cfg.audio_channels, out_stream_idx, actual_sample_rate, actual_channels);
        }
        return configure_aac_audio_stream(writer, cfg.audio_bitrate_kbps, cfg.audio_sample_rate,
                                          cfg.audio_channels, out_stream_idx, actual_sample_rate, actual_channels);
    }

    struct AudioSampleSlot {
        wil::com_ptr<IMFSample> sample;
        wil::com_ptr<IMFMediaBuffer> buf;
        ULONG idle_sample_refs = 1;
        ULONG idle_buf_refs = 2;
    };

    struct AudioSamplePool {
        static constexpr size_t MAX_SLOTS = 8u;
        DWORD chunk_bytes = 0;
        std::vector<AudioSampleSlot> slots;

        static ULONG ref_count(IUnknown* p) noexcept {
            if (!p) return 0;
            p->AddRef();
            return p->Release();
        }

        bool acquire(DWORD bytes, wil::com_ptr<IMFSample>& out_sample, wil::com_ptr<IMFMediaBuffer>& out_buf) {
            if (chunk_bytes != bytes) {
                slots.clear();
                chunk_bytes = bytes;
            }
            for (const AudioSampleSlot& s : slots) {
                if (s.sample && s.buf &&
                    ref_count(s.sample.get()) <= s.idle_sample_refs &&
                    ref_count(s.buf.get()) <= s.idle_buf_refs) {
                    (void)s.sample->DeleteAllItems();
                    out_sample = s.sample;
                    out_buf = s.buf;
                    return true;
                }
            }
            wil::com_ptr<IMFMediaBuffer> fresh_buf;
            wil::com_ptr<IMFSample> fresh_sample;
            if (FAILED(MFCreateMemoryBuffer(bytes, &fresh_buf)) || !fresh_buf ||
                FAILED(MFCreateSample(&fresh_sample)) || !fresh_sample ||
                FAILED(fresh_sample->AddBuffer(fresh_buf.get()))) {
                return false;
            }
            if (slots.size() < MAX_SLOTS) {
                AudioSampleSlot slot;
                slot.sample = std::move(fresh_sample);
                slot.buf = std::move(fresh_buf);
                slot.idle_sample_refs = ref_count(slot.sample.get());
                slot.idle_buf_refs = ref_count(slot.buf.get());
                out_sample = slot.sample;
                out_buf = slot.buf;
                slots.push_back(std::move(slot));
            } else {
                out_sample = std::move(fresh_sample);
                out_buf = std::move(fresh_buf);
            }
            return true;
        }
    };

    static bool write_audio_chunk(IMFSinkWriter* writer, std::mutex& writer_mx, DWORD audio_stream_idx,
                                  AudioSamplePool& pool, const int16_t* pcm16, uint32_t frames,
                                  uint32_t sample_rate, uint32_t channels, uint64_t sample_offset_frames) {
        const auto bytes = static_cast<DWORD>(static_cast<size_t>(frames) * static_cast<size_t>(channels) * sizeof(int16_t));
        wil::com_ptr<IMFMediaBuffer> buf;
        wil::com_ptr<IMFSample> sample;
        if (!pool.acquire(bytes, sample, buf)) {
            return false;
        }
        BYTE* dst = nullptr;
        if (FAILED(buf->Lock(&dst, nullptr, nullptr)) || !dst) return false;
        std::memcpy(dst, pcm16, bytes);
        buf->Unlock();
        buf->SetCurrentLength(bytes);

        const auto ts_100ns = static_cast<LONGLONG>((sample_offset_frames * 10'000'000ull) / sample_rate);
        const auto dur_100ns = static_cast<LONGLONG>((static_cast<uint64_t>(frames) * 10'000'000ull) / sample_rate);
        sample->SetSampleTime(ts_100ns);
        sample->SetSampleDuration(dur_100ns);

        const std::scoped_lock lk{writer_mx};
        return SUCCEEDED(writer->WriteSample(audio_stream_idx, sample.get()));
    }

    RecordingResult run_mf_worker(RECT region, uint32_t src_w, uint32_t src_h, uint32_t w, uint32_t h,
                                  const fs::path& output_path, const RecordingConfig& cfg) {
        RecordingResult res;
        res.path = output_path;
        res.format_label = std::string{record_format_label_utf8(cfg.format)};
        res.width = w;
        res.height = h;

        const uint32_t fps = cfg.fps;
        const RecordingPowerThrottleGuard power_guard;
        const MmcssThreadGuard capture_mmcss{L"Capture"};

        const wgc_detail::RoScope ro{RO_INIT_MULTITHREADED};
        if (!ro.ok()) {
            res.error = "WinRT initialization failed";
            return res;
        }
        if (FAILED(MFStartup(MF_VERSION))) {
            res.error = "MFStartup failed";
            return res;
        }
        const auto mf_guard = wil::scope_exit([] { MFShutdown(); });

        std::error_code ec;
        if (output_path.has_parent_path()) fs::create_directories(output_path.parent_path(), ec);

        // Initialize Windows.Graphics.Capture + D3D11 device up front so HW MF can share the device via IMFDXGIDeviceManager.
        WgcRegionSurface surface;
        const auto wgc_mons = enumerate_wgc_monitors();
        if (!surface.init(region, wgc_mons, src_w, src_h, w, h, cfg.include_cursor, fps, res.error)) {
            return res;
        }

        wil::com_ptr<IMFDXGIDeviceManager> dxgi_mgr;
        bool dxgi_nv12_ready = false;
        if (cfg.hw_accel && cfg.format == RecordFormat::Mp4 && surface.d3d_device()) {
            UINT reset_token = 0;
            if (SUCCEEDED(MFCreateDXGIDeviceManager(&reset_token, &dxgi_mgr)) && dxgi_mgr &&
                SUCCEEDED(dxgi_mgr->ResetDevice(surface.d3d_device(), reset_token)) &&
                surface.init_nv12_pipeline()) {
                dxgi_nv12_ready = true;
            } else {
                surface.release_nv12_pipeline();
                dxgi_mgr.reset();
            }
        }

        // Initialize requested WASAPI audio capture streams before creating the sink writer.
        WasapiCaptureStream desktop_cap;
        WasapiCaptureStream mic_cap;
        bool desktop_ok = cfg.record_desktop_audio && desktop_cap.open(AudioFlow::Render, cfg.desktop_device_id, cfg.audio_sample_rate);
        bool mic_ok = cfg.record_mic_audio && mic_cap.open(AudioFlow::Capture, cfg.mic_device_id, cfg.audio_sample_rate);
        bool has_audio = desktop_ok || mic_ok;

        wil::com_ptr<IMFSinkWriter> writer;
        DWORD video_stream_idx = 0;
        DWORD audio_stream_idx = 0;
        uint32_t actual_audio_sr = cfg.audio_sample_rate;
        uint32_t actual_audio_ch = cfg.audio_channels;
        VideoInputMode video_input_mode = VideoInputMode::CpuRgb32;

        bool cpu_nv12_tried = false;
        bool cpu_nv12_ready = false;
        const auto ensure_cpu_nv12 = [&] -> bool {
            if (!cpu_nv12_tried) {
                cpu_nv12_tried = true;
                cpu_nv12_ready = surface.init_cpu_nv12_pipeline();
            }
            return cpu_nv12_ready;
        };

        auto try_init_writer = [&](VideoCodec eff_codec, bool use_hw, VideoInputMode mode, bool with_audio) -> bool {
            writer.reset();
            video_input_mode = VideoInputMode::CpuRgb32;
            wil::com_ptr<IMFAttributes> attrs;
            if (FAILED(MFCreateAttributes(&attrs, 4)) || !attrs) {
                res.error = "MFCreateAttributes failed";
                return false;
            }
            attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, use_hw ? TRUE : FALSE);
            attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
            if (mode == VideoInputMode::DxgiNv12 && dxgi_mgr) {
                attrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgi_mgr.get());
            }
            if (cfg.format == RecordFormat::Wmv) {
                attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_ASF);
            } else {
                attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE,
                               cfg.fragmented_mp4 ? MFTranscodeContainerType_FMPEG4 : MFTranscodeContainerType_MPEG4);
            }

            if (FAILED(MFCreateSinkWriterFromURL(output_path.c_str(), nullptr, attrs.get(), &writer)) || !writer) {
                res.error = (cfg.format == RecordFormat::Wmv)
                    ? "Failed to create Media Foundation WMV sink writer"
                    : "Failed to create Media Foundation MP4 sink writer";
                return false;
            }
            if (!configure_video_stream(writer.get(), w, h, fps, cfg, eff_codec, mode, video_stream_idx, res.error)) {
                writer.reset();
                fs::remove(output_path, ec);
                return false;
            }
            if (with_audio && !configure_audio_stream(writer.get(), cfg, audio_stream_idx, actual_audio_sr, actual_audio_ch)) {
                writer.reset();
                fs::remove(output_path, ec);
                return false;
            }
            video_input_mode = mode;
            return true;
        };

        const auto try_codec_modes = [&](VideoCodec codec, bool with_audio) -> bool {
            if (dxgi_nv12_ready && try_init_writer(codec, true, VideoInputMode::DxgiNv12, with_audio)) return true;
            if (cfg.hw_accel) {
                if (ensure_cpu_nv12() && try_init_writer(codec, true, VideoInputMode::CpuNv12, with_audio)) return true;
                if (try_init_writer(codec, true, VideoInputMode::CpuRgb32, with_audio)) return true;
            }
            if (ensure_cpu_nv12() && try_init_writer(codec, false, VideoInputMode::CpuNv12, with_audio)) return true;
            if (try_init_writer(codec, false, VideoInputMode::CpuRgb32, with_audio)) return true;
            return false;
        };

        const auto init_with_fallbacks = [&](bool with_audio) -> bool {
            if (try_codec_modes(cfg.codec, with_audio)) return true;
            if (cfg.format == RecordFormat::Mp4 && cfg.codec == VideoCodec::Av1) {
                if (try_codec_modes(VideoCodec::Hevc, with_audio)) return true;
                return try_codec_modes(VideoCodec::H264, with_audio);
            }
            if (cfg.format == RecordFormat::Mp4 && cfg.codec == VideoCodec::Hevc) {
                return try_codec_modes(VideoCodec::H264, with_audio);
            }
            return false;
        };

        if (has_audio) {
            if (!init_with_fallbacks(true)) {
                // Gracefully fall back to video-only if audio stream setup fails on this system.
                desktop_cap.close();
                mic_cap.close();
                desktop_ok = false;
                mic_ok = false;
                has_audio = false;
                res.error.clear();
                if (!init_with_fallbacks(false)) return res;
            }
        } else {
            if (!init_with_fallbacks(false)) return res;
        }

        const bool using_dxgi_nv12 = (video_input_mode == VideoInputMode::DxgiNv12);
        const bool using_cpu_nv12 = (video_input_mode == VideoInputMode::CpuNv12);
        if (!using_dxgi_nv12) {
            // Free the 6-texture DXGI NV12 GPU pool immediately when falling back to CPU recording.
            surface.release_nv12_pipeline();
            dxgi_mgr.reset();
        }
        if (!using_cpu_nv12) {
            surface.release_cpu_nv12_pipeline();
        }
        if (video_input_mode == VideoInputMode::CpuRgb32 && !surface.init_cpu_pipeline(res.error)) {
            writer.reset();
            fs::remove(output_path, ec);
            return res;
        }

        if (has_audio && actual_audio_sr != cfg.audio_sample_rate) {
            if (desktop_ok) desktop_cap.retarget_sample_rate(actual_audio_sr);
            if (mic_ok) mic_cap.retarget_sample_rate(actual_audio_sr);
        }

        desktop_audio_active_.store(desktop_ok, std::memory_order_release);
        mic_audio_active_.store(mic_ok, std::memory_order_release);

        if (FAILED(writer->BeginWriting())) {
            writer.reset();
            fs::remove(output_path, ec);
            res.error = "IMFSinkWriter::BeginWriting failed";
            return res;
        }

        // Wait for the initial WGC frame from each intersecting monitor before starting clocks & audio so frame 0 isn't black.
        // On single-monitor full-coverage recordings that support direct WGC capture, defer the GPU copy so
        // `src_tex_` (~33 MiB VRAM at 4K) stays unallocated unless a fallback path actually needs it.
        const bool can_defer_initial = surface.single_monitor_full_cover() &&
                                       (using_dxgi_nv12 || using_cpu_nv12 || (w == src_w && h == src_h));
        surface.wait_initial_frames(stop_requested_, 600u, can_defer_initial);
        const auto initial_frame_time = std::chrono::steady_clock::now();

        // Pre-prime the double-buffered CPU staging slot BEFORE starting WASAPI streams and recording `t0`
        // so frame 0 never stalls the pacing loop. Thumbnail capture happens from frame 0's already-converted
        // NV12/BGRA output without spinning up a throwaway VideoProcessor before `t0`.
        if (!stop_requested_.load(std::memory_order_acquire)) {
            if (using_cpu_nv12) {
                if (can_defer_initial) {
                    bool init_dirty = true;
                    (void)surface.update_and_prime_cpu_nv12(init_dirty, true);
                } else {
                    (void)surface.prime_cpu_nv12();
                }
            } else if (!using_dxgi_nv12) {
                if (can_defer_initial) {
                    bool init_dirty = true;
                    (void)surface.update_and_prime_cpu_bgra(init_dirty, true);
                } else {
                    (void)surface.prime_cpu_bgra();
                }
            }
        }

        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        HighResFramePacer pacer;
        WgcPhaseGuard phase_guard;
        phase_guard.configure(fps, surface.primary_monitor_refresh_hz());
        if (const int64_t init_delay_ns = phase_guard.initial_phase_delay_ns();
            init_delay_ns > 0ll && !stop_requested_.load(std::memory_order_acquire)) {
            // Offset `t0` away from the WGC `FrameArrived` edge to the midpoint between monitor vblanks so
            // subsequent ticks never lock onto the DWM delivery jitter boundary.
            const int64_t arrive_ns = surface.latest_frame_arrived_ns();
            const auto anchor = (arrive_ns > 0ll)
                ? std::chrono::steady_clock::time_point{std::chrono::nanoseconds{arrive_ns}}
                : initial_frame_time;
            pacer.wait_until(anchor + std::chrono::nanoseconds{init_delay_ns}, stop_requested_);
        }

        if (desktop_ok && !desktop_cap.start()) desktop_ok = false;
        if (mic_ok && !mic_cap.start()) mic_ok = false;
        desktop_audio_active_.store(desktop_ok, std::memory_order_release);
        mic_audio_active_.store(mic_ok, std::memory_order_release);

        const auto t0 = std::chrono::steady_clock::now();
        std::mutex writer_mx;
        std::jthread audio_thread;

        if (has_audio) {
            audio_thread = std::jthread([&, t0, desktop_ok, mic_ok, audio_stream_idx, actual_audio_sr, actual_audio_ch] {
                const MmcssThreadGuard audio_mmcss{L"Pro Audio"};
                (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
                const ulp::win::COMWrapper<false> audio_com{static_cast<DWORD>(COINIT_MULTITHREADED)};
                const uint32_t chunk_frames = std::max<uint32_t>(256u, actual_audio_sr / 50u); // 20 ms chunks
                const uint64_t jitter_cushion = (static_cast<uint64_t>(actual_audio_sr) * 30ull) / 1000ull;  // 30 ms
                const uint64_t max_lag_pad = (static_cast<uint64_t>(actual_audio_sr) * 80ull) / 1000ull;     // 80 ms
                const size_t max_backlog = (static_cast<size_t>(actual_audio_sr) * 160u) / 1000u;            // 160 ms
                const size_t trim_target = (static_cast<size_t>(actual_audio_sr) * 40u) / 1000u;             // 40 ms
                const size_t fifo_reserve = max_backlog + (static_cast<size_t>(chunk_frames) * 2u);          // ~200 ms

                StereoFloatFifo desktop_fifo{desktop_ok ? fifo_reserve : 0u};
                StereoFloatFifo mic_fifo{mic_ok ? fifo_reserve : 0u};
                std::vector<float> mix_a(static_cast<size_t>(chunk_frames) * 2u, 0.0f);
                std::vector<float> mix_b(static_cast<size_t>(chunk_frames) * 2u, 0.0f);
                std::vector<int16_t> pcm16(static_cast<size_t>(chunk_frames) * actual_audio_ch, 0);
                AudioSamplePool audio_sample_pool;

                auto last_desktop_pkt = std::chrono::steady_clock::time_point{};
                auto last_mic_pkt = std::chrono::steady_clock::time_point{};
                uint64_t audio_frames_written = 0;

                const auto emit_one_chunk = [&] {
                    std::span<const float> sa{};
                    std::span<const float> sb{};
                    if (desktop_ok) {
                        const size_t got = desktop_fifo.pop_frames(mix_a.data(), chunk_frames);
                        if (got < chunk_frames) {
                            std::fill(mix_a.begin() + static_cast<ptrdiff_t>(got * 2u), mix_a.end(), 0.0f);
                        }
                        sa = mix_a;
                    }
                    if (mic_ok) {
                        const size_t got = mic_fifo.pop_frames(mix_b.data(), chunk_frames);
                        if (got < chunk_frames) {
                            std::fill(mix_b.begin() + static_cast<ptrdiff_t>(got * 2u), mix_b.end(), 0.0f);
                        }
                        sb = mix_b;
                    }
                    if (actual_audio_ch == 1u) {
                        mix_stereo_to_mono_pcm16(sa, sb, pcm16);
                    } else {
                        mix_stereo_to_pcm16(sa, sb, pcm16);
                    }
                    (void)write_audio_chunk(writer.get(), writer_mx, audio_stream_idx, audio_sample_pool,
                                            pcm16.data(), chunk_frames, actual_audio_sr, actual_audio_ch,
                                            audio_frames_written);
                    audio_frames_written += chunk_frames;
                };

                while (!stop_requested_.load(std::memory_order_acquire)) {
                    const auto now = std::chrono::steady_clock::now();
                    if (desktop_ok && desktop_cap.drain_into(desktop_fifo)) last_desktop_pkt = now;
                    if (mic_ok && mic_cap.drain_into(mic_fifo)) last_mic_pkt = now;
                    desktop_fifo.trim_excess(max_backlog, trim_target);
                    mic_fifo.trim_excess(max_backlog, trim_target);

                    const auto elapsed_us = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(now - t0).count());
                    const uint64_t target_frames = (static_cast<uint64_t>(elapsed_us) * actual_audio_sr) / 1'000'000ull;
                    const uint64_t emit_limit = (target_frames > jitter_cushion) ? (target_frames - jitter_cushion) : 0ull;

                    while (audio_frames_written + chunk_frames <= emit_limit) {
                        const bool desktop_recent = desktop_ok && last_desktop_pkt.time_since_epoch().count() != 0 &&
                                                    (now - last_desktop_pkt) < std::chrono::milliseconds{50};
                        const bool mic_recent = mic_ok && last_mic_pkt.time_since_epoch().count() != 0 &&
                                                (now - last_mic_pkt) < std::chrono::milliseconds{50};
                        const bool desktop_waiting = desktop_recent && desktop_fifo.frames_available() < chunk_frames;
                        const bool mic_waiting = mic_recent && mic_fifo.frames_available() < chunk_frames;
                        if ((desktop_waiting || mic_waiting) && (target_frames - audio_frames_written) < max_lag_pad) {
                            break;
                        }
                        emit_one_chunk();
                    }

                    std::this_thread::sleep_for(std::chrono::milliseconds{5});
                }

                // Final drain & flush up to recording end time
                if (desktop_ok) (void)desktop_cap.drain_into(desktop_fifo);
                if (mic_ok) (void)mic_cap.drain_into(mic_fifo);
                desktop_cap.stop();
                mic_cap.stop();

                const auto end_us = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                const uint64_t final_target = std::max<uint64_t>(
                    chunk_frames,
                    (static_cast<uint64_t>(end_us) * actual_audio_sr) / 1'000'000ull);
                while (audio_frames_written + chunk_frames <= final_target) {
                    emit_one_chunk();
                }
                if (audio_frames_written == 0) {
                    emit_one_chunk();
                }
            });
        }

        // Dedicated video writer thread with a small bounded queue so synchronous IMFSinkWriter::WriteSample
        // stalls or writer_mx contention with the audio thread never block high-FPS capture pacing.
        constexpr size_t MAX_VIDEO_QUEUE = 8u;
        struct QueuedVideoSample {
            wil::com_ptr<IMFSample> sample;
            bool shared_static = false;
        };
        std::mutex video_q_mx;
        std::condition_variable video_q_cv;
        std::deque<QueuedVideoSample> video_q;
        bool video_q_done = false;
        std::atomic<uint64_t> frames_written{0};
        std::atomic<bool> dxgi_shared_static_ok{true};

        std::jthread video_writer_thread([&] {
            const MmcssThreadGuard writer_mmcss{L"Capture"};
            (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            const ulp::win::COMWrapper<false> writer_com{static_cast<DWORD>(COINIT_MULTITHREADED)};
            for (;;) {
                QueuedVideoSample item;
                {
                    std::unique_lock lk{video_q_mx};
                    video_q_cv.wait(lk, [&] { return video_q_done || !video_q.empty(); });
                    if (cancel_requested_.load(std::memory_order_acquire)) break;
                    if (video_q.empty()) {
                        if (video_q_done) break;
                        continue;
                    }
                    item = std::move(video_q.front());
                    video_q.pop_front();
                }
                if (!item.sample) continue;
                HRESULT wr_hr = E_FAIL;
                {
                    const std::scoped_lock lk{writer_mx};
                    wr_hr = writer->WriteSample(video_stream_idx, item.sample.get());
                }
                if (SUCCEEDED(wr_hr)) {
                    frames_written.fetch_add(1, std::memory_order_relaxed);
                } else if (item.shared_static) {
                    // If a vendor HW MFT rejects concurrent read-only DXGI surface buffer references across
                    // distinct IMFSamples, fall back cleanly to CopyResource for subsequent static frames.
                    dxgi_shared_static_ok.store(false, std::memory_order_release);
                }
            }
        });

        const DWORD frame_bytes = using_cpu_nv12 ? surface.frame_bytes_nv12() : surface.frame_bytes();

        // Reusable IMFMediaBuffer slots paired with `WgcRegionSurface`'s NV12 textures, decoupled from a
        // separate pool of reusable IMFSamples (matching CpuNv12/CpuRgb32). Static frames attach the
        // existing immutable read-only DXGI surface buffer to a free IMFSample with zero VRAM CopyResource,
        // while `ds.buf`'s refcount keeps `is_dxgi_slot_externally_free()` false until all in-flight samples finish.
        struct DxgiVideoBufSlot {
            ID3D11Texture2D* tex_id = nullptr;
            wil::com_ptr<IMFMediaBuffer> buf;
            ULONG idle_buf_refs = 1;
        };
        constexpr size_t MAX_DXGI_SAMPLE_POOL = 24u;
        std::vector<DxgiVideoBufSlot> dxgi_buf_slots;
        std::vector<wil::com_ptr<IMFSample>> dxgi_sample_pool;
        if (using_dxgi_nv12) {
            dxgi_sample_pool.reserve(MAX_DXGI_SAMPLE_POOL);
        }
        DWORD cached_nv12_contig_len = 0;
        const auto reclaim_idle_dxgi_samples = [&] noexcept {
            for (const auto& s : dxgi_sample_pool) {
                if (s && AudioSamplePool::ref_count(s.get()) == 1u) {
                    (void)s->RemoveAllBuffers();
                }
            }
        };
        const auto acquire_dxgi_sample = [&] -> wil::com_ptr<IMFSample> {
            for (const auto& candidate : dxgi_sample_pool) {
                if (candidate && AudioSamplePool::ref_count(candidate.get()) == 1u) {
                    (void)candidate->DeleteAllItems();
                    (void)candidate->RemoveAllBuffers();
                    return candidate;
                }
            }
            wil::com_ptr<IMFSample> fresh;
            if (SUCCEEDED(MFCreateSample(&fresh)) && fresh) {
                if (dxgi_sample_pool.size() < MAX_DXGI_SAMPLE_POOL) {
                    dxgi_sample_pool.push_back(fresh);
                }
                return fresh;
            }
            return nullptr;
        };
        const auto is_dxgi_slot_externally_free = [&](size_t idx) noexcept -> bool {
            if (idx >= dxgi_buf_slots.size()) return true;
            const DxgiVideoBufSlot& s = dxgi_buf_slots[idx];
            if (!s.buf) return true;
            return AudioSamplePool::ref_count(s.buf.get()) <= s.idle_buf_refs;
        };

        // Reusable pools of MF memory buffers + samples for SW/WMV recording: copies directly from the mapped
        // double-buffered D3D11 staging texture into a locked buffer, eliminating intermediate scratch copies and
        // per-frame COM allocations. Reuse checks COM refcount == 1 so buffers still held by `last_cpu_buf`,
        // the queue, or the encoder MFT are never overwritten.
        constexpr size_t MAX_CPU_BUFFER_POOL = 16u;
        constexpr size_t MAX_CPU_SAMPLE_POOL = 16u;
        std::vector<wil::com_ptr<IMFMediaBuffer>> cpu_buf_pool;
        std::vector<wil::com_ptr<IMFSample>> cpu_sample_pool;
        wil::com_ptr<IMFMediaBuffer> last_cpu_buf;
        if (!using_dxgi_nv12) {
            cpu_buf_pool.reserve(MAX_CPU_BUFFER_POOL);
            cpu_sample_pool.reserve(MAX_CPU_SAMPLE_POOL);
        }
        const auto reclaim_idle_cpu_samples = [&] noexcept {
            for (const auto& s : cpu_sample_pool) {
                if (s && AudioSamplePool::ref_count(s.get()) == 1u) {
                    (void)s->RemoveAllBuffers();
                }
            }
        };
        const auto acquire_cpu_sample = [&] -> wil::com_ptr<IMFSample> {
            for (const auto& candidate : cpu_sample_pool) {
                if (candidate && AudioSamplePool::ref_count(candidate.get()) == 1u) {
                    (void)candidate->DeleteAllItems();
                    (void)candidate->RemoveAllBuffers();
                    return candidate;
                }
            }
            wil::com_ptr<IMFSample> fresh;
            if (SUCCEEDED(MFCreateSample(&fresh)) && fresh) {
                if (cpu_sample_pool.size() < MAX_CPU_SAMPLE_POOL) {
                    cpu_sample_pool.push_back(fresh);
                }
                return fresh;
            }
            return nullptr;
        };
        const auto acquire_cpu_buf = [&] -> wil::com_ptr<IMFMediaBuffer> {
            reclaim_idle_cpu_samples();
            for (const auto& candidate : cpu_buf_pool) {
                if (!candidate) continue;
                if (AudioSamplePool::ref_count(candidate.get()) == 1u) {
                    return candidate;
                }
            }
            if (cpu_buf_pool.size() < MAX_CPU_BUFFER_POOL) {
                wil::com_ptr<IMFMediaBuffer> fresh;
                if (SUCCEEDED(MFCreateMemoryBuffer(frame_bytes, &fresh)) && fresh) {
                    cpu_buf_pool.push_back(fresh);
                    return fresh;
                }
            }
            return nullptr;
        };

        uint64_t next_slot = 0;
        LONGLONG last_ts_100ns = -1;
        bool first_frame_snapshot_submitted = false;
        bool surface_dirty = using_dxgi_nv12 ||
                             !(using_cpu_nv12 ? surface.has_pending_cpu_nv12() : surface.has_pending_cpu_bgra());

        while (!stop_requested_.load(std::memory_order_acquire)) {
            const auto now = std::chrono::steady_clock::now();
            const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            const int64_t elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count();
            const uint64_t slot = resolve_next_frame_slot(next_slot, elapsed_ns - phase_guard.wake_offset_ns(), fps);
            const LONGLONG ts_100ns = frame_index_to_100ns(slot, fps);
            const LONGLONG frame_dur_100ns = std::max<LONGLONG>(1ll, frame_index_to_100ns(slot + 1ull, fps) - ts_100ns);

            bool queue_full = false;
            {
                const std::scoped_lock lk{video_q_mx};
                queue_full = (video_q.size() >= MAX_VIDEO_QUEUE);
            }

            bool got_new_wgc_frame = false;
            if (queue_full || ts_100ns <= last_ts_100ns) {
                // Always drain WGC frames even when the encoder queue is full so DWM never stalls,
                // without lazily allocating `src_tex_` during single-monitor direct recording.
                if (surface.drain_monitors_discard_if_direct(&got_new_wgc_frame)) {
                    surface_dirty = true;
                }
            } else {
                wil::com_ptr<IMFSample> sample;
                bool sample_shared_static = false;

                if (using_dxgi_nv12) {
                    if (surface.has_pending_first_frame_snapshot()) {
                        res.first_frame = surface.finish_first_frame_nv12_snapshot();
                    }
                    reclaim_idle_dxgi_samples();
                    const bool allow_shared_static = dxgi_shared_static_ok.load(std::memory_order_acquire);
                    if (const auto nv12 = surface.update_and_render_nv12_frame(
                            surface_dirty, true, is_dxgi_slot_externally_free, allow_shared_static, &got_new_wgc_frame)) {
                        if (!first_frame_snapshot_submitted && nv12->tex) {
                            (void)surface.submit_first_frame_nv12_snapshot(nv12->tex);
                            first_frame_snapshot_submitted = true;
                        }
                        if (nv12->slot_idx >= dxgi_buf_slots.size()) {
                            dxgi_buf_slots.resize(nv12->slot_idx + 1u);
                        }
                        DxgiVideoBufSlot& ds = dxgi_buf_slots[nv12->slot_idx];
                        if (!ds.buf || ds.tex_id != nv12->tex) {
                            ds = {};
                            wil::com_ptr<IMFMediaBuffer> fresh_buf;
                            if (SUCCEEDED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12->tex, 0, FALSE, &fresh_buf)) && fresh_buf) {
                                if (cached_nv12_contig_len == 0u) {
                                    DWORD len = surface.frame_bytes_nv12();
                                    if (const auto buf2d = fresh_buf.try_query<IMF2DBuffer>()) {
                                        (void)buf2d->GetContiguousLength(&len);
                                    }
                                    cached_nv12_contig_len = len;
                                }
                                (void)fresh_buf->SetCurrentLength(cached_nv12_contig_len);
                                ds.tex_id = nv12->tex;
                                ds.buf = std::move(fresh_buf);
                                ds.idle_buf_refs = AudioSamplePool::ref_count(ds.buf.get());
                                surface.recalibrate_nv12_slot_idle_refs(nv12->slot_idx);
                            }
                        }
                        if (ds.buf) {
                            if (auto dxgi_sample = acquire_dxgi_sample()) {
                                if (SUCCEEDED(dxgi_sample->AddBuffer(ds.buf.get()))) {
                                    dxgi_sample->SetSampleTime(ts_100ns);
                                    dxgi_sample->SetSampleDuration(frame_dur_100ns);
                                    sample = std::move(dxgi_sample);
                                    sample_shared_static = nv12->reused_static && allow_shared_static;
                                }
                            }
                        }
                    }
                } else {
                    const bool has_pending = using_cpu_nv12
                        ? surface.has_pending_cpu_nv12()
                        : surface.has_pending_cpu_bgra();

                    if (has_pending) {
                        if (auto pooled_buf = acquire_cpu_buf()) {
                            BYTE* dst_ptr = nullptr;
                            DWORD max_len = 0;
                            if (SUCCEEDED(pooled_buf->Lock(&dst_ptr, &max_len, nullptr))) {
                                bool read_ok = false;
                                {
                                    const auto unlock_guard = wil::scope_exit([&] { pooled_buf->Unlock(); });
                                    if (dst_ptr && max_len >= frame_bytes) {
                                        if (using_cpu_nv12) {
                                            read_ok = surface.update_and_readback_cpu_nv12_pipelined(
                                                surface_dirty, true, dst_ptr, frame_bytes, &got_new_wgc_frame);
                                            if (read_ok && !res.first_frame) {
                                                res.first_frame = WgcRegionSurface::make_thumbnail_from_nv12(
                                                    dst_ptr, w, h);
                                            }
                                        } else {
                                            read_ok = surface.update_and_readback_cpu_bgra_pipelined(
                                                surface_dirty, true, dst_ptr, w * 4u, &got_new_wgc_frame);
                                            if (read_ok && !res.first_frame) {
                                                res.first_frame = WgcRegionSurface::make_thumbnail_from_bgra(
                                                    dst_ptr, w, h, w * 4u);
                                            }
                                        }
                                    }
                                }
                                if (read_ok && SUCCEEDED(pooled_buf->SetCurrentLength(frame_bytes))) {
                                    if (auto pooled_sample = acquire_cpu_sample()) {
                                        pooled_sample->AddBuffer(pooled_buf.get());
                                        pooled_sample->SetSampleTime(ts_100ns);
                                        pooled_sample->SetSampleDuration(frame_dur_100ns);
                                        last_cpu_buf = pooled_buf;
                                        sample = std::move(pooled_sample);
                                    }
                                }
                            }
                        } else if (surface.drain_monitors_discard_if_direct(&got_new_wgc_frame)) {
                            surface_dirty = true;
                        }
                    } else if (last_cpu_buf) {
                        // Static frame or transition from static -> motion: drain WGC and asynchronously submit
                        // any changed frame to the alternate staging slot (0 ms Map() stall), while emitting
                        // `last_cpu_buf` with the new timestamp.
                        if (using_cpu_nv12) {
                            (void)surface.update_and_prime_cpu_nv12(surface_dirty, true, &got_new_wgc_frame);
                        } else {
                            (void)surface.update_and_prime_cpu_bgra(surface_dirty, true, &got_new_wgc_frame);
                        }
                        if (auto pooled_sample = acquire_cpu_sample()) {
                            pooled_sample->AddBuffer(last_cpu_buf.get());
                            pooled_sample->SetSampleTime(ts_100ns);
                            pooled_sample->SetSampleDuration(frame_dur_100ns);
                            sample = std::move(pooled_sample);
                        }
                    } else {
                        // Fallback if pre-priming before `t0` did not succeed: read frame 0 synchronously once.
                        if (surface.update_from_monitors()) {
                            got_new_wgc_frame = true;
                            surface_dirty = true;
                        }
                        if (auto pooled_buf = acquire_cpu_buf()) {
                            BYTE* dst_ptr = nullptr;
                            DWORD max_len = 0;
                            if (SUCCEEDED(pooled_buf->Lock(&dst_ptr, &max_len, nullptr))) {
                                bool read_ok = false;
                                {
                                    const auto unlock_guard = wil::scope_exit([&] { pooled_buf->Unlock(); });
                                    if (dst_ptr && max_len >= frame_bytes) {
                                        if (using_cpu_nv12) {
                                            read_ok = surface.readback_cpu_nv12_into(dst_ptr, frame_bytes);
                                            if (read_ok && !res.first_frame) {
                                                res.first_frame = WgcRegionSurface::make_thumbnail_from_nv12(
                                                    dst_ptr, w, h);
                                            }
                                        } else {
                                            read_ok = surface.readback_cpu_bgra_into(dst_ptr, w * 4u);
                                            if (read_ok && !res.first_frame) {
                                                res.first_frame = WgcRegionSurface::make_thumbnail_from_bgra(
                                                    dst_ptr, w, h, w * 4u);
                                            }
                                        }
                                    }
                                }
                                if (read_ok && SUCCEEDED(pooled_buf->SetCurrentLength(frame_bytes))) {
                                    if (auto pooled_sample = acquire_cpu_sample()) {
                                        pooled_sample->AddBuffer(pooled_buf.get());
                                        pooled_sample->SetSampleTime(ts_100ns);
                                        pooled_sample->SetSampleDuration(frame_dur_100ns);
                                        last_cpu_buf = pooled_buf;
                                        surface_dirty = false;
                                        sample = std::move(pooled_sample);
                                    }
                                }
                            }
                        }
                    }
                }

                if (sample) {
                    {
                        const std::scoped_lock lk{video_q_mx};
                        video_q.push_back(QueuedVideoSample{
                            .sample = std::move(sample),
                            .shared_static = sample_shared_static,
                        });
                    }
                    video_q_cv.notify_one();
                    last_ts_100ns = ts_100ns;
                }
            }

            if (surface.single_monitor_full_cover()) {
                (void)phase_guard.observe(now_ns, surface.latest_frame_arrived_ns(), got_new_wgc_frame);
            }

            next_slot = slot + 1ull;
            const auto next_deadline = t0 + std::chrono::nanoseconds{
                frame_index_to_ns(next_slot, fps) + phase_guard.wake_offset_ns()};
            pacer.wait_until(next_deadline, stop_requested_);
        }

        if (!res.first_frame && surface.has_pending_first_frame_snapshot()) {
            res.first_frame = surface.finish_first_frame_nv12_snapshot();
        }

        {
            const std::scoped_lock lk{video_q_mx};
            video_q_done = true;
        }
        video_q_cv.notify_one();
        if (video_writer_thread.joinable()) video_writer_thread.join();
        if (audio_thread.joinable()) audio_thread.join();
        video_q.clear();
        last_cpu_buf.reset();
        for (const auto& s : dxgi_sample_pool) {
            if (s) (void)s->RemoveAllBuffers();
        }
        dxgi_sample_pool.clear();
        for (const auto& s : cpu_sample_pool) {
            if (s) (void)s->RemoveAllBuffers();
        }
        cpu_sample_pool.clear();
        desktop_cap.close();
        mic_cap.close();

        const auto end_time = std::chrono::steady_clock::now();
        res.duration_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(end_time - t0).count());

        const auto release_mf_resources = [&] noexcept {
            writer.reset();
            dxgi_buf_slots.clear();
            cpu_buf_pool.clear();
            dxgi_mgr.reset();
            surface.shutdown();
        };

        if (cancel_requested_.load(std::memory_order_acquire)) {
            release_mf_resources();
            fs::remove(output_path, ec);
            res.cancelled = true;
            res.ok = false;
            return res;
        }

        const uint64_t total_frames_written = frames_written.load(std::memory_order_relaxed);
        if (total_frames_written > 0 && SUCCEEDED(writer->Finalize())) {
            release_mf_resources();
            res.size_bytes = fs::file_size(output_path, ec);
            if (ec) res.size_bytes = 0;
            res.ok = true;
        } else {
            release_mf_resources();
            fs::remove(output_path, ec);
            res.error = total_frames_written == 0
                ? "No video frames were captured"
                : (cfg.format == RecordFormat::Wmv ? "Failed to finalize WMV file" : "Failed to finalize MP4 file");
        }
        return res;
    }

    /// Zero-copy read-only `IWICBitmapSource` adapter directly over a caller-owned 32bpp BGR/BGRA slice.
    /// Eliminates persistent `IWICBitmap` allocations, per-frame CPU memcpys, and `IWICBitmapClipper` wrappers
    /// during WIC GIF palette quantization and format conversion.
    class MemoryBgrBitmapSource final : public IWICBitmapSource {
    public:
        MemoryBgrBitmapSource(const uint8_t* data, UINT width, UINT height, UINT stride) noexcept
            : data_{data}, width_{width}, height_{height}, stride_{stride} {}
        MemoryBgrBitmapSource(const MemoryBgrBitmapSource&) = delete;
        MemoryBgrBitmapSource& operator=(const MemoryBgrBitmapSource&) = delete;
        MemoryBgrBitmapSource(MemoryBgrBitmapSource&&) = delete;
        MemoryBgrBitmapSource& operator=(MemoryBgrBitmapSource&&) = delete;

        IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IWICBitmapSource)) {
                *ppv = static_cast<IWICBitmapSource*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        IFACEMETHODIMP_(ULONG) AddRef() noexcept override {
            return refs_.fetch_add(1, std::memory_order_relaxed) + 1u;
        }

        IFACEMETHODIMP_(ULONG) Release() noexcept override {
            const ULONG n = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1u;
            if (n == 0u) delete this;
            return n;
        }

        IFACEMETHODIMP GetSize(UINT* puiWidth, UINT* puiHeight) noexcept override {
            if (!puiWidth || !puiHeight) return E_INVALIDARG;
            *puiWidth = width_;
            *puiHeight = height_;
            return S_OK;
        }

        IFACEMETHODIMP GetPixelFormat(WICPixelFormatGUID* pPixelFormat) noexcept override {
            if (!pPixelFormat) return E_INVALIDARG;
            *pPixelFormat = GUID_WICPixelFormat32bppBGR;
            return S_OK;
        }

        IFACEMETHODIMP GetResolution(double* pDpiX, double* pDpiY) noexcept override {
            if (!pDpiX || !pDpiY) return E_INVALIDARG;
            *pDpiX = 96.0;
            *pDpiY = 96.0;
            return S_OK;
        }

        IFACEMETHODIMP CopyPalette(IWICPalette*) noexcept override {
            return WINCODEC_ERR_PALETTEUNAVAILABLE;
        }

        IFACEMETHODIMP CopyPixels(const WICRect* prc, UINT cbStride, UINT cbBufferSize, BYTE* pbBuffer) noexcept override {
            if (!pbBuffer || !data_) return E_INVALIDARG;
            WICRect rc{.X = 0, .Y = 0, .Width = static_cast<INT>(width_), .Height = static_cast<INT>(height_)};
            if (prc) rc = *prc;
            if (rc.X < 0 || rc.Y < 0 || rc.Width < 0 || rc.Height < 0 ||
                std::cmp_greater(rc.X, width_) || std::cmp_greater(rc.Y, height_) ||
                static_cast<UINT>(rc.Width) > (width_ - static_cast<UINT>(rc.X)) ||
                static_cast<UINT>(rc.Height) > (height_ - static_cast<UINT>(rc.Y))) {
                return E_INVALIDARG;
            }
            if (rc.Width == 0 || rc.Height == 0) return S_OK;
            const auto copy_w = static_cast<UINT>(rc.Width);
            const auto copy_h = static_cast<UINT>(rc.Height);
            const size_t copy_row_bytes = static_cast<size_t>(copy_w) * 4u;
            if (cbStride < copy_row_bytes ||
                static_cast<uint64_t>(cbBufferSize) <
                    (static_cast<uint64_t>(copy_h - 1u) * cbStride) + copy_row_bytes) {
                return WINCODEC_ERR_INSUFFICIENTBUFFER;
            }
            const uint8_t* src_base = data_ +
                                      (static_cast<size_t>(rc.Y) * stride_) +
                                      (static_cast<size_t>(rc.X) * 4u);
            if (rc.X == 0 && copy_w == width_ && cbStride == stride_) {
                std::memcpy(pbBuffer, src_base, copy_row_bytes * copy_h);
            } else {
                for (UINT y = 0; y < copy_h; ++y) {
                    std::memcpy(pbBuffer + (static_cast<size_t>(y) * cbStride),
                                src_base + (static_cast<size_t>(y) * stride_),
                                copy_row_bytes);
                }
            }
            return S_OK;
        }

    private:
        ~MemoryBgrBitmapSource() = default;

        std::atomic<ULONG> refs_{1};
        const uint8_t* data_ = nullptr;
        UINT width_ = 0;
        UINT height_ = 0;
        UINT stride_ = 0;
    };

    RecordingResult run_gif_worker(RECT region, uint32_t src_w, uint32_t src_h, uint32_t w, uint32_t h,
                                   const fs::path& output_path, const RecordingConfig& cfg) {
        RecordingResult res;
        res.path = output_path;
        res.format_label = "GIF";
        res.width = w;
        res.height = h;

        const uint32_t fps = cfg.fps;
        const RecordingPowerThrottleGuard power_guard;
        const MmcssThreadGuard capture_mmcss{L"Capture"};
        const wgc_detail::RoScope ro{RO_INIT_MULTITHREADED};
        if (!ro.ok()) {
            res.error = "WinRT initialization failed for GIF recording";
            return res;
        }

        std::error_code ec;
        if (output_path.has_parent_path()) fs::create_directories(output_path.parent_path(), ec);

        wil::com_ptr<IWICImagingFactory> wic;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
            res.error = "Failed to initialize WIC for GIF recording";
            return res;
        }

        wil::com_ptr<IWICStream> stream;
        if (FAILED(wic->CreateStream(&stream)) || !stream ||
            FAILED(stream->InitializeFromFilename(output_path.c_str(), GENERIC_WRITE))) {
            res.error = "Failed to open GIF output file";
            return res;
        }

        wil::com_ptr<IWICBitmapEncoder> encoder;
        if (FAILED(wic->CreateEncoder(GUID_ContainerFormatGif, nullptr, &encoder)) || !encoder ||
            FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache))) {
            encoder.reset();
            stream.reset();
            fs::remove(output_path, ec);
            res.error = "Failed to initialize WIC GIF encoder";
            return res;
        }

        // Write Logical Screen Descriptor dimensions + NETSCAPE2.0 infinite loop extension.
        wil::com_ptr<IWICMetadataQueryWriter> global_meta;
        if (SUCCEEDED(encoder->GetMetadataQueryWriter(&global_meta)) && global_meta) {
            if (w <= 0xFFFFu && h <= 0xFFFFu) {
                PROPVARIANT pv_w{};
                pv_w.vt = VT_UI2;
                pv_w.uiVal = static_cast<USHORT>(w);
                (void)global_meta->SetMetadataByName(L"/logscrdesc/Width", &pv_w);

                PROPVARIANT pv_h{};
                pv_h.vt = VT_UI2;
                pv_h.uiVal = static_cast<USHORT>(h);
                (void)global_meta->SetMetadataByName(L"/logscrdesc/Height", &pv_h);
            }

            std::array<BYTE, 11> app_id{'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0'};
            PROPVARIANT pv_app{};
            pv_app.vt = static_cast<VARTYPE>(static_cast<unsigned>(VT_UI1) | static_cast<unsigned>(VT_VECTOR));
            pv_app.caub.cElems = static_cast<ULONG>(app_id.size());
            pv_app.caub.pElems = app_id.data();

            std::array<BYTE, 4> loop_data{3, 1, 0, 0}; // 0 = loop infinitely
            PROPVARIANT pv_data{};
            pv_data.vt = static_cast<VARTYPE>(static_cast<unsigned>(VT_UI1) | static_cast<unsigned>(VT_VECTOR));
            pv_data.caub.cElems = static_cast<ULONG>(loop_data.size());
            pv_data.caub.pElems = loop_data.data();

            (void)global_meta->SetMetadataByName(L"/appext/Application", &pv_app);
            (void)global_meta->SetMetadataByName(L"/appext/data", &pv_data);
        }

        WgcRegionSurface surface;
        const auto wgc_mons = enumerate_wgc_monitors();
        if (!surface.init(region, wgc_mons, src_w, src_h, w, h, cfg.include_cursor, fps, res.error,
                          /*report_dirty_regions=*/true) ||
            !surface.init_cpu_pipeline(res.error)) {
            global_meta.reset();
            encoder.reset();
            stream.reset();
            fs::remove(output_path, ec);
            return res;
        }
        surface.wait_initial_frames(stop_requested_, 600u);
        const auto initial_frame_time = std::chrono::steady_clock::now();
        if (!stop_requested_.load(std::memory_order_acquire)) {
            (void)surface.prime_cpu_bgra(true, std::nullopt);
        }

        HighResFramePacer pacer;
        WgcPhaseGuard phase_guard;
        phase_guard.configure(fps, surface.primary_monitor_refresh_hz());
        if (const int64_t init_delay_ns = phase_guard.initial_phase_delay_ns();
            init_delay_ns > 0ll && !stop_requested_.load(std::memory_order_acquire)) {
            const int64_t arrive_ns = surface.latest_frame_arrived_ns();
            const auto anchor = (arrive_ns > 0ll)
                ? std::chrono::steady_clock::time_point{std::chrono::nanoseconds{arrive_ns}}
                : initial_frame_time;
            pacer.wait_until(anchor + std::chrono::nanoseconds{init_delay_ns}, stop_requested_);
        }

        const auto t0 = std::chrono::steady_clock::now();
        const uint16_t nominal_delay_cs = gif_frame_delay_cs(fps);
        const WICBitmapDitherType dither = cfg.gif_dither ? WICBitmapDitherTypeErrorDiffusion : WICBitmapDitherTypeNone;
        const UINT row_bytes = w * 4u;
        const size_t bgra_frame_bytes = static_cast<size_t>(row_bytes) * static_cast<size_t>(h);

        // Decoupled GIF encoding queue with a small bounded pool of reusable non-zero-initialized ByteBuffers
        // so heavy WIC median-cut quantization, dithering, LZW compression, and disk I/O never stall capture pacing.
        constexpr size_t MAX_GIF_POOL = 5u;
        constexpr size_t MAX_GIF_QUEUE = 3u;
        struct GifEncodeJob {
            ui::ByteBuffer bgra;
            uint32_t total_delay_cs = GIF_MIN_FRAME_DELAY_CS;
            bool full_frame = true;
            bool packed_crop = false;
            std::optional<RectI> dirty_rect;
        };

        std::mutex gif_q_mx;
        std::condition_variable gif_q_cv;
        std::deque<GifEncodeJob> gif_q;
        std::vector<ui::ByteBuffer> gif_free_bufs;
        gif_free_bufs.reserve(MAX_GIF_POOL);
        size_t gif_allocated_bufs = 0;
        bool gif_q_done = false;
        std::atomic<uint64_t> frames_written{0};

        const auto acquire_gif_buf = [&] -> ui::ByteBuffer {
            bool should_alloc = false;
            {
                const std::scoped_lock lk{gif_q_mx};
                if (!gif_free_bufs.empty()) {
                    ui::ByteBuffer buf = std::move(gif_free_bufs.back());
                    gif_free_bufs.pop_back();
                    return buf;
                }
                if (gif_allocated_bufs < MAX_GIF_POOL) {
                    ++gif_allocated_bufs;
                    should_alloc = true;
                }
            }
            if (should_alloc) {
                return ui::ByteBuffer(bgra_frame_bytes);
            }
            return {};
        };

        const auto recycle_gif_buf = [&](ui::ByteBuffer&& buf) {
            if (buf.empty()) return;
            const std::scoped_lock lk{gif_q_mx};
            gif_free_bufs.push_back(std::move(buf));
        };

        std::jthread gif_encoder_thread([&] {
            const ulp::win::COMWrapper<false> enc_com{static_cast<DWORD>(COINIT_MULTITHREADED)};
            wil::com_ptr<IWICPalette> reusable_palette;
            if (FAILED(wic->CreatePalette(&reusable_palette)) || !reusable_palette) {
                return;
            }
            ui::ByteBuffer indexed_cache;

            const auto write_gif_chunk = [&](UINT dx, UINT dy, UINT dw, UINT dh, uint16_t delay_cs,
                                             IWICBitmapSource* source_or_null,
                                             BYTE* indexed_pixels) -> bool {
                wil::com_ptr<IWICBitmapFrameEncode> frame;
                if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || !frame ||
                    FAILED(frame->Initialize(nullptr))) {
                    return false;
                }
                (void)frame->SetSize(dw, dh);
                WICPixelFormatGUID pf = GUID_WICPixelFormat8bppIndexed;
                (void)frame->SetPixelFormat(&pf);
                (void)frame->SetPalette(reusable_palette.get());

                wil::com_ptr<IWICMetadataQueryWriter> fmeta;
                if (SUCCEEDED(frame->GetMetadataQueryWriter(&fmeta)) && fmeta) {
                    PROPVARIANT pv_delay{};
                    pv_delay.vt = VT_UI2;
                    pv_delay.uiVal = delay_cs;
                    (void)fmeta->SetMetadataByName(L"/grctlext/Delay", &pv_delay);

                    PROPVARIANT pv_disp{};
                    pv_disp.vt = VT_UI1;
                    pv_disp.bVal = 1; // Do not dispose (preserves unchanged canvas outside cropped dirty sub-rect)
                    (void)fmeta->SetMetadataByName(L"/grctlext/Disposal", &pv_disp);

                    if (dx > 0u || dy > 0u) {
                        PROPVARIANT pv_left{};
                        pv_left.vt = VT_UI2;
                        pv_left.uiVal = static_cast<USHORT>(dx);
                        (void)fmeta->SetMetadataByName(L"/imgdesc/Left", &pv_left);

                        PROPVARIANT pv_top{};
                        pv_top.vt = VT_UI2;
                        pv_top.uiVal = static_cast<USHORT>(dy);
                        (void)fmeta->SetMetadataByName(L"/imgdesc/Top", &pv_top);
                    }
                }

                const HRESULT write_hr = (indexed_pixels != nullptr)
                    ? frame->WritePixels(dh, dw, dw * dh, indexed_pixels)
                    : frame->WriteSource(source_or_null, nullptr);
                if (SUCCEEDED(write_hr) && SUCCEEDED(frame->Commit())) {
                    frames_written.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
                return false;
            };

            for (;;) {
                GifEncodeJob job;
                {
                    std::unique_lock lk{gif_q_mx};
                    gif_q_cv.wait(lk, [&] {
                        return gif_q_done || !gif_q.empty() || cancel_requested_.load(std::memory_order_acquire);
                    });
                    if (cancel_requested_.load(std::memory_order_acquire)) break;
                    if (gif_q.empty()) {
                        if (gif_q_done) break;
                        continue;
                    }
                    job = std::move(gif_q.front());
                    gif_q.pop_front();
                }

                // Always recycle `job.bgra` AFTER all zero-copy WIC wrappers over `job.bgra` are destroyed.
                const auto recycle_guard = wil::scope_exit([&] {
                    recycle_gif_buf(std::move(job.bgra));
                });

                const bool is_first = (frames_written.load(std::memory_order_relaxed) == 0u);
                if (is_first && job.packed_crop) {
                    // Frame 0 failed to write; a partial dirty sub-rect cannot substitute for the initial canvas.
                    continue;
                }

                const RectI crop = (job.packed_crop && job.dirty_rect.has_value())
                    ? *job.dirty_rect
                    : select_gif_frame_crop_rect(is_first, job.full_frame, job.dirty_rect, w, h);
                const auto dx = static_cast<UINT>(crop.left);
                const auto dy = static_cast<UINT>(crop.top);
                const auto dw = static_cast<UINT>(crop.right - crop.left);
                const auto dh = static_cast<UINT>(crop.bottom - crop.top);
                if (dw == 0u || dh == 0u) continue;

                const UINT src_stride = job.packed_crop ? (dw * 4u) : row_bytes;
                const size_t required_bytes = job.packed_crop
                    ? (static_cast<size_t>(dh) * static_cast<size_t>(src_stride))
                    : bgra_frame_bytes;
                if (job.bgra.size() < required_bytes) continue;

                const uint8_t* src_ptr = job.packed_crop
                    ? job.bgra.data()
                    : (job.bgra.data() + (static_cast<size_t>(dy) * row_bytes) + (static_cast<size_t>(dx) * 4u));

                wil::com_ptr<MemoryBgrBitmapSource> src_view;
                src_view.attach(new (std::nothrow) MemoryBgrBitmapSource(src_ptr, dw, dh, src_stride));
                if (!src_view || cancel_requested_.load(std::memory_order_acquire)) continue;

                // Reuse the single IWICPalette across frames; IWICFormatConverter is single-use in WIC.
                wil::com_ptr<IWICFormatConverter> conv;
                if (FAILED(reusable_palette->InitializeFromBitmap(src_view.get(), cfg.gif_colors, FALSE)) ||
                    FAILED(wic->CreateFormatConverter(&conv)) || !conv ||
                    FAILED(conv->Initialize(src_view.get(), GUID_WICPixelFormat8bppIndexed, dither,
                                            reusable_palette.get(), 0.0, WICBitmapPaletteTypeCustom))) {
                    continue;
                }

                uint32_t rem_cs = std::max<uint32_t>(job.total_delay_cs, GIF_MIN_FRAME_DELAY_CS);
                if (rem_cs <= GIF_MAX_FRAME_DELAY_CS) {
                    (void)write_gif_chunk(dx, dy, dw, dh, static_cast<uint16_t>(rem_cs), conv.get(), nullptr);
                } else {
                    // Long static frame (> 5 s): materialize quantized/dithered 8bpp pixels ONCE and emit
                    // every 500 cs chunk from the cached indexed buffer without re-quantizing.
                    const size_t idx_bytes = static_cast<size_t>(dw) * static_cast<size_t>(dh);
                    indexed_cache.resize_for_overwrite(idx_bytes);
                    if (FAILED(conv->CopyPixels(nullptr, dw, static_cast<UINT>(idx_bytes), indexed_cache.data()))) {
                        continue;
                    }
                    // Drop WIC wrappers referencing `job.bgra` before chunk writes.
                    conv.reset();
                    src_view.reset();
                    while (rem_cs > GIF_MAX_FRAME_DELAY_CS) {
                        if (cancel_requested_.load(std::memory_order_acquire)) break;
                        if (!write_gif_chunk(dx, dy, dw, dh, GIF_MAX_FRAME_DELAY_CS, nullptr, indexed_cache.data())) break;
                        rem_cs -= GIF_MAX_FRAME_DELAY_CS;
                    }
                    if (!cancel_requested_.load(std::memory_order_acquire)) {
                        const auto tail_cs = static_cast<uint16_t>(
                            std::clamp<uint32_t>(rem_cs, GIF_MIN_FRAME_DELAY_CS, GIF_MAX_FRAME_DELAY_CS));
                        (void)write_gif_chunk(dx, dy, dw, dh, tail_cs, nullptr, indexed_cache.data());
                    }
                }
            }
        });

        uint64_t next_slot = 0;
        bool has_pending_job = false;
        GifEncodeJob pending_job;
        auto pending_start = t0;
        bool surface_dirty = !surface.has_pending_cpu_bgra();
        bool accum_full_dirty = surface_dirty;
        std::optional<RectI> accum_src_dirty;

        const auto resolve_out_dirty = [&](bool& out_full, std::optional<RectI>& out_rect) noexcept {
            if (accum_full_dirty || !accum_src_dirty) {
                out_full = true;
                out_rect.reset();
                return;
            }
            const auto mapped = map_dirty_rect_to_output(*accum_src_dirty, src_w, src_h, w, h);
            if (!mapped) {
                out_full = true;
                out_rect.reset();
                return;
            }
            // Apply the exact same crop threshold upfront so GPU/CPU partial staging always matches the encoder.
            const RectI chosen = select_gif_frame_crop_rect(false, false, mapped, w, h);
            if (chosen.left == 0 && chosen.top == 0 &&
                std::cmp_equal(chosen.right, w) && std::cmp_equal(chosen.bottom, h)) {
                out_full = true;
                out_rect.reset();
            } else {
                out_full = false;
                out_rect = chosen;
            }
        };

        const auto enqueue_gif_job = [&](GifEncodeJob&& job) {
            {
                const std::scoped_lock lk{gif_q_mx};
                gif_q.push_back(std::move(job));
            }
            gif_q_cv.notify_one();
        };

        while (!stop_requested_.load(std::memory_order_acquire)) {
            const auto cap_time = std::chrono::steady_clock::now();
            const int64_t cap_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(cap_time.time_since_epoch()).count();
            const int64_t elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(cap_time - t0).count();
            const uint64_t slot = resolve_next_frame_slot(next_slot, elapsed_ns - phase_guard.wake_offset_ns(), fps);

            const bool got_new_wgc_frame = surface.update_from_monitors_with_dirty(accum_src_dirty, accum_full_dirty);
            if (got_new_wgc_frame) {
                surface_dirty = true;
            }

            if (!has_pending_job) {
                if (auto buf = acquire_gif_buf(); !buf.empty()) {
                    bool ok = false;
                    if (surface.has_pending_cpu_bgra()) {
                        bool next_full = true;
                        std::optional<RectI> next_dirty;
                        if (surface_dirty) resolve_out_dirty(next_full, next_dirty);
                        ok = surface.readback_cpu_bgra_pipelined(
                            surface_dirty, next_full, next_dirty, buf.data(), row_bytes);
                        if (ok && surface_dirty) {
                            surface_dirty = false;
                            accum_full_dirty = false;
                            accum_src_dirty.reset();
                        }
                    } else {
                        ok = surface.readback_cpu_bgra_into(buf.data(), row_bytes);
                        if (ok) {
                            surface_dirty = false;
                            accum_full_dirty = false;
                            accum_src_dirty.reset();
                        }
                    }
                    if (ok) {
                        if (!res.first_frame) {
                            res.first_frame = WgcRegionSurface::make_thumbnail_from_bgra(buf.data(), w, h, row_bytes);
                        }
                        pending_job = GifEncodeJob{
                            .bgra = std::move(buf),
                            .total_delay_cs = 0u,
                            .full_frame = true,
                            .packed_crop = false,
                            .dirty_rect = std::nullopt,
                        };
                        has_pending_job = true;
                        pending_start = cap_time;
                    } else {
                        recycle_gif_buf(std::move(buf));
                    }
                }
            } else if (surface.has_pending_cpu_bgra()) {
                bool queue_has_room = false;
                {
                    const std::scoped_lock lk{gif_q_mx};
                    queue_has_room = (gif_q.size() < MAX_GIF_QUEUE);
                }
                if (queue_has_room) {
                    if (auto next_buf = acquire_gif_buf(); !next_buf.empty()) {
                        bool next_full = true;
                        std::optional<RectI> next_dirty;
                        if (surface_dirty) resolve_out_dirty(next_full, next_dirty);

                        bool read_full = true;
                        std::optional<RectI> read_dirty;
                        bool read_packed = false;
                        if (surface.readback_cpu_bgra_pipelined(
                                surface_dirty, next_full, next_dirty,
                                next_buf.data(), row_bytes, &read_full, &read_dirty, &read_packed)) {
                            if (surface_dirty) {
                                surface_dirty = false;
                                accum_full_dirty = false;
                                accum_src_dirty.reset();
                            }
                            const int64_t held_ms = std::chrono::duration_cast<std::chrono::milliseconds>(cap_time - pending_start).count();
                            pending_job.total_delay_cs = (held_ms > 0)
                                ? gif_elapsed_delay_cs(held_ms)
                                : static_cast<uint32_t>(nominal_delay_cs);
                            enqueue_gif_job(std::move(pending_job));

                            pending_job = GifEncodeJob{
                                .bgra = std::move(next_buf),
                                .total_delay_cs = 0u,
                                .full_frame = read_full,
                                .packed_crop = read_packed,
                                .dirty_rect = read_dirty,
                            };
                            pending_start = cap_time;
                        } else {
                            recycle_gif_buf(std::move(next_buf));
                        }
                    }
                }
            } else if (surface_dirty) {
                // Screen transitioned from static -> motion: submit GPU copy into staging slot asynchronously
                // (0 ms Map() stall on this tick) so the next tick maps it immediately.
                bool next_full = true;
                std::optional<RectI> next_dirty;
                resolve_out_dirty(next_full, next_dirty);
                if (surface.prime_cpu_bgra(next_full, next_dirty)) {
                    surface_dirty = false;
                    accum_full_dirty = false;
                    accum_src_dirty.reset();
                }
            }
            // Static screen (`!surface_dirty && !surface.has_pending_cpu_bgra()`):
            // Keep extending `pending_job`'s duration with zero GPU readback, zero quantization, and zero dithering.

            if (surface.single_monitor_full_cover()) {
                (void)phase_guard.observe(cap_ns, surface.latest_frame_arrived_ns(), got_new_wgc_frame);
            }

            next_slot = slot + 1ull;
            pacer.wait_until(
                t0 + std::chrono::nanoseconds{frame_index_to_ns(next_slot, fps) + phase_guard.wake_offset_ns()},
                stop_requested_);
        }

        const auto end_time = std::chrono::steady_clock::now();
        res.duration_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(end_time - t0).count());

        if (has_pending_job && !cancel_requested_.load(std::memory_order_acquire)) {
            const int64_t held_ms = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - pending_start).count();
            pending_job.total_delay_cs = std::max<uint32_t>(gif_elapsed_delay_cs(held_ms), nominal_delay_cs);
            enqueue_gif_job(std::move(pending_job));
            has_pending_job = false;

            // Drain any final in-flight ping-pong staging frame if a pooled buffer is immediately available.
            if (surface.has_pending_cpu_bgra()) {
                if (auto tail_buf = acquire_gif_buf(); !tail_buf.empty()) {
                    bool read_full = true;
                    std::optional<RectI> read_dirty;
                    bool read_packed = false;
                    if (surface.readback_cpu_bgra_pipelined(
                            false, true, std::nullopt, tail_buf.data(), row_bytes, &read_full, &read_dirty, &read_packed)) {
                        enqueue_gif_job(GifEncodeJob{
                            .bgra = std::move(tail_buf),
                            .total_delay_cs = nominal_delay_cs,
                            .full_frame = read_full,
                            .packed_crop = read_packed,
                            .dirty_rect = read_dirty,
                        });
                    } else {
                        recycle_gif_buf(std::move(tail_buf));
                    }
                }
            }
        } else {
            pending_job.bgra.reset();
        }

        {
            const std::scoped_lock lk{gif_q_mx};
            gif_q_done = true;
        }
        gif_q_cv.notify_one();
        if (gif_encoder_thread.joinable()) gif_encoder_thread.join();
        gif_q.clear();
        gif_free_bufs.clear();
        surface.shutdown();

        if (cancel_requested_.load(std::memory_order_acquire)) {
            global_meta.reset();
            encoder.reset();
            stream.reset();
            fs::remove(output_path, ec);
            res.cancelled = true;
            res.ok = false;
            return res;
        }

        if (frames_written.load(std::memory_order_relaxed) > 0 && SUCCEEDED(encoder->Commit())) {
            global_meta.reset();
            encoder.reset();
            stream.reset();
            res.size_bytes = fs::file_size(output_path, ec);
            if (ec) res.size_bytes = 0;
            res.ok = true;
        } else {
            global_meta.reset();
            encoder.reset();
            stream.reset();
            fs::remove(output_path, ec);
            res.error = frames_written.load(std::memory_order_relaxed) == 0
                ? "No GIF frames were captured"
                : "Failed to finalize GIF file";
        }
        return res;
    }

    std::atomic<bool> active_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> cancel_requested_{false};
    std::atomic<bool> desktop_audio_active_{false};
    std::atomic<bool> mic_audio_active_{false};
    std::chrono::steady_clock::time_point start_time_{};
    RECT region_{};
    std::jthread worker_;
};

} // namespace capusy
