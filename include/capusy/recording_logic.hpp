#pragma once

#include "string_helpers.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace capusy {

enum class RecordFormat : uint8_t {
    Mp4 = 0,
    Wmv = 1,
    Gif = 2,
};

enum class VideoCodec : uint8_t {
    H264 = 0,
    Hevc = 1,
    Av1 = 2,
};

enum class H264Profile : uint8_t {
    Baseline = 0,
    Main = 1,
    High = 2,
};

enum class RateControlMode : uint8_t {
    Vbr = 0,
    Quality = 1,
    Cbr = 2,
};

inline constexpr uint32_t RECORD_FPS_MIN = 5u;
inline constexpr uint32_t RECORD_FPS_MAX = 240u;
inline constexpr uint32_t RECORD_GIF_FPS_MAX = 30u;
inline constexpr uint32_t RECORD_BITRATE_MIN_MBPS = 1u;
inline constexpr uint32_t RECORD_BITRATE_MAX_MBPS = 50u;
inline constexpr uint32_t RECORD_QUALITY_MIN = 10u;
inline constexpr uint32_t RECORD_QUALITY_MAX = 100u;
inline constexpr uint32_t RECORD_SCALE_MIN_PCT = 25u;
inline constexpr uint32_t RECORD_SCALE_MAX_PCT = 100u;
inline constexpr uint32_t RECORD_KEYFRAME_AUTO = 0u;
inline constexpr uint32_t RECORD_KEYFRAME_MIN_S = 1u;
inline constexpr uint32_t RECORD_KEYFRAME_MAX_S = 10u;

[[nodiscard]] inline RecordFormat parse_record_format(std::string_view s) noexcept {
    if (s == "wmv" || s == "WMV" || s == "asf" || s == "ASF") return RecordFormat::Wmv;
    if (s == "gif" || s == "GIF") return RecordFormat::Gif;
    return RecordFormat::Mp4;
}

[[nodiscard]] inline std::string_view record_format_key(RecordFormat fmt) noexcept {
    switch (fmt) {
        case RecordFormat::Mp4: return "mp4";
        case RecordFormat::Wmv: return "wmv";
        case RecordFormat::Gif: return "gif";
    }
    return "mp4";
}

[[nodiscard]] inline std::wstring_view record_format_ext(RecordFormat fmt) noexcept {
    switch (fmt) {
        case RecordFormat::Mp4: return L".mp4";
        case RecordFormat::Wmv: return L".wmv";
        case RecordFormat::Gif: return L".gif";
    }
    return L".mp4";
}

[[nodiscard]] inline std::string_view record_format_label_utf8(RecordFormat fmt) noexcept {
    switch (fmt) {
        case RecordFormat::Mp4: return "MP4";
        case RecordFormat::Wmv: return "WMV";
        case RecordFormat::Gif: return "GIF";
    }
    return "MP4";
}

[[nodiscard]] inline std::wstring_view record_format_label(RecordFormat fmt) noexcept {
    switch (fmt) {
        case RecordFormat::Mp4: return L"MP4";
        case RecordFormat::Wmv: return L"WMV";
        case RecordFormat::Gif: return L"GIF";
    }
    return L"MP4";
}

[[nodiscard]] inline bool record_format_supports_audio(RecordFormat fmt) noexcept {
    return fmt != RecordFormat::Gif;
}

[[nodiscard]] inline bool record_format_uses_mf(RecordFormat fmt) noexcept {
    return fmt != RecordFormat::Gif;
}

[[nodiscard]] inline VideoCodec parse_video_codec(std::string_view s) noexcept {
    if (s == "av1" || s == "AV1" || s == "av01" || s == "AV01") {
        return VideoCodec::Av1;
    }
    if (s == "hevc" || s == "HEVC" || s == "h265" || s == "H265" || s == "h.265" || s == "H.265") {
        return VideoCodec::Hevc;
    }
    return VideoCodec::H264;
}

[[nodiscard]] inline std::string_view video_codec_key(VideoCodec c) noexcept {
    switch (c) {
        case VideoCodec::H264: return "h264";
        case VideoCodec::Hevc: return "hevc";
        case VideoCodec::Av1: return "av1";
    }
    return "h264";
}

[[nodiscard]] inline std::wstring_view video_codec_label(VideoCodec c) noexcept {
    switch (c) {
        case VideoCodec::H264: return L"H.264";
        case VideoCodec::Hevc: return L"HEVC (H.265)";
        case VideoCodec::Av1: return L"AV1";
    }
    return L"H.264";
}

[[nodiscard]] inline std::wstring_view video_codec_short_label(VideoCodec c) noexcept {
    switch (c) {
        case VideoCodec::H264: return L"H.264";
        case VideoCodec::Hevc: return L"HEVC";
        case VideoCodec::Av1: return L"AV1";
    }
    return L"H.264";
}

[[nodiscard]] inline H264Profile parse_h264_profile(std::string_view s) noexcept {
    if (s == "baseline" || s == "Baseline" || s == "base") return H264Profile::Baseline;
    if (s == "main" || s == "Main") return H264Profile::Main;
    return H264Profile::High;
}

[[nodiscard]] inline std::string_view h264_profile_key(H264Profile p) noexcept {
    switch (p) {
        case H264Profile::Baseline: return "baseline";
        case H264Profile::Main: return "main";
        case H264Profile::High: return "high";
    }
    return "high";
}

[[nodiscard]] inline std::wstring_view h264_profile_label(H264Profile p) noexcept {
    switch (p) {
        case H264Profile::Baseline: return L"Baseline";
        case H264Profile::Main: return L"Main";
        case H264Profile::High: return L"High";
    }
    return L"High";
}

[[nodiscard]] inline RateControlMode parse_rate_control(std::string_view s) noexcept {
    if (s == "quality" || s == "Quality" || s == "cqp" || s == "CQP") return RateControlMode::Quality;
    if (s == "cbr" || s == "CBR") return RateControlMode::Cbr;
    return RateControlMode::Vbr;
}

[[nodiscard]] inline std::string_view rate_control_key(RateControlMode m) noexcept {
    switch (m) {
        case RateControlMode::Vbr: return "vbr";
        case RateControlMode::Quality: return "quality";
        case RateControlMode::Cbr: return "cbr";
    }
    return "vbr";
}

[[nodiscard]] inline std::wstring_view rate_control_label(RateControlMode m) noexcept {
    switch (m) {
        case RateControlMode::Vbr: return L"VBR";
        case RateControlMode::Quality: return L"Quality";
        case RateControlMode::Cbr: return L"CBR";
    }
    return L"VBR";
}

[[nodiscard]] inline uint32_t clamp_record_fps(uint32_t fps) noexcept {
    return std::clamp(fps, RECORD_FPS_MIN, RECORD_FPS_MAX);
}

[[nodiscard]] inline uint32_t effective_record_fps(uint32_t fps, RecordFormat fmt) noexcept {
    const uint32_t hi = (fmt == RecordFormat::Gif) ? RECORD_GIF_FPS_MAX : RECORD_FPS_MAX;
    return std::clamp(fps, RECORD_FPS_MIN, hi);
}

/// Parses a user-entered custom frame rate string (e.g. `L"120"`) and clamps it to the valid range for `fmt`.
/// Returns `std::nullopt` if empty or containing non-digit characters.
[[nodiscard]] inline std::optional<uint32_t> parse_custom_fps_input(std::wstring_view raw, RecordFormat fmt) noexcept {
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) raw.remove_prefix(1);
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t')) raw.remove_suffix(1);
    if (raw.empty()) return std::nullopt;
    uint32_t val = 0;
    for (const wchar_t ch : raw) {
        if (ch < L'0' || ch > L'9') return std::nullopt;
        const auto digit = static_cast<uint32_t>(ch - L'0');
        if (val <= 10000u) {
            val = (val * 10u) + digit;
        }
    }
    return effective_record_fps(val, fmt);
}

[[nodiscard]] inline uint32_t clamp_record_bitrate_mbps(uint32_t mbps) noexcept {
    return std::clamp(mbps, RECORD_BITRATE_MIN_MBPS, RECORD_BITRATE_MAX_MBPS);
}

[[nodiscard]] inline uint32_t clamp_record_quality(uint32_t quality) noexcept {
    return std::clamp(quality, RECORD_QUALITY_MIN, RECORD_QUALITY_MAX);
}

[[nodiscard]] inline uint32_t clamp_record_scale_pct(uint32_t pct) noexcept {
    return std::clamp(pct, RECORD_SCALE_MIN_PCT, RECORD_SCALE_MAX_PCT);
}

/// Clamps keyframe interval in seconds; `0` (`RECORD_KEYFRAME_AUTO`) means Auto / encoder default.
[[nodiscard]] inline uint32_t clamp_record_keyframe_s(uint32_t seconds) noexcept {
    if (seconds == RECORD_KEYFRAME_AUTO) return RECORD_KEYFRAME_AUTO;
    return std::clamp(seconds, RECORD_KEYFRAME_MIN_S, RECORD_KEYFRAME_MAX_S);
}

/// Snaps audio bitrate to a value natively supported by Windows Media Foundation AAC & WMA encoders.
[[nodiscard]] inline uint32_t normalize_audio_bitrate_kbps(uint32_t kbps) noexcept {
    if (kbps <= 112u) return 96u;
    if (kbps <= 144u) return 128u;
    if (kbps <= 176u) return 160u;
    return 192u;
}

[[nodiscard]] inline uint32_t normalize_audio_sample_rate(uint32_t hz) noexcept {
    return (hz <= 46000u) ? 44100u : 48000u;
}

[[nodiscard]] inline uint32_t normalize_audio_channels(uint32_t ch) noexcept {
    return (ch <= 1u) ? 1u : 2u;
}

[[nodiscard]] inline uint32_t normalize_gif_colors(uint32_t colors) noexcept {
    if (colors <= 96u) return 64u;
    if (colors <= 192u) return 128u;
    return 256u;
}

/// Computes scaled output video dimensions (enforcing >= 16x16 and optional even alignment for H.264/HEVC/WMV).
[[nodiscard]] inline std::pair<uint32_t, uint32_t> compute_scaled_video_dimensions(
    uint32_t src_w, uint32_t src_h, uint32_t scale_pct, bool require_even = true) noexcept {
    const uint32_t pct = clamp_record_scale_pct(scale_pct);
    uint32_t w = (pct == 100u)
        ? src_w
        : static_cast<uint32_t>(std::lround((static_cast<double>(src_w) * pct) / 100.0));
    uint32_t h = (pct == 100u)
        ? src_h
        : static_cast<uint32_t>(std::lround((static_cast<double>(src_h) * pct) / 100.0));
    if (require_even) {
        w &= ~1u;
        h &= ~1u;
    }
    w = std::max(w, 16u);
    h = std::max(h, 16u);
    return {w, h};
}

inline constexpr uint16_t GIF_MIN_FRAME_DELAY_CS = 2u;
inline constexpr uint16_t GIF_MAX_FRAME_DELAY_CS = 500u;

/// Computes GIF frame delay in centiseconds (1/100 s) for a nominal frame rate.
[[nodiscard]] inline uint16_t gif_frame_delay_cs(uint32_t fps) noexcept {
    const uint32_t clamped = effective_record_fps(fps, RecordFormat::Gif);
    const auto cs = static_cast<uint32_t>(std::lround(100.0 / static_cast<double>(clamped)));
    return static_cast<uint16_t>(std::clamp(cs, 2u, 100u));
}

/// Converts an elapsed display duration in milliseconds to rounded GIF centiseconds (1/100 s).
[[nodiscard]] constexpr uint32_t gif_elapsed_delay_cs(int64_t elapsed_ms) noexcept {
    if (elapsed_ms <= 0) return 0u;
    return static_cast<uint32_t>((elapsed_ms + 5ll) / 10ll);
}

/// Exact rational Media Foundation timestamp (in 100ns units) for frame index `frame_idx` at `fps`.
[[nodiscard]] constexpr int64_t frame_index_to_100ns(uint64_t frame_idx, uint32_t fps) noexcept {
    const uint64_t denom = (fps > 0u) ? static_cast<uint64_t>(fps) : 1ull;
    return static_cast<int64_t>((frame_idx * 10'000'000ull) / denom);
}

/// Exact rational deadline offset (in nanoseconds) for frame index `frame_idx` at `fps`.
[[nodiscard]] constexpr int64_t frame_index_to_ns(uint64_t frame_idx, uint32_t fps) noexcept {
    const uint64_t denom = (fps > 0u) ? static_cast<uint64_t>(fps) : 1ull;
    return static_cast<int64_t>((frame_idx * 1'000'000'000ull) / denom);
}

/// Resolves the next frame slot index for drift-free CFR pacing with A/V sync protection.
/// When on time (or slightly behind by <= 1 frame), preserves exact `next_idx` on the CFR grid.
/// If a stall causes the pipeline to fall behind by > 1 frame, advances to `wall_slot` so A/V sync never drifts.
[[nodiscard]] constexpr uint64_t resolve_next_frame_slot(uint64_t next_idx, int64_t elapsed_ns, uint32_t fps) noexcept {
    if (elapsed_ns <= 0 || fps == 0u) return next_idx;
    const uint64_t wall_slot = (static_cast<uint64_t>(elapsed_ns) * static_cast<uint64_t>(fps)) / 1'000'000'000ull;
    return (wall_slot > next_idx + 1ull) ? wall_slot : next_idx;
}

struct RectI {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
};

/// Returns true when a floating recording pill of height `pill_h` cannot sit cleanly
/// below or above `region` inside `work_area` without overlapping `region`
/// (e.g. full-screen or maximized recordings), so tray-icon controls should be used instead.
[[nodiscard]] constexpr bool should_use_tray_recording_mode(
    RectI region, RectI work_area, int pill_h, int gap = 10, int edge_pad = 8) noexcept {
    const bool fits_below = (region.bottom + gap + pill_h) <= (work_area.bottom - edge_pad);
    const bool fits_above = (region.top - gap - pill_h) >= (work_area.top + edge_pad);
    return !fits_below && !fits_above;
}

/// Maps the user-facing recording quality slider (`10..100`) and output dimensions to an
/// effective Media Foundation `CODECAPI_AVEncCommonQuality` target (`0..100`).
///
/// Used directly when an encoder MFT does not expose `CODECAPI_AVEncVideoEncodeQP` for real-time
/// calibration (or for AV1, which uses a 0–255 qindex rather than H.264/HEVC 0–51 QP).
[[nodiscard]] inline uint32_t compute_effective_mf_quality(uint32_t quality, uint32_t width, uint32_t height) noexcept {
    const uint32_t q = clamp_record_quality(quality);
    const double t = static_cast<double>(q - RECORD_QUALITY_MIN) /
                     static_cast<double>(RECORD_QUALITY_MAX - RECORD_QUALITY_MIN);
    double eff = t * 100.0; // 10 -> 0 (QP ~44), 50 -> ~44 (QP ~32), 80 -> ~78 (QP ~22), 100 -> 100 (QP ~16)

    const double area = static_cast<double>(std::max(width, 16u)) *
                        static_cast<double>(std::max(height, 16u));
    constexpr double SMALL_REF_AREA = 960.0 * 540.0;
    if (area < SMALL_REF_AREA) {
        // Smooth log-area boost: 0 at >= 960x540, up to +42 for tiny regions (~200x150 and smaller)
        const double smallness = std::clamp(std::log2(SMALL_REF_AREA / area) / 4.0, 0.0, 1.0);
        eff += smallness * 42.0;
    }

    return static_cast<uint32_t>(std::clamp(std::lround(eff), 0l, 100l));
}

/// Computes a GPU-independent H.264/HEVC target QP (`16..44`) from the user quality slider
/// (`10..100`) and output dimensions.
///
/// Large captures (`>= 960×540`) span QP `44` (at Q=10) down to QP `16` (at Q=100). Smaller
/// captures receive up to a `-12` QP boost so small UI text stays sharp at negligible file size.
[[nodiscard]] inline uint32_t compute_target_encode_qp(uint32_t quality, uint32_t width, uint32_t height) noexcept {
    const uint32_t q = clamp_record_quality(quality);
    const double t = static_cast<double>(q - RECORD_QUALITY_MIN) /
                     static_cast<double>(RECORD_QUALITY_MAX - RECORD_QUALITY_MIN);
    double qp = 44.0 - (t * 28.0); // 10 -> 44, 50 -> ~32, 80 -> ~22, 100 -> 16

    const double area = static_cast<double>(std::max(width, 16u)) *
                        static_cast<double>(std::max(height, 16u));
    constexpr double SMALL_REF_AREA = 960.0 * 540.0;
    if (area < SMALL_REF_AREA) {
        const double smallness = std::clamp(std::log2(SMALL_REF_AREA / area) / 4.0, 0.0, 1.0);
        qp -= smallness * 12.0;
    }

    return static_cast<uint32_t>(std::clamp(std::lround(qp), 16l, 44l));
}

/// Solves for the `CODECAPI_AVEncCommonQuality` (`0..100`) value that hits `target_qp` given an
/// encoder MFT's probed QP endpoints at `AVEncCommonQuality = 0` and `100`.
/// Returns `std::nullopt` if the encoder's reported QP range is invalid or not in H.264/HEVC `0..51` scale.
[[nodiscard]] inline std::optional<uint32_t> solve_mf_quality_for_target_qp(
    uint32_t target_qp, uint32_t qp_at_q0, uint32_t qp_at_q100) noexcept {
    if (qp_at_q0 > 51u || qp_at_q0 <= qp_at_q100 || (qp_at_q0 - qp_at_q100) < 6u) {
        return std::nullopt;
    }
    const auto span = static_cast<double>(qp_at_q0 - qp_at_q100);
    const double ratio = std::clamp((static_cast<double>(qp_at_q0) - static_cast<double>(target_qp)) / span, 0.0, 1.0);
    return static_cast<uint32_t>(std::clamp(std::lround(ratio * 100.0), 0l, 100l));
}

/// Estimates a resolution-, frame-rate-, and codec-aware average bitrate (in bps) for Quality
/// rate-control mode. Used both as the MF output media type `MF_MT_AVG_BITRATE` hint and as the
/// effective VBR bitrate if a hardware encoder MFT ignores `eAVEncCommonRateControlMode_Quality`.
[[nodiscard]] inline uint32_t estimate_quality_hint_bitrate_bps(
    uint32_t quality, uint32_t width, uint32_t height, uint32_t fps,
    VideoCodec codec = VideoCodec::H264, RecordFormat fmt = RecordFormat::Mp4) noexcept {
    const uint32_t q = clamp_record_quality(quality);
    const uint32_t clamped_fps = clamp_record_fps(fps);
    const double w = static_cast<double>(std::max(width, 16u));
    const double h = static_cast<double>(std::max(height, 16u));

    // Exponential quality curve anchored at 1920x1080 @ 30 FPS H.264:
    //   Q=10 -> 0.80 Mbps, Q=50 -> ~3.6 Mbps, Q=80 -> ~11.3 Mbps, Q=100 -> 24.0 Mbps
    const double t = static_cast<double>(q - RECORD_QUALITY_MIN) /
                     static_cast<double>(RECORD_QUALITY_MAX - RECORD_QUALITY_MIN);
    constexpr double BASE_1080P30_LOW_BPS = 800'000.0;
    constexpr double BASE_1080P30_RATIO = 30.0; // 0.80 Mbps * 30.0 = 24.0 Mbps
    const double base_bps = BASE_1080P30_LOW_BPS * std::pow(BASE_1080P30_RATIO, t);

    // Sub-linear area scaling (exponent 0.80) gives tiny regions higher bits-per-pixel for crisp
    // text while keeping 4K bitrates realistic (~3.0x 1080p rather than 4.0x).
    constexpr double REF_AREA = 1920.0 * 1080.0;
    const double area_factor = std::pow((w * h) / REF_AREA, 0.80);

    // Sub-linear FPS scaling (exponent 0.75) reflects inter-frame redundancy at high refresh rates.
    const double fps_factor = std::pow(static_cast<double>(clamped_fps) / 30.0, 0.75);

    double codec_factor = 1.0;
    if (fmt == RecordFormat::Wmv) {
        codec_factor = 1.15;
    } else if (codec == VideoCodec::Hevc) {
        codec_factor = 0.75;
    } else if (codec == VideoCodec::Av1) {
        codec_factor = 0.65;
    }

    const double est_bps = base_bps * area_factor * fps_factor * codec_factor;
    constexpr double MIN_BPS = 150'000.0;     // 150 kbps floor for tiny regions
    constexpr double MAX_BPS = 100'000'000.0; // 100 Mbps ceiling for 4K high-FPS
    return static_cast<uint32_t>(std::clamp(std::llround(est_bps),
                                            static_cast<long long>(MIN_BPS),
                                            static_cast<long long>(MAX_BPS)));
}

/// Returns true if a history entry's format or file extension indicates an animated GIF recording.
[[nodiscard]] inline bool is_gif_capture(std::string_view format, std::string_view path) noexcept {
    if (format == "GIF" || format == "gif") return true;
    if (path.size() >= 4) {
        const std::string_view tail = path.substr(path.size() - 4);
        if (tail == ".gif" || tail == ".GIF" || tail == ".Gif") return true;
    }
    return false;
}

/// Formats a compact recording spec string for overlays (e.g. `MP4 • H.264 • 30 FPS • 12M`).
[[nodiscard]] inline FixedWString<80> format_recording_spec_summary(
    RecordFormat fmt, VideoCodec codec, RateControlMode rc, uint32_t fps,
    uint32_t bitrate_mbps, uint32_t quality, uint32_t scale_pct, uint32_t gif_colors) noexcept {
    FixedWString<80> s;
    s.append(record_format_label(fmt));
    if (fmt == RecordFormat::Mp4) {
        s.append(L" • ");
        s.append(video_codec_short_label(codec));
    }
    s.append(L" • ");
    s.append(to_fixed_wstr<8>(effective_record_fps(fps, fmt)));
    s.append(L" FPS");
    if (fmt == RecordFormat::Gif) {
        s.append(L" • ");
        s.append(to_fixed_wstr<8>(normalize_gif_colors(gif_colors)));
        s.append(L"c");
    } else if (rc == RateControlMode::Quality) {
        s.append(L" • Q");
        s.append(to_fixed_wstr<8>(clamp_record_quality(quality)));
    } else {
        s.append(L" • ");
        s.append(to_fixed_wstr<8>(clamp_record_bitrate_mbps(bitrate_mbps)));
        s.append(L"M");
    }
    if (const uint32_t sc = clamp_record_scale_pct(scale_pct); sc < 100u) {
        s.append(L" • ");
        s.append(to_fixed_wstr<8>(sc));
        s.append(L"%");
    }
    return s;
}

} // namespace capusy
