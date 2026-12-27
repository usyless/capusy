#pragma once

#include "common.hpp"
#include "settings.hpp"
#include "ui/thumbs.hpp"
#include "wgc_capture.hpp"

#include <dwmapi.h>
#include <propidl.h>
#include <shellscalingapi.h>
#include <wincodec.h>
#include <wil/com.h>
#include <wil/resource.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace capusy {

struct MonitorInfo {
    HMONITOR hmon = nullptr;
    RECT rect{}; // physical virtual-screen pixels
    RECT work{};
    UINT dpi = 96;
    bool primary = false;
};

struct VirtualCapture {
    RECT bounds{}; // SM_XVIRTUALSCREEN..SM_CXVIRTUALSCREEN
    std::vector<MonitorInfo> monitors;
    ui::Raster raster; // 32bpp BGRA opaque, non-monitor blanks filled solid black (0,0,0,255)
};

struct VirtualGpuMonitor {
    MonitorInfo info{};
    wil::com_ptr<ID3D11Texture2D> texture; // GPU-only B8G8R8A8_UNORM on shared D3D11 device
};

struct VirtualGpuCapture {
    RECT bounds{}; // SM_XVIRTUALSCREEN..SM_CXVIRTUALSCREEN
    std::vector<VirtualGpuMonitor> monitors;
};

/// Pure snap candidate rectangle (in virtual-screen physical pixels).
struct SnapWindow {
    HWND hwnd = nullptr;        // top-level window handle for lazy WindowInfo lookup on confirm
    RECT outer{};               // DWM extended frame bounds (visual window border)
    RECT client{};              // inner client area (may equal outer)
    std::vector<RECT> children; // visible child control rects inside this window
    int z_order = 0;            // 0 = frontmost
};

struct SnapTargets {
    std::vector<RECT> monitors;
    std::vector<RECT> work_areas;
    std::vector<SnapWindow> windows; // ordered front-to-back (z_order ascending)
    std::vector<LONG> x_guides;      // sorted unique vertical guide positions
    std::vector<LONG> y_guides;      // sorted unique horizontal guide positions
};

[[nodiscard]] inline bool rect_contains_pt(const RECT& r, POINT pt) noexcept {
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
}

[[nodiscard]] inline bool rect_valid(const RECT& r) noexcept {
    return r.right > r.left && r.bottom > r.top;
}

[[nodiscard]] inline RECT rect_intersect(const RECT& a, const RECT& b) noexcept {
    RECT r{
        .left = std::max(a.left, b.left),
        .top = std::max(a.top, b.top),
        .right = std::min(a.right, b.right),
        .bottom = std::min(a.bottom, b.bottom),
    };
    if (r.right <= r.left || r.bottom <= r.top) return {};
    return r;
}

[[nodiscard]] inline int64_t rect_area(const RECT& r) noexcept {
    if (!rect_valid(r)) return 0;
    return static_cast<int64_t>(r.right - r.left) * static_cast<int64_t>(r.bottom - r.top);
}

/// Builds sorted unique X/Y magnetic snap guides from all collected windows and monitors.
inline void rebuild_snap_guides(SnapTargets& targets) {
    targets.x_guides.clear();
    targets.y_guides.clear();
    const auto add_rect = [&](const RECT& r) {
        if (!rect_valid(r)) return;
        targets.x_guides.push_back(r.left);
        targets.x_guides.push_back(r.right);
        targets.y_guides.push_back(r.top);
        targets.y_guides.push_back(r.bottom);
    };
    for (const RECT& m : targets.monitors) add_rect(m);
    for (const RECT& w : targets.work_areas) add_rect(w);
    // Top 20 frontmost windows provide crisp magnetic snap edges without cluttering every pixel.
    const size_t lim = std::min<size_t>(targets.windows.size(), 20u);
    for (size_t i = 0; i < lim; ++i) {
        add_rect(targets.windows[i].outer);
        add_rect(targets.windows[i].client);
        for (const RECT& c : targets.windows[i].children) add_rect(c);
    }
    std::ranges::sort(targets.x_guides);
    auto [ux_first, ux_last] = std::ranges::unique(targets.x_guides);
    targets.x_guides.erase(ux_first, ux_last);
    std::ranges::sort(targets.y_guides);
    auto [uy_first, uy_last] = std::ranges::unique(targets.y_guides);
    targets.y_guides.erase(uy_first, uy_last);
}

/// Returns the best hover-snap rectangle under `pt`, respecting Z-order occlusion.
/// Prefers the smallest visible child element inside the frontmost window under `pt`,
/// then its client area (if cursor is clearly inside), then the window's extended frame,
/// falling back to monitor work area / full monitor.
[[nodiscard]] inline std::optional<RECT> hit_snap_rect(const SnapTargets& targets, POINT pt) noexcept {
    for (const SnapWindow& win : targets.windows) {
        if (!rect_contains_pt(win.outer, pt)) continue;

        // Check smallest child control under cursor inside this frontmost window.
        std::optional<RECT> best_child;
        int64_t best_area = rect_area(win.outer);
        for (const RECT& c : win.children) {
            if (!rect_contains_pt(c, pt)) continue;
            const int64_t a = rect_area(c);
            if (a > 0 && a < best_area) {
                best_area = a;
                best_child = c;
            }
        }
        if (best_child) return best_child;

        // If the window has a distinct client area and cursor is well inside it (away from border/titlebar), offer outer or client:
        // Offer outer when near window border/titlebar, or if client == outer.
        if (rect_valid(win.client) && rect_contains_pt(win.client, pt) &&
            (win.client.top - win.outer.top >= 12) &&
            pt.x >= win.client.left + 8 && pt.x < win.client.right - 8 &&
            pt.y >= win.client.top + 8 && pt.y < win.client.bottom - 8) {
            // Only pick client if noticeably smaller than outer; otherwise outer is usually preferred.
            const int64_t ca = rect_area(win.client);
            const int64_t oa = rect_area(win.outer);
            if (ca > 0 && ca < (oa * 92) / 100) return win.client;
        }
        return win.outer;
    }

    for (const RECT& w : targets.work_areas) {
        if (rect_contains_pt(w, pt)) return w;
    }
    for (const RECT& m : targets.monitors) {
        if (rect_contains_pt(m, pt)) return m;
    }
    return std::nullopt;
}

/// Magnetically snaps `val` to the nearest guide within `threshold` pixels.
[[nodiscard]] inline LONG snap_coordinate(LONG val, std::span<const LONG> sorted_guides, LONG threshold, std::optional<LONG>& snapped_guide) noexcept {
    snapped_guide.reset();
    if (sorted_guides.empty() || threshold <= 0) return val;
    const auto it = std::ranges::lower_bound(sorted_guides, val);
    LONG best = val;
    LONG best_dist = threshold + 1;
    if (it != sorted_guides.end()) {
        const LONG d = std::abs(*it - val);
        if (d < best_dist) { best_dist = d; best = *it; }
    }
    if (it != sorted_guides.begin()) {
        const auto prev = std::prev(it);
        const LONG d = std::abs(*prev - val);
        if (d < best_dist) { best_dist = d; best = *prev; }
    }
    if (best_dist <= threshold) {
        snapped_guide = best;
        return best;
    }
    return val;
}

inline std::vector<MonitorInfo> enumerate_monitors() {
    std::vector<MonitorInfo> out;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* list = reinterpret_cast<std::vector<MonitorInfo>*>(lp);
        MONITORINFO mi{.cbSize = sizeof(mi)};
        if (GetMonitorInfoW(hmon, &mi)) {
            UINT dx = 96;
            UINT dy = 96;
            if (FAILED(GetDpiForMonitor(hmon, MDT_EFFECTIVE_DPI, &dx, &dy)) || dx == 0) dx = 96;
            list->push_back(MonitorInfo{
                .hmon = hmon,
                .rect = mi.rcMonitor,
                .work = mi.rcWork,
                .dpi = dx,
                .primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0,
            });
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&out));
    return out;
}

/// Snapshots all visible top-level windows (front-to-back Z-order), client areas, child controls,
/// and monitor rects BEFORE showing the region overlay. Fast (< 3 ms).
inline SnapTargets enumerate_snap_targets(const std::vector<MonitorInfo>& monitors) {
    SnapTargets targets;
    RECT vbounds{};
    vbounds.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    vbounds.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    vbounds.right = vbounds.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    vbounds.bottom = vbounds.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);

    for (const MonitorInfo& m : monitors) {
        targets.monitors.push_back(m.rect);
        targets.work_areas.push_back(m.work);
    }

    struct EnumCtx {
        SnapTargets* targets;
        DWORD self_pid;
        RECT vbounds;
        int z;
    };
    EnumCtx ctx{.targets = &targets, .self_pid = GetCurrentProcessId(), .vbounds = vbounds, .z = 0};

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lp);
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

        std::array<wchar_t, 64> cls{};
        const int clen = GetClassNameW(hwnd, cls.data(), static_cast<int>(cls.size()));
        const std::wstring_view sv = clen > 0 ? std::wstring_view{cls.data(), static_cast<size_t>(clen)} : std::wstring_view{};

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == c->self_pid && !is_capusy_user_window_class(sv)) return TRUE;

        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
            return TRUE;
        }

        // Skip desktop wallpaper / invisible shell hosts
        if (sv == L"Progman" || sv == L"WorkerW" || sv == L"Windows.UI.Core.CoreWindow" ||
            sv == L"ApplicationManager_ImmersiveShellWindow" || sv == L"EdgeUiInputTopWndClass") {
            return TRUE;
        }

        RECT outer{};
        if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &outer, sizeof(outer)))) {
            if (!GetWindowRect(hwnd, &outer)) return TRUE;
        }
        outer = rect_intersect(outer, c->vbounds);
        if ((outer.right - outer.left) < 12 || (outer.bottom - outer.top) < 12) return TRUE;

        // Skip layered fully transparent windows
        const auto ex = static_cast<ULONG_PTR>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        if ((ex & WS_EX_LAYERED) != 0u) {
            BYTE alpha = 255;
            DWORD flags = 0;
            if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0) {
                return TRUE;
            }
        }

        SnapWindow sw;
        sw.hwnd = hwnd;
        sw.outer = outer;
        sw.z_order = c->z++;

        RECT cr{};
        if (GetClientRect(hwnd, &cr) && cr.right > cr.left && cr.bottom > cr.top) {
            POINT tl{.x = cr.left, .y = cr.top};
            POINT br{.x = cr.right, .y = cr.bottom};
            ClientToScreen(hwnd, &tl);
            ClientToScreen(hwnd, &br);
            sw.client = rect_intersect(RECT{.left = tl.x, .top = tl.y, .right = br.x, .bottom = br.y}, outer);
        } else {
            sw.client = outer;
        }

        // Collect visible child controls for the top 12 foreground windows to keep enumeration < 2ms.
        if (sw.z_order < 12) {
            struct ChildCtx {
                SnapWindow* sw;
                RECT clip;
            };
            ChildCtx cctx{.sw = &sw, .clip = outer};
            EnumChildWindows(hwnd, [](HWND ch, LPARAM clp) -> BOOL {
                const auto* cc = reinterpret_cast<const ChildCtx*>(clp);
                if (cc->sw->children.size() >= 48u) return FALSE;
                if (!IsWindowVisible(ch)) return TRUE;
                RECT r{};
                if (!GetWindowRect(ch, &r)) return TRUE;
                r = rect_intersect(r, cc->clip);
                const LONG w = r.right - r.left;
                const LONG h = r.bottom - r.top;
                if (w < 20 || h < 16) return TRUE;
                if (r.left == cc->clip.left && r.top == cc->clip.top && r.right == cc->clip.right && r.bottom == cc->clip.bottom) return TRUE;
                cc->sw->children.push_back(r);
                return TRUE;
            }, reinterpret_cast<LPARAM>(&cctx));
        }

        c->targets->windows.push_back(std::move(sw));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    rebuild_snap_guides(targets);
    return targets;
}

/// Captures the entire virtual screen across ALL monitors in parallel via Windows.Graphics.Capture
/// (borderless on Windows 11, native DWM cursor composition & HDR-to-SDR tone mapping).
/// Any dead space / blank gaps outside monitors are guaranteed filled with solid opaque black (0, 0, 0, 255).
/// Passing an existing multithread-protected `shared_d3d` avoids creating a temporary D3D11 device.
inline std::optional<VirtualCapture> capture_virtual_screen(bool include_cursor = false,
                                                            ID3D11Device* shared_d3d = nullptr,
                                                            WgcStagingCache* staging_cache = nullptr,
                                                            ui::ByteBufferPool* buffer_pool = nullptr) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return std::nullopt;

    auto monitors = enumerate_monitors();
    if (monitors.empty()) return std::nullopt;

    std::vector<WgcMonitorRect> wgc_mons;
    wgc_mons.reserve(monitors.size());
    for (const MonitorInfo& m : monitors) {
        if (m.hmon) {
            wgc_mons.push_back(WgcMonitorRect{.hmon = m.hmon, .rect = m.rect});
        }
    }
    if (wgc_mons.empty()) return std::nullopt;

    const RECT bounds{.left = vx, .top = vy, .right = vx + vw, .bottom = vy + vh};
    auto raster = wgc_capture_monitors_to_raster(wgc_mons, bounds, include_cursor, shared_d3d, staging_cache, buffer_pool);
    if (!raster) return std::nullopt;

    VirtualCapture out;
    out.bounds = bounds;
    out.monitors = std::move(monitors);
    out.raster = std::move(*raster);
    return out;
}

/// Captures all monitors directly into GPU-only `ID3D11Texture2D` surfaces on `shared_d3d`
/// without any CPU readback or dead-space allocation (for `RegionOverlay` freezeframes).
inline std::optional<VirtualGpuCapture> capture_virtual_screen_gpu(bool include_cursor,
                                                                   ID3D11Device* shared_d3d,
                                                                   WgcStagingCache* staging_cache = nullptr) {
    if (!shared_d3d) return std::nullopt;
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return std::nullopt;

    const auto monitors = enumerate_monitors();
    if (monitors.empty()) return std::nullopt;

    std::vector<WgcMonitorRect> wgc_mons;
    wgc_mons.reserve(monitors.size());
    for (const MonitorInfo& m : monitors) {
        if (m.hmon && m.rect.right > m.rect.left && m.rect.bottom > m.rect.top) {
            wgc_mons.push_back(WgcMonitorRect{.hmon = m.hmon, .rect = m.rect});
        }
    }
    if (wgc_mons.empty()) return std::nullopt;

    auto frames = wgc_capture_monitors_to_gpu(wgc_mons, include_cursor, shared_d3d, staging_cache);
    if (!frames || frames->empty()) return std::nullopt;

    VirtualGpuCapture out;
    out.bounds = RECT{.left = vx, .top = vy, .right = vx + vw, .bottom = vy + vh};
    out.monitors.reserve(frames->size());
    for (auto& f : *frames) {
        for (const MonitorInfo& mi : monitors) {
            if (mi.hmon == f.hmon) {
                out.monitors.push_back(VirtualGpuMonitor{.info = mi, .texture = std::move(f.texture)});
                break;
            }
        }
    }
    if (out.monitors.empty()) return std::nullopt;
    return out;
}

/// Crops a sub-rectangle `crop_rect` (in virtual-screen coordinates) out of `cap`.
/// Areas outside `cap.bounds` are filled with opaque black; every pixel is written once.
inline std::optional<ui::Raster> crop_virtual_capture(const VirtualCapture& cap, RECT crop_rect,
                                                      ui::ByteBufferPool* buffer_pool = nullptr) {
    const int cw = crop_rect.right - crop_rect.left;
    const int ch = crop_rect.bottom - crop_rect.top;
    if (cw <= 0 || ch <= 0 || cap.raster.pixels.empty()) return std::nullopt;

    ui::Raster out;
    out.w = static_cast<UINT>(cw);
    out.h = static_cast<UINT>(ch);
    const size_t pixel_count = static_cast<size_t>(cw) * static_cast<size_t>(ch);
    const size_t total_bytes = pixel_count * 4u;
    out.pixels = buffer_pool ? buffer_pool->acquire(total_bytes) : ui::ByteBuffer(total_bytes);

    const RECT isect = rect_intersect(crop_rect, cap.bounds);
    const bool fully_covered = rect_valid(isect) &&
                               isect.left == crop_rect.left && isect.top == crop_rect.top &&
                               isect.right == crop_rect.right && isect.bottom == crop_rect.bottom;
    if (!rect_valid(isect)) {
        fill_dead_space_opaque_black(out.pixels.data(), cw, ch, {});
        return out;
    }

    const int copy_w = isect.right - isect.left;
    const int copy_h = isect.bottom - isect.top;
    const int src_x0 = isect.left - cap.bounds.left;
    const int src_y0 = isect.top - cap.bounds.top;
    const int dst_x0 = isect.left - crop_rect.left;
    const int dst_y0 = isect.top - crop_rect.top;

    const size_t src_stride = static_cast<size_t>(cap.raster.w) * 4u;
    const size_t dst_stride = static_cast<size_t>(out.w) * 4u;
    const size_t row_bytes = static_cast<size_t>(copy_w) * 4u;
    if (fully_covered && src_stride == dst_stride && src_x0 == 0 && dst_x0 == 0) {
        const uint8_t* src = cap.raster.pixels.data() + (static_cast<size_t>(src_y0) * src_stride);
        std::memcpy(out.pixels.data(), src, row_bytes * static_cast<size_t>(copy_h));
    } else {
        for (int y = 0; y < copy_h; ++y) {
            const uint8_t* src = cap.raster.pixels.data() + (static_cast<size_t>(src_y0 + y) * src_stride) + (static_cast<size_t>(src_x0) * 4u);
            uint8_t* dst = out.pixels.data() + (static_cast<size_t>(dst_y0 + y) * dst_stride) + (static_cast<size_t>(dst_x0) * 4u);
            std::memcpy(dst, src, row_bytes);
        }
        if (!fully_covered) {
            const std::array<CaptureRect, 1> covered{{
                CaptureRect{.left = dst_x0, .top = dst_y0, .right = dst_x0 + copy_w, .bottom = dst_y0 + copy_h},
            },};
            fill_dead_space_opaque_black(out.pixels.data(), cw, ch, covered);
        }
    }
    return out;
}

/// Resolves the most relevant window title & process name for a captured region `r`.
/// Prefers the frontmost visible window containing the region's center, then largest overlap, falling back to `fallback`.
/// Queries `WindowInfo` lazily for the winning `HWND` only.
[[nodiscard]] inline WindowInfo window_info_for_rect(const SnapTargets& targets, RECT r, const WindowInfo& fallback = {}) {
    if (rect_valid(r)) {
        const POINT center{.x = (r.left + r.right) / 2, .y = (r.top + r.bottom) / 2};
        for (const SnapWindow& win : targets.windows) {
            if (!win.hwnd || !rect_contains_pt(win.outer, center)) continue;
            WindowInfo info = query_window_info(win.hwnd);
            if (!info.title.empty() || !info.process_name.empty()) {
                return info;
            }
        }
        int64_t best_area = 0;
        HWND best_hwnd = nullptr;
        for (const SnapWindow& win : targets.windows) {
            if (!win.hwnd) continue;
            const int64_t a = rect_area(rect_intersect(win.outer, r));
            if (a > best_area) {
                best_area = a;
                best_hwnd = win.hwnd;
            }
        }
        if (best_hwnd) {
            WindowInfo info = query_window_info(best_hwnd);
            if (!info.title.empty() || !info.process_name.empty()) {
                return info;
            }
            std::vector<std::pair<int64_t, HWND>> others;
            for (const SnapWindow& win : targets.windows) {
                if (!win.hwnd || win.hwnd == best_hwnd) continue;
                const int64_t a = rect_area(rect_intersect(win.outer, r));
                if (a > 0) others.emplace_back(a, win.hwnd);
            }
            std::ranges::sort(others, [](const auto& a, const auto& b) noexcept { return a.first > b.first; });
            for (const auto& [area, hwnd] : others) {
                (void)area;
                WindowInfo alt = query_window_info(hwnd);
                if (!alt.title.empty() || !alt.process_name.empty()) {
                    return alt;
                }
            }
        }
    }
    return fallback;
}

/// Generates a unique timestamped filename in `dir` (optionally nested in `YYYY-MM`) with an atomic sequence suffix
/// so unlimited rapid-fire screenshots never collide.
inline fs::path make_capture_path(const fs::path& dir, std::wstring_view ext, bool split_by_month = true,
                                  std::wstring_view prefix = {}) {
    static std::atomic<uint64_t> seq{0};
    const uint64_t n = ++seq;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const CaptureDateTime dt{
        .year = st.wYear,
        .month = st.wMonth,
        .day = st.wDay,
        .hour = st.wHour,
        .minute = st.wMinute,
        .second = st.wSecond,
        .millisecond = st.wMilliseconds,
    };
    return make_capture_path_for_time(dir, ext, dt, n, split_by_month, prefix);
}

namespace detail {

/// Zero-copy COM `IStream` backed directly by a non-zero-initializing `ui::ByteBuffer`
/// (optionally acquired from a `ui::ByteBufferPool`) so WIC encodes straight into pooled memory
/// without intermediate `HGLOBAL` copies, redundant zero-init, or pinned slack capacity.
class ByteBufferStream final : public IStream {
public:
    static constexpr size_t MAX_BYTES = 512ull << 20u;

    explicit ByteBufferStream(size_t initial_reserve = 0, ui::ByteBufferPool* pool = nullptr) {
        if (initial_reserve > 0 && initial_reserve <= MAX_BYTES) {
            if (pool) {
                buf_ = pool->acquire(initial_reserve);
                buf_.clear();
            } else {
                buf_.reserve(initial_reserve);
            }
        }
    }
    ByteBufferStream(const ByteBufferStream&) = delete;
    ByteBufferStream& operator=(const ByteBufferStream&) = delete;
    ByteBufferStream(ByteBufferStream&&) = delete;
    ByteBufferStream& operator=(ByteBufferStream&&) = delete;

    [[nodiscard]] bool is_pooled() const noexcept {
        return buf_.is_pooled();
    }

    [[nodiscard]] ui::ByteBuffer take_bytes(bool compact_slack = true) {
        pos_ = 0;
        if (compact_slack && !buf_.empty() && buf_.capacity() > buf_.size()) {
            const size_t slack = buf_.capacity() - buf_.size();
            if (slack > (256ull << 10u) && slack > (buf_.size() / 8u)) {
                // Shrink to exact size and release the oversized scratch buffer immediately.
                buf_.shrink_to_fit();
            }
        }
        return std::move(buf_);
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ISequentialStream) || riid == __uuidof(IStream)) {
            *ppv = static_cast<IStream*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() noexcept override {
        return ++ref_count_;
    }

    IFACEMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG n = --ref_count_;
        if (n == 0u) delete this;
        return n;
    }

    IFACEMETHODIMP Read(void* pv, ULONG cb, ULONG* pcbRead) noexcept override {
        if (pcbRead) *pcbRead = 0;
        if (!pv && cb > 0) return STG_E_INVALIDPOINTER;
        if (cb == 0 || pos_ >= buf_.size()) return (cb == 0) ? S_OK : S_FALSE;
        const size_t avail = buf_.size() - pos_;
        const size_t n = std::min<size_t>(cb, avail);
        std::memcpy(pv, buf_.data() + pos_, n);
        pos_ += n;
        if (pcbRead) *pcbRead = static_cast<ULONG>(n);
        return (n == cb) ? S_OK : S_FALSE;
    }

    IFACEMETHODIMP Write(const void* pv, ULONG cb, ULONG* pcbWritten) noexcept override {
        if (pcbWritten) *pcbWritten = 0;
        if (!pv && cb > 0) return STG_E_INVALIDPOINTER;
        if (cb == 0) return S_OK;
        if (cb > MAX_BYTES || pos_ > MAX_BYTES - cb) return STG_E_MEDIUMFULL;
        const size_t end_pos = pos_ + cb;
        const auto* src = static_cast<const uint8_t*>(pv);
        try {
            if (end_pos > buf_.capacity()) {
                // Detach from any pool before growing so discarded intermediate growth buffers
                // never pollute pool slots meant for full-sized allocations.
                buf_.detach_pool();
                const size_t grow_step = std::max<size_t>(buf_.capacity(), 128ull << 10u);
                const size_t grown = (buf_.capacity() > MAX_BYTES - grow_step)
                    ? MAX_BYTES
                    : std::min<size_t>(MAX_BYTES, std::max<size_t>(end_pos, buf_.capacity() + grow_step));
                buf_.reserve(grown);
            }
            if (pos_ > buf_.size()) {
                const size_t old_size = buf_.size();
                buf_.resize(end_pos);
                std::memset(buf_.data() + old_size, 0, pos_ - old_size);
            } else if (end_pos > buf_.size()) {
                buf_.resize(end_pos);
            }
            std::memcpy(buf_.data() + pos_, src, cb);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        pos_ = end_pos;
        if (pcbWritten) *pcbWritten = cb;
        return S_OK;
    }

    IFACEMETHODIMP Seek(LARGE_INTEGER dlibMove, DWORD dwOrigin, ULARGE_INTEGER* plibNewPosition) noexcept override {
        int64_t base = 0;
        switch (dwOrigin) {
            case STREAM_SEEK_SET: base = 0; break;
            case STREAM_SEEK_CUR: base = static_cast<int64_t>(pos_); break;
            case STREAM_SEEK_END: base = static_cast<int64_t>(buf_.size()); break;
            default: return STG_E_INVALIDFUNCTION;
        }
        const int64_t target = base + dlibMove.QuadPart;
        if (target < 0 || std::cmp_greater(target, MAX_BYTES)) return STG_E_INVALIDFUNCTION;
        pos_ = static_cast<size_t>(target);
        if (plibNewPosition) plibNewPosition->QuadPart = static_cast<ULONGLONG>(pos_);
        return S_OK;
    }

    IFACEMETHODIMP SetSize(ULARGE_INTEGER libNewSize) noexcept override {
        if (libNewSize.QuadPart > MAX_BYTES) return STG_E_MEDIUMFULL;
        const auto new_size = static_cast<size_t>(libNewSize.QuadPart);
        try {
            const size_t old_size = buf_.size();
            if (new_size > buf_.capacity()) {
                buf_.detach_pool();
                buf_.reserve(new_size);
            }
            buf_.resize(new_size);
            if (new_size > old_size) {
                std::memset(buf_.data() + old_size, 0, new_size - old_size);
            }
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    IFACEMETHODIMP CopyTo(IStream* /*pstm*/, ULARGE_INTEGER /*cb*/, ULARGE_INTEGER* /*pcbRead*/, ULARGE_INTEGER* /*pcbWritten*/) noexcept override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP Commit(DWORD /*grfCommitFlags*/) noexcept override {
        return S_OK;
    }

    IFACEMETHODIMP Revert() noexcept override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP LockRegion(ULARGE_INTEGER /*libOffset*/, ULARGE_INTEGER /*cb*/, DWORD /*dwLockType*/) noexcept override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP UnlockRegion(ULARGE_INTEGER /*libOffset*/, ULARGE_INTEGER /*cb*/, DWORD /*dwLockType*/) noexcept override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP Stat(STATSTG* pstatstg, DWORD /*grfStatFlag*/) noexcept override {
        if (!pstatstg) return STG_E_INVALIDPOINTER;
        std::memset(pstatstg, 0, sizeof(*pstatstg));
        pstatstg->type = STGTY_STREAM;
        pstatstg->cbSize.QuadPart = static_cast<ULONGLONG>(buf_.size());
        return S_OK;
    }

    IFACEMETHODIMP Clone(IStream** /*ppstm*/) noexcept override {
        return E_NOTIMPL;
    }

private:
    ~ByteBufferStream() = default;

    std::atomic<ULONG> ref_count_{1};
    ui::ByteBuffer buf_;
    size_t pos_ = 0;
};

[[nodiscard]] inline bool encode_raster_to_wic_stream(
    const ui::Raster& raster, IWICImagingFactory* wic, IWICStream* stream,
    ImageFormat format, int quality, ui::ByteBuffer* scratch) {
    if (!wic || !stream) return false;

    GUID container = GUID_ContainerFormatPng;
    switch (format) {
        case ImageFormat::Png: container = GUID_ContainerFormatPng; break;
        case ImageFormat::Jpeg: container = GUID_ContainerFormatJpeg; break;
        case ImageFormat::Bmp: container = GUID_ContainerFormatBmp; break;
        case ImageFormat::Tiff: container = GUID_ContainerFormatTiff; break;
    }

    wil::com_ptr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(container, nullptr, &enc)) || FAILED(enc->Initialize(stream, WICBitmapEncoderNoCache))) {
        return false;
    }

    wil::com_ptr<IWICBitmapFrameEncode> frame;
    wil::com_ptr<IPropertyBag2> props;
    if (FAILED(enc->CreateNewFrame(&frame, &props))) return false;

    if (format == ImageFormat::Png && props) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"FilterOption");
        VARIANT var{};
        VariantInit(&var);
        var.vt = VT_UI1;
        var.bVal = WICPngFilterSub;
        (void)props->Write(1, &opt, &var);
    } else if (format == ImageFormat::Jpeg && props) {
        const float q = std::clamp(static_cast<float>(quality) / 100.0f, 0.1f, 1.0f);
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT var{};
        VariantInit(&var);
        var.vt = VT_R4;
        var.fltVal = q;
        (void)props->Write(1, &opt, &var);

        if (quality >= 90) {
            PROPBAG2 sub{};
            sub.pstrName = const_cast<LPOLESTR>(L"JpegYCrCbSubsampling");
            VARIANT svar{};
            VariantInit(&svar);
            svar.vt = VT_UI1;
            svar.bVal = WICJpegYCrCbSubsampling444;
            (void)props->Write(1, &sub, &svar);
        }
    }

    if (FAILED(frame->Initialize(props.get()))) return false;
    if (FAILED(frame->SetSize(raster.w, raster.h))) return false;

    // All capusy screenshots are 100% opaque, so 24bpp BGR avoids encoding 33% redundant alpha bytes
    // across PNG, JPEG, BMP, and TIFF.
    WICPixelFormatGUID negotiated = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&negotiated))) return false;

    const UINT bgr_stride = ((raster.w * 3u) + 3u) & ~3u;
    const size_t src_stride = static_cast<size_t>(raster.w) * 4u;

    if (negotiated == GUID_WICPixelFormat24bppBGR) {
        // Stream L2-cache-friendly strips (<= 256 KiB, up to 64 rows) through a small reusable scratch buffer.
        constexpr size_t TARGET_STRIP_BYTES = 256ull << 10u;
        const auto max_rows_for_budget = static_cast<UINT>(std::max<size_t>(1u, TARGET_STRIP_BYTES / bgr_stride));
        const UINT strip_rows = std::min<UINT>({raster.h, 64u, max_rows_for_budget});

        ui::ByteBuffer local_scratch;
        ui::ByteBuffer& strip_buf = scratch ? *scratch : local_scratch;
        strip_buf.resize_for_overwrite(static_cast<size_t>(strip_rows) * bgr_stride);

        for (UINT y = 0; y < raster.h; y += strip_rows) {
            const UINT rows = std::min<UINT>(strip_rows, raster.h - y);
            for (UINT r = 0; r < rows; ++r) {
                const uint8_t* src_row = raster.pixels.data() + (static_cast<size_t>(y + r) * src_stride);
                uint8_t* dst_row = strip_buf.data() + (static_cast<size_t>(r) * bgr_stride);
                convert_bgra_row_to_bgr24(src_row, dst_row, raster.w, bgr_stride);
            }
            const UINT strip_bytes = rows * bgr_stride;
            if (FAILED(frame->WritePixels(rows, bgr_stride, strip_bytes, strip_buf.data()))) {
                return false;
            }
        }
    } else if (negotiated == GUID_WICPixelFormat32bppBGRA) {
        const UINT stride32 = raster.w * 4u;
        const UINT buf_size32 = static_cast<UINT>(static_cast<size_t>(stride32) * raster.h);
        if (FAILED(frame->WritePixels(raster.h, stride32, buf_size32, const_cast<BYTE*>(raster.pixels.data())))) {
            return false;
        }
    } else {
        const UINT stride32 = raster.w * 4u;
        const UINT buf_size32 = static_cast<UINT>(static_cast<size_t>(stride32) * raster.h);
        wil::com_ptr<IWICBitmap> src_bmp;
        if (FAILED(wic->CreateBitmapFromMemory(raster.w, raster.h, GUID_WICPixelFormat32bppBGRA, stride32, buf_size32,
                                               const_cast<BYTE*>(raster.pixels.data()), &src_bmp))) {
            return false;
        }
        wil::com_ptr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateFormatConverter(&conv)) ||
            FAILED(conv->Initialize(src_bmp.get(), negotiated, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return false;
        }
        if (FAILED(frame->WriteSource(conv.get(), nullptr))) return false;
    }

    return SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
}

} // namespace detail

/// Encodes an opaque 32bpp BGRA raster into an in-memory `ui::ByteBuffer` via WIC (PNG, JPEG, BMP, TIFF),
/// without touching the filesystem. Streams 24bpp BGR in L2-cache-friendly strips via `WritePixels()`
/// directly into a pooled `ByteBufferStream` (skipping `shrink_to_fit()` when pooled so the buffer
/// stays pooled without an extra allocation/copy, and compacting large slack for unpooled callers).
[[nodiscard]] inline std::optional<ui::ByteBuffer> encode_raster_image(
    const ui::Raster& raster, ImageFormat format = ImageFormat::Png,
    int quality = 90, IWICImagingFactory* shared_wic = nullptr,
    ui::ByteBuffer* scratch = nullptr,
    ui::ByteBufferPool* buffer_pool = nullptr) {
    if (raster.w == 0u || raster.h == 0u ||
        raster.w > ((std::numeric_limits<UINT>::max() - 3u) / 4u) ||
        raster.pixels.size() < static_cast<size_t>(raster.w) * raster.h * 4u) {
        return std::nullopt;
    }
    wil::com_ptr<IWICImagingFactory> owned_wic;
    IWICImagingFactory* wic = shared_wic;
    if (!wic) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&owned_wic)))) {
            return std::nullopt;
        }
        wic = owned_wic.get();
    }

    const UINT bgr_stride = ((raster.w * 3u) + 3u) & ~3u;
    const size_t raw_bgr_bytes = static_cast<size_t>(bgr_stride) * raster.h;
    size_t est_reserve = 0;
    switch (format) {
        case ImageFormat::Bmp: est_reserve = raw_bgr_bytes + 128u; break;
        case ImageFormat::Tiff: est_reserve = raw_bgr_bytes + 4096u; break;
        case ImageFormat::Png: {
            const size_t min_png = std::min<size_t>(raw_bgr_bytes + 4096u, 512ull << 10u);
            est_reserve = std::clamp<size_t>(raw_bgr_bytes / 3u, min_png, 16ull << 20u);
            break;
        }
        case ImageFormat::Jpeg: est_reserve = std::clamp<size_t>(raw_bgr_bytes / 6u, 64ull << 10u, 8ull << 20u); break;
    }
    wil::com_ptr<detail::ByteBufferStream> mem_stream;
    mem_stream.attach(new (std::nothrow) detail::ByteBufferStream(est_reserve, buffer_pool));
    if (!mem_stream) return std::nullopt;

    wil::com_ptr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromIStream(mem_stream.get()))) return std::nullopt;
    if (!detail::encode_raster_to_wic_stream(raster, wic, stream.get(), format, quality, scratch)) {
        return std::nullopt;
    }
    stream.reset();

    ui::ByteBuffer out = mem_stream->take_bytes(!mem_stream->is_pooled());
    if (out.empty()) return std::nullopt;
    return out;
}

/// Writes an already-encoded image byte buffer directly to `path`, creating parent directories as needed.
[[nodiscard]] inline bool write_encoded_image_file(const fs::path& path, std::span<const uint8_t> bytes) {
    if (bytes.empty()) return false;
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    const std::string_view sv{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    return usylibpp::windows::fs::write_file_bytes(path.c_str(), sv);
}

/// Encodes a 32bpp BGRA raster directly to `path` via a WIC file stream (zero full-file RAM buffering
/// for large BMP/TIFF/JPEG outputs), optionally returning the written file size in bytes.
inline bool save_raster_image(const ui::Raster& raster, const fs::path& path, ImageFormat format = ImageFormat::Png,
                              int quality = 90, uint64_t* out_size = nullptr, IWICImagingFactory* shared_wic = nullptr,
                              ui::ByteBuffer* scratch = nullptr) {
    if (raster.w == 0u || raster.h == 0u ||
        raster.w > ((std::numeric_limits<UINT>::max() - 3u) / 4u) ||
        raster.pixels.size() < static_cast<size_t>(raster.w) * raster.h * 4u) {
        return false;
    }
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);

    wil::com_ptr<IWICImagingFactory> owned_wic;
    IWICImagingFactory* wic = shared_wic;
    if (!wic) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&owned_wic)))) {
            return false;
        }
        wic = owned_wic.get();
    }

    wil::com_ptr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) {
        return false;
    }

    const bool ok = detail::encode_raster_to_wic_stream(raster, wic, stream.get(), format, quality, scratch);
    uint64_t written_size = 0;
    if (ok && out_size) {
        STATSTG stg{};
        if (SUCCEEDED(stream->Stat(&stg, STATFLAG_NONAME))) {
            written_size = stg.cbSize.QuadPart;
        }
    }
    stream.reset();

    if (!ok) {
        std::error_code rm_ec;
        fs::remove(path, rm_ec);
        return false;
    }
    if (out_size) {
        if (written_size == 0u) {
            std::error_code sz_ec;
            const auto fsz = fs::file_size(path, sz_ec);
            if (!sz_ec) written_size = static_cast<uint64_t>(fsz);
        }
        *out_size = written_size;
    }
    return true;
}

/// Encodes a 32bpp BGRA raster to PNG via WIC, optionally returning file size in bytes.
inline bool save_raster_png(const ui::Raster& raster, const fs::path& path, uint64_t* out_size = nullptr,
                            IWICImagingFactory* shared_wic = nullptr, ui::ByteBuffer* scratch = nullptr) {
    return save_raster_image(raster, path, ImageFormat::Png, 100, out_size, shared_wic, scratch);
}

} // namespace capusy
