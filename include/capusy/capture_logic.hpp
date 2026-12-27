#pragma once

#include "string_helpers.hpp"

#include <usylibpp/util/byte_buffer.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <tmmintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#elif defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#endif
#define CAPUSY_X86_SIMD 1
#endif

namespace capusy {

enum class ImageFormat : uint8_t {
    Png = 0,
    Jpeg = 1,
    Bmp = 2,
    Tiff = 3,
};

[[nodiscard]] inline ImageFormat parse_image_format(std::string_view s) noexcept {
    if (s == "jpeg" || s == "jpg" || s == "JPEG" || s == "JPG") return ImageFormat::Jpeg;
    if (s == "bmp" || s == "BMP") return ImageFormat::Bmp;
    if (s == "tiff" || s == "tif" || s == "TIFF" || s == "TIF") return ImageFormat::Tiff;
    return ImageFormat::Png;
}

[[nodiscard]] inline std::string_view image_format_key(ImageFormat fmt) noexcept {
    switch (fmt) {
        case ImageFormat::Png: return "png";
        case ImageFormat::Jpeg: return "jpeg";
        case ImageFormat::Bmp: return "bmp";
        case ImageFormat::Tiff: return "tiff";
    }
    return "png";
}

[[nodiscard]] inline std::wstring_view image_format_ext(ImageFormat fmt) noexcept {
    switch (fmt) {
        case ImageFormat::Png: return L".png";
        case ImageFormat::Jpeg: return L".jpg";
        case ImageFormat::Bmp: return L".bmp";
        case ImageFormat::Tiff: return L".tiff";
    }
    return L".png";
}

[[nodiscard]] inline std::string_view image_format_label_utf8(ImageFormat fmt) noexcept {
    switch (fmt) {
        case ImageFormat::Png: return "PNG";
        case ImageFormat::Jpeg: return "JPEG";
        case ImageFormat::Bmp: return "BMP";
        case ImageFormat::Tiff: return "TIFF";
    }
    return "PNG";
}

[[nodiscard]] inline std::wstring_view image_format_label(ImageFormat fmt) noexcept {
    switch (fmt) {
        case ImageFormat::Png: return L"PNG";
        case ImageFormat::Jpeg: return L"JPEG";
        case ImageFormat::Bmp: return L"BMP";
        case ImageFormat::Tiff: return L"TIFF";
    }
    return L"PNG";
}

[[nodiscard]] inline bool image_format_supports_quality(ImageFormat fmt) noexcept {
    return fmt == ImageFormat::Jpeg;
}

struct CaptureDateTime {
    uint16_t year = 0;
    uint16_t month = 0;
    uint16_t day = 0;
    uint16_t hour = 0;
    uint16_t minute = 0;
    uint16_t second = 0;
    uint16_t millisecond = 0;
};

/// Formats a ShareX-compatible `YYYY-MM` subfolder name.
[[nodiscard]] inline FixedWString<8> format_year_month(uint16_t year, uint16_t month) noexcept {
    FixedWString<8> ym;
    ym.append(to_fixed_wstr<8>(year));
    ym.push_back(L'-');
    ym.push_back(static_cast<wchar_t>(L'0' + ((month / 10) % 10)));
    ym.push_back(static_cast<wchar_t>(L'0' + (month % 10)));
    return ym;
}

/// Pure folder builder taking explicit local date/time: returns `dir / YYYY-MM` when `split_by_month` is enabled, otherwise `dir`.
[[nodiscard]] inline std::filesystem::path resolve_active_capture_dir_for_time(
    const std::filesystem::path& dir, const CaptureDateTime& dt, bool split_by_month) {
    if (split_by_month) {
        const FixedWString<8> ym = format_year_month(dt.year, dt.month);
        return dir / std::wstring_view{ym};
    }
    return dir;
}

/// Extracts a safe filename prefix from a window executable/process name (e.g. "Code.exe" -> "Code").
/// Strips any directory prefix, trailing ".exe" (case-insensitive), trims whitespace/dots,
/// replaces invalid Windows filename characters with '_', and falls back to "capusy" when empty.
[[nodiscard]] inline FixedWString<64> sanitize_capture_prefix(std::wstring_view raw) noexcept {
    if (const size_t slash = raw.find_last_of(L"\\/"); slash != std::wstring_view::npos) {
        raw.remove_prefix(slash + 1);
    }

    const auto is_ws = [](wchar_t c) noexcept {
        return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
    };
    while (!raw.empty() && is_ws(raw.front())) raw.remove_prefix(1);
    while (!raw.empty() && is_ws(raw.back())) raw.remove_suffix(1);

    if (raw.size() >= 4) {
        const std::wstring_view tail = raw.substr(raw.size() - 4);
        const auto ascii_low = [](wchar_t c) noexcept -> wchar_t {
            return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
        };
        if (tail[0] == L'.' && ascii_low(tail[1]) == L'e' && ascii_low(tail[2]) == L'x' && ascii_low(tail[3]) == L'e') {
            raw.remove_suffix(4);
        }
    }

    while (!raw.empty() && (is_ws(raw.front()) || raw.front() == L'.')) raw.remove_prefix(1);
    while (!raw.empty() && (is_ws(raw.back()) || raw.back() == L'.')) raw.remove_suffix(1);

    if (raw.size() > FixedWString<64>::capacity()) {
        raw = raw.substr(0, FixedWString<64>::capacity());
        while (!raw.empty() && (is_ws(raw.back()) || raw.back() == L'.')) raw.remove_suffix(1);
    }

    FixedWString<64> out;
    bool has_valid_char = false;
    for (const wchar_t raw_c : raw) {
        if (raw_c < 0x20 || raw_c == L'<' || raw_c == L'>' || raw_c == L':' || raw_c == L'"' ||
            raw_c == L'/' || raw_c == L'\\' || raw_c == L'|' || raw_c == L'?' || raw_c == L'*') {
            out.push_back(L'_');
        } else {
            out.push_back(raw_c);
            has_valid_char = true;
        }
    }

    if (!has_valid_char || out.empty()) {
        out.assign(L"capusy");
    }
    return out;
}

/// Pure path builder taking explicit local date/time & sequence number (for deterministic testing).
[[nodiscard]] inline std::filesystem::path make_capture_path_for_time(const std::filesystem::path& dir, std::wstring_view ext,
                                                                      const CaptureDateTime& dt, uint64_t seq, bool split_by_month = true,
                                                                      std::wstring_view prefix = {}) {
    const FixedWString<64> clean_prefix = sanitize_capture_prefix(prefix);
    FixedWString<160> name;
    name.append(clean_prefix.view());
    name.push_back(L'_');
    const auto push2 = [&](uint16_t v) noexcept {
        name.push_back(static_cast<wchar_t>(L'0' + ((v / 10) % 10)));
        name.push_back(static_cast<wchar_t>(L'0' + (v % 10)));
    };
    const auto push3 = [&](uint16_t v) noexcept {
        name.push_back(static_cast<wchar_t>(L'0' + ((v / 100) % 10)));
        name.push_back(static_cast<wchar_t>(L'0' + ((v / 10) % 10)));
        name.push_back(static_cast<wchar_t>(L'0' + (v % 10)));
    };
    name.append(to_fixed_wstr<8>(dt.year));
    name.push_back(L'-');
    push2(dt.month);
    name.push_back(L'-');
    push2(dt.day);
    name.push_back(L'_');
    push2(dt.hour);
    name.push_back(L'-');
    push2(dt.minute);
    name.push_back(L'-');
    push2(dt.second);
    name.push_back(L'_');
    push3(dt.millisecond);
    name.push_back(L'_');
    name.append(to_fixed_wstr<16>(seq));
    name.append(ext);

    if (split_by_month) {
        const FixedWString<8> ym = format_year_month(dt.year, dt.month);
        return dir / std::wstring_view{ym} / std::wstring_view{name};
    }
    return dir / std::wstring_view{name};
}

/// Returns true when both process names are non-empty and match (ASCII case-insensitive).
[[nodiscard]] inline bool same_process_name(std::string_view a, std::string_view b) noexcept {
    if (a.empty() || a.size() != b.size()) return false;
    const auto ascii_low = [](char c) noexcept -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
    };
    for (size_t i = 0; i < a.size(); ++i) {
        if (ascii_low(a[i]) != ascii_low(b[i])) return false;
    }
    return true;
}

/// Replaces a leading "capusy_" filename prefix on `path` with the sanitized `prefix` (if non-default).
[[nodiscard]] inline std::filesystem::path apply_capture_prefix(const std::filesystem::path& path, std::wstring_view prefix) {
    const FixedWString<64> clean = sanitize_capture_prefix(prefix);
    if (clean.view() == L"capusy") return path;
    const std::wstring fname = path.filename().wstring();
    constexpr std::wstring_view kDefaultPrefix = L"capusy_";
    if (!fname.starts_with(kDefaultPrefix)) return path;
    std::wstring renamed;
    renamed.reserve(clean.size() + (fname.size() - (kDefaultPrefix.size() - 1)));
    renamed.append(clean.view());
    renamed.append(std::wstring_view{fname}.substr(kDefaultPrefix.size() - 1));
    return path.parent_path() / renamed;
}

/// Thread-safe handoff state shared between the UI/clipboard IDataObject, the in-memory encoder worker,
/// and the disk writer worker. Unblocks each consumer as early as its prerequisite finishes:
///   - CF_DIB:   immediate (from the immutable in-memory Raster)
///   - PNG:      ready as soon as in-memory encoding finishes (zero disk I/O wait)
///   - CF_HDROP: ready as soon as the disk write finishes (zero SQLite wait)
struct CapturePipelineState {
    std::wstring path;
    bool has_png_format = false;

    void publish_encoded(usylibpp::ByteBuffer bytes, bool ok) {
        std::shared_ptr<const usylibpp::ByteBuffer> next;
        if (ok && !bytes.empty()) {
            next = std::make_shared<const usylibpp::ByteBuffer>(std::move(bytes));
        }
        std::shared_ptr<const usylibpp::ByteBuffer> drop;
        {
            const std::scoped_lock lk{mx_};
            drop = std::move(encoded_bytes_);
            encoded_bytes_ = std::move(next);
            encode_ok_ = encoded_bytes_ != nullptr;
            encode_done_ = true;
            if (!encode_ok_) {
                disk_ok_ = false;
                disk_done_ = true;
            }
        }
        cv_.notify_all();
    }

    void publish_saved(bool ok) {
        std::shared_ptr<const usylibpp::ByteBuffer> drop;
        {
            const std::scoped_lock lk{mx_};
            disk_ok_ = ok;
            disk_done_ = true;
            if (!has_png_format) {
                drop = std::move(encoded_bytes_);
            }
        }
        cv_.notify_all();
    }

    /// Marks a capture that streamed directly to disk (non-PNG formats where clipboard never needs
    /// in-memory encoded bytes) as both encoded and saved in one step.
    void publish_saved_directly(bool ok) noexcept {
        std::shared_ptr<const usylibpp::ByteBuffer> drop;
        {
            const std::scoped_lock lk{mx_};
            drop = std::move(encoded_bytes_);
            encode_ok_ = ok;
            encode_done_ = true;
            disk_ok_ = ok;
            disk_done_ = true;
        }
        cv_.notify_all();
    }

    /// Waits up to `timeout_ms` for in-memory encoding to finish and returns a shared handle to the
    /// immutable encoded bytes (nullptr if encoding failed, timed out, or bytes were trimmed after disk save).
    [[nodiscard]] std::shared_ptr<const usylibpp::ByteBuffer> acquire_encoded(uint32_t timeout_ms = 5000u) const {
        std::unique_lock lk{mx_};
        if (!encode_done_) {
            (void)cv_.wait_for(lk, std::chrono::milliseconds{timeout_ms}, [&] { return encode_done_; });
        }
        if (!encode_done_ || !encode_ok_) return {};
        return encoded_bytes_;
    }

    /// Waits up to `timeout_ms` for in-memory encoding to finish and returns the immutable encoded bytes
    /// (empty span if encoding failed, timed out, or bytes were trimmed after disk save).
    [[nodiscard]] std::span<const uint8_t> wait_encoded(uint32_t timeout_ms = 5000u) const {
        std::unique_lock lk{mx_};
        if (!encode_done_) {
            (void)cv_.wait_for(lk, std::chrono::milliseconds{timeout_ms}, [&] { return encode_done_; });
        }
        if (!encode_done_ || !encode_ok_ || !encoded_bytes_) return {};
        return *encoded_bytes_;
    }

    /// Waits up to `timeout_ms` for the encoded file to finish flushing to disk.
    [[nodiscard]] bool wait_saved(uint32_t timeout_ms = 8000u) const {
        std::unique_lock lk{mx_};
        if (!disk_done_) {
            (void)cv_.wait_for(lk, std::chrono::milliseconds{timeout_ms}, [&] { return disk_done_; });
        }
        return disk_done_ && disk_ok_;
    }

    [[nodiscard]] bool is_encoded() const noexcept {
        const std::scoped_lock lk{mx_};
        return encode_done_;
    }

    [[nodiscard]] bool is_saved() const noexcept {
        const std::scoped_lock lk{mx_};
        return disk_done_;
    }

    [[nodiscard]] bool is_saved_ok() const noexcept {
        const std::scoped_lock lk{mx_};
        return disk_done_ && disk_ok_;
    }

    /// Releases the in-memory encoded bytes once the file has been successfully flushed to disk.
    /// Returns true if the capture is safely on disk, false if still saving or save failed.
    bool trim_encoded_if_saved() noexcept {
        std::shared_ptr<const usylibpp::ByteBuffer> drop;
        {
            const std::scoped_lock lk{mx_};
            if (!disk_done_ || !disk_ok_) return false;
            drop = std::move(encoded_bytes_);
        }
        return true;
    }

private:
    mutable std::mutex mx_;
    mutable std::condition_variable cv_;
    std::shared_ptr<const usylibpp::ByteBuffer> encoded_bytes_;
    bool encode_done_ = false;
    bool encode_ok_ = false;
    bool disk_done_ = false;
    bool disk_ok_ = false;
};

/// Integer pixel rectangle in local `[0, width) x [0, height)` coordinates.
struct CaptureRect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    [[nodiscard]] constexpr bool empty() const noexcept {
        return right <= left || bottom <= top;
    }

    constexpr bool operator==(const CaptureRect&) const noexcept = default;
};

/// Decomposes the uncovered dead-space inside `[0, width) x [0, height)` into non-overlapping
/// axis-aligned rectangles using horizontal band sweeping. Every pixel in `[0, width) x [0, height)`
/// not covered by `covered` belongs to exactly one returned rectangle.
[[nodiscard]] inline std::vector<CaptureRect> compute_dead_space_rects(
    int width, int height, std::span<const CaptureRect> covered) {
    std::vector<CaptureRect> dead;
    if (width <= 0 || height <= 0) return dead;

    std::vector<CaptureRect> clamped;
    clamped.reserve(covered.size());
    for (const CaptureRect& r : covered) {
        const CaptureRect c{
            .left = std::clamp(r.left, 0, width),
            .top = std::clamp(r.top, 0, height),
            .right = std::clamp(r.right, 0, width),
            .bottom = std::clamp(r.bottom, 0, height),
        };
        if (!c.empty()) {
            // Fast path: a single rectangle covers the entire bounding box.
            if (c.left == 0 && c.top == 0 && c.right == width && c.bottom == height) {
                return dead;
            }
            clamped.push_back(c);
        }
    }

    if (clamped.empty()) {
        dead.push_back(CaptureRect{.left = 0, .top = 0, .right = width, .bottom = height});
        return dead;
    }

    std::vector<int> ys;
    ys.reserve((clamped.size() * 2u) + 2u);
    ys.push_back(0);
    ys.push_back(height);
    for (const CaptureRect& c : clamped) {
        ys.push_back(c.top);
        ys.push_back(c.bottom);
    }
    std::ranges::sort(ys);
    const auto [u_first, u_last] = std::ranges::unique(ys);
    ys.erase(u_first, u_last);

    std::vector<std::pair<int, int>> spans;
    spans.reserve(clamped.size());

    for (size_t yi = 0; yi + 1u < ys.size(); ++yi) {
        const int y0 = ys[yi];
        const int y1 = ys[yi + 1u];
        if (y1 <= y0) continue;

        spans.clear();
        for (const CaptureRect& c : clamped) {
            if (c.top <= y0 && c.bottom >= y1) {
                spans.emplace_back(c.left, c.right);
            }
        }
        if (spans.empty()) {
            dead.push_back(CaptureRect{.left = 0, .top = y0, .right = width, .bottom = y1});
            continue;
        }
        std::ranges::sort(spans);
        int cur_x = 0;
        for (const auto& [rx0, rx1] : spans) {
            if (rx0 > cur_x) {
                dead.push_back(CaptureRect{.left = cur_x, .top = y0, .right = rx0, .bottom = y1});
            }
            cur_x = std::max(rx1, cur_x);
        }
        if (cur_x < width) {
            dead.push_back(CaptureRect{.left = cur_x, .top = y0, .right = width, .bottom = y1});
        }
    }
    return dead;
}

/// Fills only the dead-space rectangles inside a 32bpp BGRA image (`width x height`) with opaque black (`0xFF000000`).
inline void fill_dead_space_opaque_black(uint8_t* pixels, int width, int height,
                                         std::span<const CaptureRect> covered) {
    if (!pixels || width <= 0 || height <= 0) return;
    const std::vector<CaptureRect> dead = compute_dead_space_rects(width, height, covered);
    if (dead.empty()) return;

    auto* px32 = reinterpret_cast<uint32_t*>(pixels);
    const auto w_stride = static_cast<size_t>(width);
    for (const CaptureRect& r : dead) {
        if (r.left == 0 && r.right == width) {
            const size_t start = static_cast<size_t>(r.top) * w_stride;
            const size_t count = static_cast<size_t>(r.bottom - r.top) * w_stride;
            std::fill(px32 + start, px32 + start + count, 0xFF000000u);
        } else {
            const auto span_w = static_cast<size_t>(r.right - r.left);
            for (int y = r.top; y < r.bottom; ++y) {
                uint32_t* row = px32 + (static_cast<size_t>(y) * w_stride) + static_cast<size_t>(r.left);
                std::fill(row, row + span_w, 0xFF000000u);
            }
        }
    }
}

#ifdef CAPUSY_X86_SIMD
namespace detail {

[[nodiscard]] inline bool cpu_supports_ssse3() noexcept {
    static const bool supported = [] noexcept -> bool {
#ifdef _MSC_VER
        std::array<int, 4> regs{};
        __cpuid(regs.data(), 1);
        return (static_cast<unsigned int>(regs[2]) & (1u << 9u)) != 0u;
#else
        unsigned int eax = 0;
        unsigned int ebx = 0;
        unsigned int ecx = 0;
        unsigned int edx = 0;
        if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0) return false;
        return (ecx & (1u << 9u)) != 0u;
#endif
    }();
    return supported;
}

#if defined(__clang__) || defined(__GNUC__)
__attribute__((target("ssse3")))
#endif
inline uint32_t convert_bgra_row_to_bgr24_ssse3(const uint8_t* src_bgra, uint8_t* dst_bgr,
                                                uint32_t width) noexcept {
    const __m128i shuf = _mm_setr_epi8(
        0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    uint32_t x = 0;
    for (; x + 16u <= width; x += 16u) {
        const uint8_t* s = src_bgra + (static_cast<size_t>(x) * 4u);
        uint8_t* d = dst_bgr + (static_cast<size_t>(x) * 3u);
        const __m128i p0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s)), shuf);
        const __m128i p1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 16)), shuf);
        const __m128i p2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 32)), shuf);
        const __m128i p3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 48)), shuf);

        const __m128i out0 = _mm_or_si128(p0, _mm_slli_si128(p1, 12));
        const __m128i out1 = _mm_or_si128(_mm_srli_si128(p1, 4), _mm_slli_si128(p2, 8));
        const __m128i out2 = _mm_or_si128(_mm_srli_si128(p2, 8), _mm_slli_si128(p3, 4));

        _mm_storeu_si128(reinterpret_cast<__m128i*>(d), out0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 16), out1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 32), out2);
    }
    return x;
}

} // namespace detail
#endif

/// Copies one scanline of `width` 32bpp BGRA pixels from `src_bgra` to `dst_bgra`, forcing every
/// pixel's alpha channel to `0xFF` (opaque). Uses SSE2 (`_mm_or_si128`, 4 pixels/iter, unrolled 4x)
/// when available, with a `__restrict` scalar fallback for tails.
inline void copy_bgra_opaque_row(const uint8_t* __restrict src_bgra,
                                 uint8_t* __restrict dst_bgra,
                                 uint32_t width) noexcept {
    if (!src_bgra || !dst_bgra || width == 0u) return;
    uint32_t x = 0;
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
    for (; x + 16u <= width; x += 16u) {
        const uint8_t* s = src_bgra + (static_cast<size_t>(x) * 4u);
        uint8_t* d = dst_bgra + (static_cast<size_t>(x) * 4u);
        const __m128i p0 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s)), alpha_mask);
        const __m128i p1 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 16)), alpha_mask);
        const __m128i p2 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 32)), alpha_mask);
        const __m128i p3 = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 48)), alpha_mask);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d), p0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 16), p1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 32), p2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 48), p3);
    }
    for (; x + 4u <= width; x += 4u) {
        const uint8_t* s = src_bgra + (static_cast<size_t>(x) * 4u);
        uint8_t* d = dst_bgra + (static_cast<size_t>(x) * 4u);
        const __m128i p = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s)), alpha_mask);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d), p);
    }
#endif
    const auto* __restrict s32 = reinterpret_cast<const uint32_t*>(src_bgra);
    auto* __restrict d32 = reinterpret_cast<uint32_t*>(dst_bgra);
    for (; x < width; ++x) {
        d32[x] = s32[x] | 0xFF000000u;
    }
}

/// Converts one scanline of 32bpp BGRA pixels to 24bpp BGR, zeroing any trailing row-stride padding bytes.
/// Uses SSSE3 `pshufb` (16 pixels -> 48 bytes per iteration) when available, with scalar fallback for tails.
inline void convert_bgra_row_to_bgr24(const uint8_t* src_bgra, uint8_t* dst_bgr,
                                      uint32_t width, uint32_t dst_stride) noexcept {
    uint32_t x = 0;
#ifdef CAPUSY_X86_SIMD
    if (width >= 16u && detail::cpu_supports_ssse3()) {
        x = detail::convert_bgra_row_to_bgr24_ssse3(src_bgra, dst_bgr, width);
    }
#endif
    for (; x + 4u <= width; x += 4u) {
        const uint8_t* s = src_bgra + (static_cast<size_t>(x) * 4u);
        uint8_t* d = dst_bgr + (static_cast<size_t>(x) * 3u);
        d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
        d[3] = s[4]; d[4] = s[5]; d[5] = s[6];
        d[6] = s[8]; d[7] = s[9]; d[8] = s[10];
        d[9] = s[12]; d[10] = s[13]; d[11] = s[14];
    }
    for (; x < width; ++x) {
        const uint8_t* s = src_bgra + (static_cast<size_t>(x) * 4u);
        uint8_t* d = dst_bgr + (static_cast<size_t>(x) * 3u);
        d[0] = s[0];
        d[1] = s[1];
        d[2] = s[2];
    }
    const uint32_t used = width * 3u;
    for (uint32_t p = used; p < dst_stride; ++p) {
        dst_bgr[p] = 0u;
    }
}

struct RasterDimensions {
    uint32_t w = 0;
    uint32_t h = 0;
};

/// Picks the smallest valid candidate raster whose dimensions are at least `target_w × target_h`
/// (falling back to index 0 when no smaller candidate is large enough), so generating smaller
/// thumbnails reuses an already-downsampled tier instead of re-reading a full 4K+ capture.
[[nodiscard]] inline size_t select_best_downsample_source_index(
    std::span<const RasterDimensions> candidates, uint32_t target_w, uint32_t target_h) noexcept {
    size_t best = 0;
    uint64_t best_area = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        if (c.w == 0u || c.h == 0u) continue;
        if (c.w >= target_w && c.h >= target_h) {
            const uint64_t area = static_cast<uint64_t>(c.w) * static_cast<uint64_t>(c.h);
            if (area < best_area) {
                best_area = area;
                best = i;
            }
        }
    }
    return best;
}

/// Nearest-neighbor downsamples a tightly-packed 32bpp BGRA image (`src_w × src_h`) into `dst_bgra`
/// (`dst_w × dst_h`) using 32.32 fixed-point horizontal stepping to avoid per-pixel integer division.
inline void downsample_bgra_nearest(const uint8_t* __restrict src_bgra, uint32_t src_w, uint32_t src_h,
                                    uint8_t* __restrict dst_bgra, uint32_t dst_w, uint32_t dst_h) noexcept {
    if (!src_bgra || !dst_bgra || src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) return;
    const uint64_t step_x = (static_cast<uint64_t>(src_w) << 32u) / dst_w;
    for (uint32_t yy = 0; yy < dst_h; ++yy) {
        const auto sy = static_cast<uint32_t>((static_cast<uint64_t>(yy) * src_h) / dst_h);
        const auto* __restrict srow =
            reinterpret_cast<const uint32_t*>(src_bgra + (static_cast<size_t>(sy) * src_w * 4u));
        auto* __restrict drow =
            reinterpret_cast<uint32_t*>(dst_bgra + (static_cast<size_t>(yy) * dst_w * 4u));
        uint64_t sx_fp = 0;
        for (uint32_t xx = 0; xx < dst_w; ++xx) {
            drow[xx] = srow[static_cast<size_t>(sx_fp >> 32u)];
            sx_fp += step_x;
        }
    }
}

} // namespace capusy
