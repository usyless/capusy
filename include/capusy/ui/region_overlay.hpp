#pragma once

#include "canvas.hpp"
#include "direct_manipulation.hpp"
#include "shared.hpp"
#include "widgets.hpp"

#include <capusy/audio_capture.hpp>
#include <capusy/capture.hpp>
#include <capusy/color_logic.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace capusy::ui {

enum class OverlayMode : uint8_t {
    Screenshot = 0,
    RecordRegion = 1,
    ColorPicker = 2,
    RecordMonitor = 3,
};

inline constexpr float HIGHLIGHTER_OPACITY = 0.24f;

enum class DrawTool : uint8_t {
    Select = 0,
    Pen,
    Highlighter,
    Rect,
    Ellipse,
    Line,
    Arrow,
};

/// Vector annotation stored in global virtual-screen physical pixel coordinates.
struct Annotation {
    DrawTool tool = DrawTool::Pen;
    D2D1_COLOR_F color = hex(0xff5c5c);
    float thickness = 4.0f; // physical pixels
    std::vector<D2D1_POINT_2F> points; // freehand points (Pen / Highlighter) or {start, end} (shapes)

    // Cached device-independent geometry in virtual-pixel coordinates for Pen / Highlighter strokes.
    mutable wil::com_ptr<ID2D1PathGeometry> cached_path;
    mutable size_t cached_path_points = 0;
    mutable ID2D1Factory* cached_factory = nullptr;
};

/// Computes the conservative local DIP bounding box of `a` (inflated for stroke width, highlighter width, and arrowheads).
[[nodiscard]] inline D2D1_RECT_F annotation_bounds_dip(const Annotation& a, float offset_x, float offset_y, float inv_s) noexcept {
    if (a.points.empty()) return {};
    float min_x = a.points[0].x;
    float max_x = a.points[0].x;
    float min_y = a.points[0].y;
    float max_y = a.points[0].y;
    for (size_t i = 1; i < a.points.size(); ++i) {
        min_x = std::min(min_x, a.points[i].x);
        max_x = std::max(max_x, a.points[i].x);
        min_y = std::min(min_y, a.points[i].y);
        max_y = std::max(max_y, a.points[i].y);
    }
    const float w = std::max(1.0f, a.thickness * inv_s);
    float pad = (w * 0.5f) + 4.0f;
    if (a.tool == DrawTool::Highlighter) {
        pad = (w * 1.8f) + 4.0f;
    } else if (a.tool == DrawTool::Arrow) {
        pad = std::max(12.0f * inv_s, w * 3.8f) + 4.0f;
    }
    return D2D1::RectF(
        ((min_x - offset_x) * inv_s) - pad,
        ((min_y - offset_y) * inv_s) - pad,
        ((max_x - offset_x) * inv_s) + pad,
        ((max_y - offset_y) * inv_s) + pad);
}

/// Computes the conservative virtual-pixel bounding rect of `a` (for dirty-rect invalidation during live drawing).
[[nodiscard]] inline RECT annotation_bounds_vpx(const Annotation& a) noexcept {
    if (a.points.empty()) return {};
    float min_x = a.points[0].x;
    float max_x = a.points[0].x;
    float min_y = a.points[0].y;
    float max_y = a.points[0].y;
    for (size_t i = 1; i < a.points.size(); ++i) {
        min_x = std::min(min_x, a.points[i].x);
        max_x = std::max(max_x, a.points[i].x);
        min_y = std::min(min_y, a.points[i].y);
        max_y = std::max(max_y, a.points[i].y);
    }
    const float w = std::max(1.0f, a.thickness);
    float pad = (w * 0.5f) + 8.0f;
    if (a.tool == DrawTool::Highlighter) {
        pad = (w * 1.8f) + 8.0f;
    } else if (a.tool == DrawTool::Arrow) {
        pad = std::max(14.0f, w * 4.0f) + 8.0f;
    }
    return RECT{
        .left = static_cast<LONG>(std::floor(min_x - pad)),
        .top = static_cast<LONG>(std::floor(min_y - pad)),
        .right = static_cast<LONG>(std::ceil(max_x + pad)),
        .bottom = static_cast<LONG>(std::ceil(max_y + pad)),
    };
}

/// Renders a single annotation onto `dc` shifted by `(-offset_x, -offset_y)` and divided by `scale`
/// (pass `scale = 1.0f` for 1:1 physical export, or `monitor_dpi / 96.0f` for DPI-aware overlay display).
/// When `live_drawing` is true for freehand strokes, avoids O(N^2) PathGeometry rebuilds on every mouse-move
/// frame by drawing only segments intersecting `dirty_clip` (wrapped in a tightly bounded layer for Highlighter
/// so semi-transparent caps composite uniformly without double-blending).
inline void render_annotation(ID2D1DeviceContext6* dc, ID2D1Factory* factory, ID2D1SolidColorBrush* brush,
                              ID2D1StrokeStyle* round_stroke, const Annotation& a,
                              float offset_x, float offset_y, float scale,
                              bool live_drawing = false,
                              std::optional<D2D1_RECT_F> dirty_clip = std::nullopt) noexcept {
    if (!dc || !brush || a.points.empty()) return;
    const float inv_s = scale > 0.0f ? (1.0f / scale) : 1.0f;
    const auto to_local = [&](D2D1_POINT_2F p) noexcept -> D2D1_POINT_2F {
        return {.x = (p.x - offset_x) * inv_s, .y = (p.y - offset_y) * inv_s};
    };

    const float w = std::max(1.0f, a.thickness * inv_s);
    D2D1_COLOR_F col = a.color;
    if (a.tool == DrawTool::Highlighter) {
        col.a = HIGHLIGHTER_OPACITY;
    }
    brush->SetColor(col);

    switch (a.tool) {
        case DrawTool::Pen:
        case DrawTool::Highlighter: {
            const float stroke_w = (a.tool == DrawTool::Highlighter) ? (w * 3.2f) : w;
            if (a.points.size() == 1) {
                const D2D1_POINT_2F p = to_local(a.points[0]);
                dc->FillEllipse(D2D1::Ellipse(p, stroke_w * 0.5f, stroke_w * 0.5f), brush);
                break;
            }
            if (live_drawing) {
                const float eff_scale = scale > 0.0f ? scale : 1.0f;
                const bool has_clip = dirty_clip.has_value();
                const float half_w_vpx = (stroke_w * eff_scale * 0.5f) + 4.0f;
                const float clip_min_x = has_clip ? (offset_x + (dirty_clip->left * eff_scale) - half_w_vpx) : 0.0f;
                const float clip_max_x = has_clip ? (offset_x + (dirty_clip->right * eff_scale) + half_w_vpx) : 0.0f;
                const float clip_min_y = has_clip ? (offset_y + (dirty_clip->top * eff_scale) - half_w_vpx) : 0.0f;
                const float clip_max_y = has_clip ? (offset_y + (dirty_clip->bottom * eff_scale) + half_w_vpx) : 0.0f;

                const bool needs_layer = (a.tool == DrawTool::Highlighter) || (col.a < 0.999f);
                if (needs_layer) {
                    D2D1_RECT_F layer_bounds = annotation_bounds_dip(a, offset_x, offset_y, inv_s);
                    if (has_clip) {
                        layer_bounds.left = std::max(layer_bounds.left, dirty_clip->left - 1.0f);
                        layer_bounds.top = std::max(layer_bounds.top, dirty_clip->top - 1.0f);
                        layer_bounds.right = std::min(layer_bounds.right, dirty_clip->right + 1.0f);
                        layer_bounds.bottom = std::min(layer_bounds.bottom, dirty_clip->bottom + 1.0f);
                    }
                    if (layer_bounds.right <= layer_bounds.left || layer_bounds.bottom <= layer_bounds.top) break;
                    const D2D1_LAYER_PARAMETERS1 lp = D2D1::LayerParameters1(
                        layer_bounds,
                        nullptr,
                        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                        D2D1::IdentityMatrix(),
                        col.a,
                        nullptr,
                        D2D1_LAYER_OPTIONS1_NONE);
                    dc->PushLayer(lp, nullptr);
                    D2D1_COLOR_F opaque_col = col;
                    opaque_col.a = 1.0f;
                    brush->SetColor(opaque_col);
                }

                for (size_t i = 1; i < a.points.size(); ++i) {
                    const D2D1_POINT_2F p0 = a.points[i - 1];
                    const D2D1_POINT_2F p1 = a.points[i];
                    if (has_clip &&
                        (std::max(p0.x, p1.x) < clip_min_x || std::min(p0.x, p1.x) > clip_max_x ||
                         std::max(p0.y, p1.y) < clip_min_y || std::min(p0.y, p1.y) > clip_max_y)) {
                        continue;
                    }
                    dc->DrawLine(to_local(p0), to_local(p1), brush, stroke_w, round_stroke);
                }

                if (needs_layer) {
                    dc->PopLayer();
                }
                break;
            }
            // Cache a unified PathGeometry in virtual-pixel coordinates (with quadratic midpoint smoothing)
            // so Direct2D widens and composites the whole stroke once without rebuilding geometry every repaint.
            wil::com_ptr<ID2D1Factory> fallback_factory;
            ID2D1Factory* fac = factory;
            if (!fac) {
                dc->GetFactory(&fallback_factory);
                fac = fallback_factory.get();
            }
            if (fac && (!a.cached_path || a.cached_path_points != a.points.size() || a.cached_factory != fac)) {
                a.cached_path.reset();
                a.cached_path_points = 0;
                a.cached_factory = nullptr;
                wil::com_ptr<ID2D1PathGeometry> path;
                wil::com_ptr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(fac->CreatePathGeometry(&path)) && path && SUCCEEDED(path->Open(&sink)) && sink) {
                    sink->BeginFigure(a.points[0], D2D1_FIGURE_BEGIN_HOLLOW);
                    if (a.points.size() == 2) {
                        sink->AddLine(a.points[1]);
                    } else {
                        for (size_t i = 1; i + 1 < a.points.size(); ++i) {
                            const D2D1_POINT_2F cur = a.points[i];
                            const D2D1_POINT_2F next = a.points[i + 1];
                            const D2D1_POINT_2F mid{.x = (cur.x + next.x) * 0.5f, .y = (cur.y + next.y) * 0.5f};
                            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(cur, mid));
                        }
                        sink->AddLine(a.points.back());
                    }
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    if (SUCCEEDED(sink->Close())) {
                        a.cached_path = std::move(path);
                        a.cached_path_points = a.points.size();
                        a.cached_factory = fac;
                    }
                }
            }
            if (a.cached_path) {
                const float eff_scale = scale > 0.0f ? scale : 1.0f;
                D2D1_MATRIX_3X2_F prev_tx{};
                dc->GetTransform(&prev_tx);
                const D2D1_MATRIX_3X2_F map_tx =
                    D2D1::Matrix3x2F::Translation(-offset_x, -offset_y) * D2D1::Matrix3x2F::Scale(inv_s, inv_s);
                dc->SetTransform(map_tx * prev_tx);
                dc->DrawGeometry(a.cached_path.get(), brush, stroke_w * eff_scale, round_stroke);
                dc->SetTransform(prev_tx);
                break;
            }
            for (size_t i = 1; i < a.points.size(); ++i) {
                dc->DrawLine(to_local(a.points[i - 1]), to_local(a.points[i]), brush, stroke_w, round_stroke);
            }
            break;
        }
        case DrawTool::Rect: {
            if (a.points.size() < 2) break;
            const D2D1_POINT_2F p0 = to_local(a.points.front());
            const D2D1_POINT_2F p1 = to_local(a.points.back());
            const D2D1_RECT_F r = D2D1::RectF(std::min(p0.x, p1.x), std::min(p0.y, p1.y), std::max(p0.x, p1.x), std::max(p0.y, p1.y));
            dc->DrawRectangle(r, brush, w, round_stroke);
            break;
        }
        case DrawTool::Ellipse: {
            if (a.points.size() < 2) break;
            const D2D1_POINT_2F p0 = to_local(a.points.front());
            const D2D1_POINT_2F p1 = to_local(a.points.back());
            const D2D1_POINT_2F c{.x = (p0.x + p1.x) * 0.5f, .y = (p0.y + p1.y) * 0.5f};
            const float rx = std::abs(p1.x - p0.x) * 0.5f;
            const float ry = std::abs(p1.y - p0.y) * 0.5f;
            dc->DrawEllipse(D2D1::Ellipse(c, rx, ry), brush, w, round_stroke);
            break;
        }
        case DrawTool::Line:
        case DrawTool::Arrow: {
            if (a.points.size() < 2) break;
            const D2D1_POINT_2F p0 = to_local(a.points.front());
            const D2D1_POINT_2F p1 = to_local(a.points.back());
            dc->DrawLine(p0, p1, brush, w, round_stroke);
            if (a.tool == DrawTool::Arrow) {
                const float dx = p1.x - p0.x;
                const float dy = p1.y - p0.y;
                const float len = std::hypot(dx, dy);
                if (len > 4.0f) {
                    const float ux = dx / len;
                    const float uy = dy / len;
                    const float head = std::max(10.0f * inv_s, w * 3.4f);
                    const float wing = head * 0.48f;
                    const D2D1_POINT_2F left_pt{.x = p1.x - (ux * head) + (uy * wing), .y = p1.y - (uy * head) - (ux * wing)};
                    const D2D1_POINT_2F right_pt{.x = p1.x - (ux * head) - (uy * wing), .y = p1.y - (uy * head) + (ux * wing)};
                    dc->DrawLine(p1, left_pt, brush, w, round_stroke);
                    dc->DrawLine(p1, right_pt, brush, w, round_stroke);
                }
            }
            break;
        }
        case DrawTool::Select:
            break;
    }
}

/// Per-monitor frozen-frame region capture & annotation overlay.
/// Uses ONE borderless topmost Direct2D window per HMONITOR (instead of one giant SM_XVIRTUALSCREEN window)
/// so mixed-DPI monitors render at crisp native DPI, never exceed GPU texture limits, and avoid wasting VRAM
/// on dead space — while seamlessly supporting cross-monitor drag selection and drawing via shared virtual coordinates.
class RegionOverlay {
public:
    explicit RegionOverlay(Shared& sh) : sh_{sh} {}
    RegionOverlay(const RegionOverlay&) = delete;
    RegionOverlay& operator=(const RegionOverlay&) = delete;
    RegionOverlay(RegionOverlay&&) = delete;
    RegionOverlay& operator=(RegionOverlay&&) = delete;
    ~RegionOverlay() { cancel(); }

    std::function<void(Raster&&, WindowInfo&&)> on_screenshot_captured;
    std::function<void(RECT, WindowInfo&&)> on_record_region_selected;
    std::function<void(RECT, WindowInfo&&)> on_record_monitor_selected;
    std::function<void(Rgb8)> on_color_picked;
    std::function<void()> on_closed;

    [[nodiscard]] bool active() const noexcept { return !monitors_.empty(); }
    [[nodiscard]] OverlayMode mode() const noexcept { return mode_; }
    [[nodiscard]] bool wants_vsync_frame() const noexcept { return !monitors_.empty(); }

    void present_vsync_frame(bool use_vsync) {
        if (monitors_.empty()) return;

        if (use_vsync) {
            if (pacer_next_qpc_ == 0) {
                advance_pacer_target(qpc_now(), *active_cursor_monitor());
            }
            if (!wait_until_pacer_tick()) return;
        }

        if (loupe_dirty_) {
            loupe_dirty_ = false;
            for (const auto& m : monitors_) {
                queue_loupe_dirty_rects(*m);
            }
        }

        MonitorWindow* cursor_mw = active_cursor_monitor();
        const int64_t present_qpc = qpc_now();
        const int64_t pacer_period_qpc = (pacer_period_qpc_ > 0) ? pacer_period_qpc_ : cursor_mw->refresh_period_qpc;

        // Present dirty non-cursor monitors first (gated to each monitor's refresh period),
        // then present the cursor monitor immediately (`Present1(0, 0)`) at the DWM-locked QPC
        // timestamp so AMD FreeSync / VRR can never trap `Present1(1, 0)` at a low refresh rate.
        for (const auto& m : monitors_) {
            if (m.get() == cursor_mw || !m->needs_present || !m->target.ready()) continue;
            const int64_t period_qpc = m->refresh_period_qpc;
            const int64_t min_gap_qpc = std::max<int64_t>(period_qpc / 2, period_qpc - (pacer_period_qpc / 2));
            const int64_t elapsed_qpc = present_qpc - m->last_present_qpc;
            if (m->last_present_qpc != 0 && elapsed_qpc < min_gap_qpc) {
                continue;
            }
            if (render_monitor(*m, false, WindowTarget::PresentMode::Immediate, false)) {
                m->last_present_qpc = present_qpc;
            }
        }

        if (render_monitor(*cursor_mw, false, WindowTarget::PresentMode::Immediate, true)) {
            cursor_mw->last_present_qpc = present_qpc;
        }

        if (use_vsync && !monitors_.empty()) {
            advance_pacer_target(qpc_now(), *cursor_mw);
        }
    }

    bool start(HINSTANCE inst, OverlayMode mode, bool include_cursor) {
        cancel();
        inst_ = inst;
        mode_ = mode;

        // 1. Ensure shared D3D11 device is warm so WGC reuses it directly, then snapshot foreground window,
        //    optional freezeframe & Z-ordered snap targets BEFORE creating any overlay windows!
        if (!sh_.gfx.ensure_device(nullptr)) {
            return false;
        }
        const bool need_snaps = (mode_ == OverlayMode::Screenshot || mode_ == OverlayMode::RecordRegion);
        const bool freeze_frame = (mode_ == OverlayMode::Screenshot || mode_ == OverlayMode::ColorPicker) ||
                                  sh_.settings.record_freeze_frame;
        foreground_info_ = (mode_ == OverlayMode::ColorPicker) ? WindowInfo{} : foreground_window_info();
        std::vector<MonitorInfo> cap_monitors;
        std::vector<wil::com_ptr<ID3D11Texture2D>> gpu_textures;
        if (freeze_frame) {
            const bool snap_cursor = (mode_ == OverlayMode::Screenshot) ? include_cursor : false;
            auto gpu_cap = capture_virtual_screen_gpu(snap_cursor, sh_.gfx.d3d(), &sh_.wgc_staging);
            if (!gpu_cap || gpu_cap->monitors.empty()) {
                if (sh_.on_visibility_changed) sh_.on_visibility_changed();
                return false;
            }
            if (mode_ == OverlayMode::RecordMonitor) {
                std::ranges::sort(gpu_cap->monitors, [](const VirtualGpuMonitor& a, const VirtualGpuMonitor& b) noexcept {
                    if (a.info.rect.left != b.info.rect.left) return a.info.rect.left < b.info.rect.left;
                    return a.info.rect.top < b.info.rect.top;
                });
            }
            cap_monitors.reserve(gpu_cap->monitors.size());
            gpu_textures.reserve(gpu_cap->monitors.size());
            for (auto& gm : gpu_cap->monitors) {
                cap_monitors.push_back(gm.info);
                gpu_textures.push_back(std::move(gm.texture));
            }
            virtual_bounds_ = gpu_cap->bounds;
            has_frozen_frame_ = true;
        } else {
            cap_monitors = enumerate_monitors();
            if (cap_monitors.empty()) {
                if (sh_.on_visibility_changed) sh_.on_visibility_changed();
                return false;
            }
            if (mode_ == OverlayMode::RecordMonitor) {
                std::ranges::sort(cap_monitors, [](const MonitorInfo& a, const MonitorInfo& b) noexcept {
                    if (a.rect.left != b.rect.left) return a.rect.left < b.rect.left;
                    return a.rect.top < b.rect.top;
                });
            }
            const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
            const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
            virtual_bounds_ = RECT{
                .left = vx,
                .top = vy,
                .right = vx + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                .bottom = vy + GetSystemMetrics(SM_CYVIRTUALSCREEN),
            };
            has_frozen_frame_ = false;
        }
        snaps_ = need_snaps ? enumerate_snap_targets(cap_monitors) : SnapTargets{};
        ensure_stroke_style();

        // Register window class once
        static bool registered = false;
        if (!registered) {
            WNDCLASSEXW wc{.cbSize = sizeof(wc)};
            wc.style = CS_DBLCLKS;
            wc.lpfnWndProc = &RegionOverlay::wndproc;
            wc.hInstance = inst;
            wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
            wc.lpszClassName = REGION_OVERLAY_CLASS;
            RegisterClassExW(&wc);
            registered = true;
        }

        cursor_cross_ = LoadCursorW(nullptr, IDC_CROSS);
        cursor_arrow_ = LoadCursorW(nullptr, IDC_ARROW);
        cursor_hand_ = LoadCursorW(nullptr, IDC_HAND);
        cursor_move_ = LoadCursorW(nullptr, IDC_SIZEALL);
        cursor_nwse_ = LoadCursorW(nullptr, IDC_SIZENWSE);
        cursor_nesw_ = LoadCursorW(nullptr, IDC_SIZENESW);
        cursor_ns_ = LoadCursorW(nullptr, IDC_SIZENS);
        cursor_we_ = LoadCursorW(nullptr, IDC_SIZEWE);
        current_cursor_ = cursor_cross_;

        // Reset session state
        instant_capture_ = (mode_ == OverlayMode::Screenshot) && sh_.settings.region_instant_capture;
        open_dropdown_ = AudioDropdown::None;
        if (mode_ == OverlayMode::RecordRegion) {
            desktop_devices_ = enumerate_audio_devices(AudioFlow::Render);
            mic_devices_ = enumerate_audio_devices(AudioFlow::Capture);
        } else {
            desktop_devices_.clear();
            mic_devices_.clear();
        }
        has_selection_ = false;
        selection_ = {};
        hover_snap_.reset();
        snap_guide_x_.reset();
        snap_guide_y_.reset();
        drag_kind_ = DragKind::None;
        tool_ = DrawTool::Select;
        annotations_.clear();
        redo_stack_.clear();
        active_annotation_.reset();
        hover_id_ = IdNone;
        hover_idx_ = 0;
        visible_handles_mask_ = 0;
        color_picker_open_ = false;
        annotation_dropper_active_ = false;
        sync_picker_hsv_from_current();
        tooltip_.clear(nullptr, 0, false);
        tooltip_hwnd_ = nullptr;

        POINT cur{};
        GetCursorPos(&cur);
        cursor_vpt_ = cur;
        hovered_monitor_idx_ = monitor_index_at(cap_monitors, cur);
        hover_snap_ = (need_snaps && is_snap_active()) ? hit_snap_rect(snaps_, cur) : std::nullopt;

        // 2. Create one native-DPI overlay HWND per physical monitor!
        const auto active_refreshes = query_active_display_refresh_periods();
        HWND primary_or_cursor_hwnd = nullptr;
        monitors_.reserve(cap_monitors.size());
        for (size_t mi_idx = 0; mi_idx < cap_monitors.size(); ++mi_idx) {
            const MonitorInfo& mi = cap_monitors[mi_idx];
            const int mw = mi.rect.right - mi.rect.left;
            const int mh = mi.rect.bottom - mi.rect.top;
            if (mw <= 0 || mh <= 0) continue;

            auto mw_ptr = std::make_unique<MonitorWindow>();
            mw_ptr->owner = this;
            mw_ptr->index = monitors_.size();
            mw_ptr->info = mi;
            mw_ptr->refresh_hz = usylibpp::ui::monitor_refresh_hz(mi.hmon);
            mw_ptr->refresh_period_qpc = resolve_monitor_refresh_period_qpc(mi.hmon, mw_ptr->refresh_hz, active_refreshes);

            // Frozen-frame overlays are 100% opaque, so use an opaque HWND flip swapchain
            // (`CreateSwapChainForHwnd` + `DXGI_ALPHA_MODE_IGNORE`) to let Windows promote them to
            // Hardware Independent Flip. For live-desktop transparent overlays, use a 3-buffer
            // `FLIP_DISCARD` DirectComposition swapchain so DWM can drop superseded frames instead
            // of stalling sequentially behind transient static overlays (e.g. OS notifications).
            const bool opaque_overlay = freeze_frame && has_frozen_frame_;
            const DWORD ex_style = opaque_overlay
                ? (WS_EX_TOPMOST | WS_EX_TOOLWINDOW)
                : (WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP);
            mw_ptr->hwnd = CreateWindowExW(
                ex_style,
                REGION_OVERLAY_CLASS, L"capusy overlay",
                WS_POPUP,
                mi.rect.left, mi.rect.top, mw, mh,
                nullptr, nullptr, inst, mw_ptr.get());
            if (!mw_ptr->hwnd) {
                cancel();
                return false;
            }
            if (opaque_overlay) {
                const BOOL disable_transitions = TRUE;
                (void)DwmSetWindowAttribute(mw_ptr->hwnd, DWMWA_TRANSITIONS_FORCEDISABLED,
                                            &disable_transitions, sizeof(disable_transitions));
                const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DONOTROUND;
                (void)DwmSetWindowAttribute(mw_ptr->hwnd, DWMWA_WINDOW_CORNER_PREFERENCE,
                                            &corner, sizeof(corner));
            }
            MonitorWindow& mw_ref = *monitors_.emplace_back(std::move(mw_ptr));
            const auto swap_mode = opaque_overlay
                ? WindowTarget::SwapChainMode::OpaqueHwnd
                : WindowTarget::SwapChainMode::CompositionDiscard;
            if (!mw_ref.target.attach(sh_.gfx, mw_ref.hwnd, false, swap_mode)) {
                cancel();
                return false;
            }
            // Bind this monitor's GPU-only WGC texture directly as a zero-copy D2D bitmap (no CPU round-trip).
            if (has_frozen_frame_) {
                if (mi_idx < gpu_textures.size()) {
                    mw_ref.frozen_tex = std::move(gpu_textures[mi_idx]);
                }
                if (!bind_monitor_frozen_bitmap(mw_ref)) {
                    cancel();
                    return false;
                }
            }
            if (!primary_or_cursor_hwnd || rect_contains_pt(mi.rect, cur)) {
                primary_or_cursor_hwnd = mw_ref.hwnd;
            }
        }

        // Render initial frozen frame before revealing so there is zero flash!
        render_all();
        for (const auto& m : monitors_) {
            ShowWindow(m->hwnd, SW_SHOWNA);
            SetWindowPos(m->hwnd, HWND_TOPMOST, m->info.rect.left, m->info.rect.top,
                         m->info.rect.right - m->info.rect.left, m->info.rect.bottom - m->info.rect.top,
                         SWP_SHOWWINDOW | SWP_NOACTIVATE);
        }
        if (primary_or_cursor_hwnd) {
            force_foreground_window(primary_or_cursor_hwnd);
            if (RegisterHotKey(primary_or_cursor_hwnd, HOTKEY_ESCAPE, MOD_NOREPEAT, VK_ESCAPE)) {
                esc_hotkey_hwnd_ = primary_or_cursor_hwnd;
            }
            init_pacer_timer();
            usylibpp::ui::wake_vsync_loop(primary_or_cursor_hwnd);
        }
        return true;
    }

    void cancel() noexcept {
        close_pacer_timer();
        loupe_dirty_ = false;
        if (esc_hotkey_hwnd_) {
            UnregisterHotKey(esc_hotkey_hwnd_, HOTKEY_ESCAPE);
            esc_hotkey_hwnd_ = nullptr;
        }
        if (monitors_.empty() && !has_frozen_frame_) return;
        const bool was_active = !monitors_.empty();
        if (GetCapture() != nullptr) {
            for (const auto& m : monitors_) {
                if (GetCapture() == m->hwnd) {
                    ReleaseCapture();
                    break;
                }
            }
        }
        for (const auto& m : monitors_) {
            if (m->hwnd) {
                KillTimer(m->hwnd, TIMER_TOOLTIP);
                KillTimer(m->hwnd, TIMER_TOOLTIP_ANIM);
            }
            m->frozen_bmp_px.reset();
            m->frozen_bmp.reset();
            m->frozen_tex.reset();
            m->target.release();
            if (m->hwnd) {
                DestroyWindow(m->hwnd);
                m->hwnd = nullptr;
            }
        }
        tooltip_.clear(nullptr, 0, false);
        tooltip_hwnd_ = nullptr;
        decltype(monitors_){}.swap(monitors_);
        has_frozen_frame_ = false;
        virtual_bounds_ = {};
        loupe_staging_.reset();
        loupe_tile_rect_ = {};
        std::vector<uint8_t>{}.swap(loupe_tile_);
        snaps_ = {};
        foreground_info_ = {};
        decltype(annotations_){}.swap(annotations_);
        decltype(redo_stack_){}.swap(redo_stack_);
        active_annotation_.reset();
        active_ann_prev_vrect_.reset();
        round_stroke_.reset();
        crosshair_dash_stroke_.reset();
        thin_border_dash_stroke_.reset();
        picker_sv_bmp_.reset();
        picker_hue_bmp_.reset();
        picker_bmp_dc_ = nullptr;
        picker_sv_bmp_h_ = -1.0f;
        color_picker_open_ = false;
        annotation_dropper_active_ = false;
        has_selection_ = false;
        visible_handles_mask_ = 0;
        drag_kind_ = DragKind::None;
        open_dropdown_ = AudioDropdown::None;
        decltype(desktop_devices_){}.swap(desktop_devices_);
        decltype(mic_devices_){}.swap(mic_devices_);
        try {
            if (was_active && on_closed) {
                on_closed();
            } else if (sh_.on_visibility_changed) {
                sh_.on_visibility_changed();
            }
        } catch (...) {
            OutputDebugStringW(L"capusy: exception in RegionOverlay::cancel callback\n");
        }
    }

    void refresh_audio_devices() {
        if (!active() || mode_ != OverlayMode::RecordRegion) return;
        desktop_devices_ = enumerate_audio_devices(AudioFlow::Render);
        mic_devices_ = enumerate_audio_devices(AudioFlow::Capture);
        schedule_all();
    }

    void reset_gpu() noexcept {
        round_stroke_.reset();
        crosshair_dash_stroke_.reset();
        thin_border_dash_stroke_.reset();
        picker_sv_bmp_.reset();
        picker_hue_bmp_.reset();
        picker_bmp_dc_ = nullptr;
        picker_sv_bmp_h_ = -1.0f;
        loupe_staging_.reset();
        loupe_tile_rect_ = {};
        std::vector<uint8_t>{}.swap(loupe_tile_);
        if (active()) {
            cancel();
        }
    }

private:
    static constexpr UINT_PTR TIMER_TOOLTIP = 1;
    static constexpr UINT_PTR TIMER_TOOLTIP_ANIM = 2;
    static constexpr int HOTKEY_ESCAPE = 1;

    static void force_foreground_window(HWND hwnd) noexcept {
        if (!hwnd) return;
        if (SetForegroundWindow(hwnd)) {
            SetFocus(hwnd);
            return;
        }
        const HWND fg = GetForegroundWindow();
        if (fg && !IsHungAppWindow(fg)) {
            const DWORD fg_tid = GetWindowThreadProcessId(fg, nullptr);
            const DWORD cur_tid = GetCurrentThreadId();
            const bool attached = (fg_tid != 0u && fg_tid != cur_tid) && (AttachThreadInput(cur_tid, fg_tid, TRUE) != 0);
            BringWindowToTop(hwnd);
            SetForegroundWindow(hwnd);
            SetFocus(hwnd);
            if (attached) {
                AttachThreadInput(cur_tid, fg_tid, FALSE);
            }
            return;
        }
        SetFocus(hwnd);
    }

    enum HitId : uint8_t {
        IdNone = 0,
        IdTool,
        IdColor,
        IdColorPicker,
        IdColorDropper,
        IdPickerPanel,
        IdPickerSV,
        IdPickerHue,
        IdThick,
        IdUndo,
        IdRedo,
        IdClear,
        IdCapture,
        IdCancel,
        IdToggleInstant,
        IdRecDesktopToggle,
        IdRecDesktopDrop,
        IdRecMicToggle,
        IdRecMicDrop,
        IdRecDropdownItem,
        IdRecFmtQuick,
    };

    enum class AudioDropdown : uint8_t {
        None = 0,
        Desktop,
        Mic,
    };

    enum class DragKind : uint8_t {
        None = 0,
        Creating,
        Moving,
        ResizeNW, ResizeN, ResizeNE, ResizeE, ResizeSE, ResizeS, ResizeSW, ResizeW,
        Drawing,
        PickingSV,
        PickingHue,
    };

    struct MonitorWindow {
        RegionOverlay* owner = nullptr;
        size_t index = 0;
        MonitorInfo info{};
        uint32_t refresh_hz = 60u;
        int64_t refresh_period_qpc = 0;
        int64_t last_present_qpc = 0;
        HWND hwnd = nullptr;
        WindowTarget target;
        wil::com_ptr<ID3D11Texture2D> frozen_tex;
        wil::com_ptr<ID2D1Bitmap1> frozen_bmp;
        wil::com_ptr<ID2D1Bitmap1> frozen_bmp_px; // zero-copy 96-DPI view for 1:1 physical pixel draws (loupe / export)
        std::vector<Hit> hits;
        std::vector<Hit> scratch_hits;
        bool full_dirty = true;
        bool needs_present = false;
        std::vector<D2D1_RECT_F> pending_dirty;
        std::optional<D2D1_RECT_F> last_reticle_dirty;
        std::optional<D2D1_RECT_F> last_loupe_dirty;
        std::optional<D2D1_RECT_F> last_hint_dirty;
        std::optional<D2D1_RECT_F> last_crosshair_v_dirty;
        std::optional<D2D1_RECT_F> last_crosshair_h_dirty;
        std::optional<D2D1_RECT_F> last_tooltip_dirty;
        uint64_t last_tooltip_revision = 0;
    };

    static constexpr std::array<uint32_t, 8> PALETTE = {
        0xff5c5c, // red
        0xff9f43, // orange
        0xffd43b, // yellow
        0x51cf66, // green
        0x38d9a9, // teal
        0x4dabf7, // blue
        0xffffff, // white
        0x141218, // dark ink
    };
    static constexpr std::array<float, 4> THICKNESSES = {2.0f, 4.0f, 8.0f, 14.0f};

    void ensure_stroke_style() noexcept {
        if (!sh_.gfx.d2d_factory()) return;
        if (!round_stroke_) {
            const D2D1_STROKE_STYLE_PROPERTIES1 props = D2D1::StrokeStyleProperties1(
                D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_SOLID, 0.0f,
                D2D1_STROKE_TRANSFORM_TYPE_NORMAL);
            (void)sh_.gfx.d2d_factory()->CreateStrokeStyle(&props, nullptr, 0, &round_stroke_);
        }
        if (!crosshair_dash_stroke_) {
            static constexpr std::array<float, 2> dashes = {6.0f, 6.0f};
            const D2D1_STROKE_STYLE_PROPERTIES1 props = D2D1::StrokeStyleProperties1(
                D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f,
                D2D1_STROKE_TRANSFORM_TYPE_NORMAL);
            (void)sh_.gfx.d2d_factory()->CreateStrokeStyle(&props, dashes.data(), static_cast<UINT32>(dashes.size()), &crosshair_dash_stroke_);
        }
        if (!thin_border_dash_stroke_) {
            static constexpr std::array<float, 2> dashes = {6.0f, 4.0f};
            const D2D1_STROKE_STYLE_PROPERTIES1 props = D2D1::StrokeStyleProperties1(
                D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f,
                D2D1_STROKE_TRANSFORM_TYPE_NORMAL);
            (void)sh_.gfx.d2d_factory()->CreateStrokeStyle(&props, dashes.data(), static_cast<UINT32>(dashes.size()), &thin_border_dash_stroke_);
        }
    }

    bool bind_monitor_frozen_bitmap(MonitorWindow& mw) noexcept {
        if (!mw.frozen_tex || !mw.target.dc()) return false;
        const auto dxgi_surf = mw.frozen_tex.try_query<IDXGISurface>();
        if (!dxgi_surf) return false;

        const float dpi = mw.target.dpi();
        const auto display_props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            dpi, dpi);
        if (FAILED(mw.target.dc()->CreateBitmapFromDxgiSurface(dxgi_surf.get(), &display_props, &mw.frozen_bmp)) || !mw.frozen_bmp) {
            return false;
        }

        if (mode_ != OverlayMode::RecordMonitor) {
            const auto px_props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                96.0f, 96.0f);
            if (FAILED(mw.target.dc()->CreateBitmapFromDxgiSurface(dxgi_surf.get(), &px_props, &mw.frozen_bmp_px)) || !mw.frozen_bmp_px) {
                mw.frozen_bmp.reset();
                return false;
            }
        } else {
            // RecordMonitor never samples pixels or exports a cropped raster; keep only the display bitmap.
            mw.frozen_tex.reset();
        }
        return true;
    }

    [[nodiscard]] size_t toolbar_monitor_index() const noexcept {
        if (monitors_.empty()) return 0;
        const POINT anchor = has_selection_
            ? POINT{.x = (selection_.left + selection_.right) / 2, .y = selection_.bottom}
            : POINT{.x = (monitors_[0]->info.rect.left + monitors_[0]->info.rect.right) / 2, .y = monitors_[0]->info.rect.top};
        for (size_t i = 0; i < monitors_.size(); ++i) {
            if (rect_contains_pt(monitors_[i]->info.rect, anchor)) return i;
        }
        // Fallback: monitor with largest overlap with selection
        if (has_selection_) {
            int64_t best_a = -1;
            size_t best_i = 0;
            for (size_t i = 0; i < monitors_.size(); ++i) {
                const int64_t a = rect_area(rect_intersect(selection_, monitors_[i]->info.rect));
                if (a > best_a) { best_a = a; best_i = i; }
            }
            return best_i;
        }
        return 0;
    }

    struct LoupeRects {
        std::optional<D2D1_RECT_F> reticle;
        std::optional<D2D1_RECT_F> card;
        std::optional<D2D1_RECT_F> hint;
        std::optional<D2D1_RECT_F> crosshair_v;
        std::optional<D2D1_RECT_F> crosshair_h;
    };

    [[nodiscard]] static bool is_resize_drag(DragKind dk) noexcept {
        switch (dk) {
            case DragKind::ResizeNW:
            case DragKind::ResizeN:
            case DragKind::ResizeNE:
            case DragKind::ResizeE:
            case DragKind::ResizeSE:
            case DragKind::ResizeS:
            case DragKind::ResizeSW:
            case DragKind::ResizeW:
                return true;
            default:
                return false;
        }
    }

    [[nodiscard]] bool is_snap_active() const noexcept {
        const bool shift_held = (GetKeyState(VK_SHIFT) < 0);
        return sh_.settings.region_snap_enabled ? !shift_held : shift_held;
    }

    [[nodiscard]] static uint8_t resize_handle_bit(DragKind dk) noexcept {
        switch (dk) {
            case DragKind::ResizeNW: return 1u << 0u;
            case DragKind::ResizeN:  return 1u << 1u;
            case DragKind::ResizeNE: return 1u << 2u;
            case DragKind::ResizeE:  return 1u << 3u;
            case DragKind::ResizeSE: return 1u << 4u;
            case DragKind::ResizeS:  return 1u << 5u;
            case DragKind::ResizeSW: return 1u << 6u;
            case DragKind::ResizeW:  return 1u << 7u;
            default:                 return 0u;
        }
    }

    [[nodiscard]] std::array<POINT, 8> selection_handle_points_vpx() const noexcept {
        const LONG mx = (selection_.left + selection_.right) / 2;
        const LONG my = (selection_.top + selection_.bottom) / 2;
        return {{
            {.x = selection_.left, .y = selection_.top},
            {.x = mx, .y = selection_.top},
            {.x = selection_.right, .y = selection_.top},
            {.x = selection_.right, .y = my},
            {.x = selection_.right, .y = selection_.bottom},
            {.x = mx, .y = selection_.bottom},
            {.x = selection_.left, .y = selection_.bottom},
            {.x = selection_.left, .y = my},
        },};
    }

    [[nodiscard]] uint8_t compute_visible_handles_mask() const noexcept {
        if (!has_selection_ || !rect_valid(selection_) || tool_ != DrawTool::Select) return 0u;
        if (mode_ == OverlayMode::Screenshot && instant_capture_) return 0u;
        if (color_picker_open_ || open_dropdown_ != AudioDropdown::None || annotation_dropper_active_) return 0u;
        if (is_resize_drag(drag_kind_)) return resize_handle_bit(drag_kind_);
        if (drag_kind_ != DragKind::None) return 0u;
        if (hover_id_ != IdNone) return 0u;

        const MonitorWindow* cmw = cursor_monitor();
        const float scale = cmw ? cmw->target.scale() : 1.0f;
        uint8_t mask = resize_handle_bit(hit_selection_handle(cursor_vpt_, scale));
        const float near_px = 32.0f * scale;
        const float near_px2 = near_px * near_px;
        const auto pts = selection_handle_points_vpx();
        for (size_t i = 0; i < pts.size(); ++i) {
            const auto dx = static_cast<float>(cursor_vpt_.x - pts[i].x);
            const auto dy = static_cast<float>(cursor_vpt_.y - pts[i].y);
            if (((dx * dx) + (dy * dy)) <= near_px2) {
                mask = static_cast<uint8_t>(mask | (1u << i));
            }
        }
        return mask;
    }

    void queue_handles_dirty(uint8_t changed_mask) {
        if (changed_mask == 0u || !has_selection_ || !rect_valid(selection_)) return;
        const auto pts = selection_handle_points_vpx();
        for (const auto& m : monitors_) {
            const float inv_s = 1.0f / m->target.scale();
            const auto mon_x = static_cast<float>(m->info.rect.left);
            const auto mon_y = static_cast<float>(m->info.rect.top);
            for (size_t i = 0; i < pts.size(); ++i) {
                if ((changed_mask & (1u << i)) == 0u) continue;
                const float px = (static_cast<float>(pts[i].x) - mon_x) * inv_s;
                const float py = (static_cast<float>(pts[i].y) - mon_y) * inv_s;
                m->pending_dirty.push_back(D2D1::RectF(px - 8.0f, py - 8.0f, px + 8.0f, py + 8.0f));
            }
        }
    }

    [[nodiscard]] const MonitorWindow* cursor_monitor() const noexcept {
        for (const auto& m : monitors_) {
            if (rect_contains_pt(m->info.rect, cursor_vpt_)) return m.get();
        }
        return nullptr;
    }

    [[nodiscard]] bool should_show_region_cursor_tools(const MonitorWindow& cmw) const noexcept {
        if (mode_ != OverlayMode::Screenshot && mode_ != OverlayMode::RecordRegion) return false;
        if (color_picker_open_ || open_dropdown_ != AudioDropdown::None) return false;
        if (drag_kind_ == DragKind::Creating || is_resize_drag(drag_kind_)) return true;
        if (drag_kind_ != DragKind::None) return false;
        if (hover_id_ != IdNone) return false;
        if (!has_selection_) return true;
        if (tool_ != DrawTool::Select) return false;
        return hit_selection_handle(cursor_vpt_, cmw.target.scale()) != DragKind::Moving;
    }

    [[nodiscard]] bool should_show_loupe(const MonitorWindow& mw) const noexcept {
        if (!has_frozen_frame_) return false;
        if (!rect_contains_pt(mw.info.rect, cursor_vpt_)) return false;
        if (mode_ == OverlayMode::ColorPicker) return true;
        if (mode_ == OverlayMode::Screenshot && annotation_dropper_active_ &&
            drag_kind_ == DragKind::None && hover_id_ == IdNone) {
            return true;
        }
        return sh_.settings.region_show_magnifier && should_show_region_cursor_tools(mw);
    }

    [[nodiscard]] bool should_show_crosshairs() const noexcept {
        if (!sh_.settings.region_show_crosshairs) return false;
        const MonitorWindow* cmw = cursor_monitor();
        return cmw != nullptr && should_show_region_cursor_tools(*cmw);
    }

    [[nodiscard]] static int64_t qpc_freq() noexcept {
        static const int64_t freq = [] noexcept {
            LARGE_INTEGER f{};
            (void)QueryPerformanceFrequency(&f);
            return (f.QuadPart > 0) ? f.QuadPart : 10'000'000LL;
        }();
        return freq;
    }

    [[nodiscard]] static int64_t qpc_now() noexcept {
        LARGE_INTEGER c{};
        (void)QueryPerformanceCounter(&c);
        return c.QuadPart;
    }

    struct ActiveDisplayRefresh {
        std::array<wchar_t, CCHDEVICENAME> device_name{};
        int64_t period_qpc = 0;
    };

    [[nodiscard]] static std::vector<ActiveDisplayRefresh> query_active_display_refresh_periods() noexcept {
        std::vector<ActiveDisplayRefresh> result;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths;
        std::vector<DISPLAYCONFIG_MODE_INFO> modes;
        UINT32 num_paths = 0;
        UINT32 num_modes = 0;
        LONG rc = ERROR_INSUFFICIENT_BUFFER;
        for (int attempt = 0; attempt < 3 && rc == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
            rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes);
            if (rc != ERROR_SUCCESS || num_paths == 0) return result;
            try {
                paths.resize(num_paths);
                modes.resize(num_modes);
            } catch (...) {
                return result;
            }
            rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(), &num_modes, modes.data(), nullptr);
        }
        if (rc != ERROR_SUCCESS) return result;

        const int64_t freq = qpc_freq();
        const size_t path_count = std::min<size_t>(paths.size(), num_paths);
        try {
            result.reserve(path_count);
        } catch (...) {
            return result;
        }
        for (size_t i = 0; i < path_count; ++i) {
            const DISPLAYCONFIG_PATH_INFO& path = paths[i];
            const DISPLAYCONFIG_RATIONAL& rr = path.targetInfo.refreshRate;
            if (rr.Numerator == 0 || rr.Denominator == 0) continue;
            const double hz = static_cast<double>(rr.Numerator) / static_cast<double>(rr.Denominator);
            if (hz < 30.0 || hz > 1000.0) continue;

            DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{
                .header = {
                    .type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
                    .size = sizeof(DISPLAYCONFIG_SOURCE_DEVICE_NAME),
                    .adapterId = path.sourceInfo.adapterId,
                    .id = path.sourceInfo.id,
                },
            };
            if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) continue;

            ActiveDisplayRefresh entry{};
            static_assert(sizeof(entry.device_name) == sizeof(src_name.viewGdiDeviceName));
            std::memcpy(entry.device_name.data(), src_name.viewGdiDeviceName, sizeof(entry.device_name));
            entry.device_name.back() = L'\0';
            entry.period_qpc = std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(freq) / hz)));
            try {
                result.push_back(entry);
            } catch (...) {
                return result;
            }
        }
        return result;
    }

    [[nodiscard]] static int64_t resolve_monitor_refresh_period_qpc(
        HMONITOR hmon, uint32_t fallback_hz, std::span<const ActiveDisplayRefresh> active_refreshes) noexcept {
        const int64_t freq = qpc_freq();
        const int64_t fallback = std::max<int64_t>(1, freq / std::max(fallback_hz, 30u));
        if (!hmon || active_refreshes.empty()) return fallback;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(hmon, &mi)) return fallback;

        for (const ActiveDisplayRefresh& entry : active_refreshes) {
            if (_wcsicmp(entry.device_name.data(), mi.szDevice) == 0) {
                return entry.period_qpc;
            }
        }
        return fallback;
    }

    struct DwmPacerClock {
        int64_t period_qpc = 0;
        int64_t anchor_qpc = 0;
        bool locked = false;
    };

    /// Queries DWM's exact refresh period and VBlank phase when it matches the active monitor
    /// (or is an integer multiple of it, e.g. 240 Hz primary + 120 Hz secondary). Rejects
    /// samples deviating more than ±2% from the monitor's nominal refresh rate so a momentary
    /// VRR dip cannot pull the pacer down.
    [[nodiscard]] static DwmPacerClock resolve_dwm_pacer_clock(int64_t nominal_period_qpc) noexcept {
        DwmPacerClock out{.period_qpc = std::max<int64_t>(1, nominal_period_qpc)};
        DWM_TIMING_INFO ti{};
        ti.cbSize = sizeof(ti);
        if (FAILED(DwmGetCompositionTimingInfo(nullptr, &ti)) ||
            ti.qpcRefreshPeriod == 0 || ti.qpcVBlank == 0) {
            return out;
        }
        const auto dwm_period = static_cast<int64_t>(ti.qpcRefreshPeriod);
        const int64_t tol = std::max<int64_t>(1, out.period_qpc / 50); // ±2%
        if (std::abs(dwm_period - out.period_qpc) <= tol) {
            out.period_qpc = dwm_period;
            // Target ~25% past VBlank (~1.0 ms at 240 Hz), leaving ~3.1 ms before DWM's next VBlank latch.
            out.anchor_qpc = static_cast<int64_t>(ti.qpcVBlank) + (dwm_period / 4);
            out.locked = true;
            return out;
        }
        if (dwm_period > 0 && dwm_period < out.period_qpc) {
            const int64_t mult = (out.period_qpc + (dwm_period / 2)) / dwm_period;
            if (mult >= 2 && mult <= 8 && std::abs((dwm_period * mult) - out.period_qpc) <= tol) {
                out.period_qpc = dwm_period * mult;
                out.anchor_qpc = static_cast<int64_t>(ti.qpcVBlank) + (dwm_period / 4);
                out.locked = true;
            }
        }
        return out;
    }

    void init_pacer_timer() noexcept {
        close_pacer_timer();
        pacer_timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!pacer_timer_) {
            pacer_timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        }
    }

    void close_pacer_timer() noexcept {
        if (pacer_timer_) {
            CloseHandle(pacer_timer_);
            pacer_timer_ = nullptr;
        }
        pacer_next_qpc_ = 0;
        pacer_period_qpc_ = 0;
        pacer_monitor_idx_ = std::numeric_limits<size_t>::max();
    }

    [[nodiscard]] MonitorWindow* active_cursor_monitor() const noexcept {
        for (const auto& m : monitors_) {
            if (rect_contains_pt(m->info.rect, cursor_vpt_)) {
                return m.get();
            }
        }
        return monitors_[0].get();
    }

    void advance_pacer_target(int64_t now, const MonitorWindow& cursor_mw) noexcept {
        const DwmPacerClock clk = resolve_dwm_pacer_clock(cursor_mw.refresh_period_qpc);
        pacer_period_qpc_ = clk.period_qpc;

        if (pacer_next_qpc_ == 0 || pacer_monitor_idx_ != cursor_mw.index || (pacer_next_qpc_ + clk.period_qpc) <= now) {
            pacer_monitor_idx_ = cursor_mw.index;
            if (clk.locked) {
                const int64_t diff = now - clk.anchor_qpc;
                const int64_t k = (diff >= 0) ? ((diff / clk.period_qpc) + 1) : -((-diff - 1) / clk.period_qpc);
                int64_t target = clk.anchor_qpc + (k * clk.period_qpc);
                if ((target - now) < (clk.period_qpc / 4)) {
                    target += clk.period_qpc;
                }
                pacer_next_qpc_ = target;
            } else {
                pacer_next_qpc_ = now + clk.period_qpc;
            }
            return;
        }

        int64_t next = pacer_next_qpc_ + clk.period_qpc;
        if (clk.locked) {
            int64_t rem = (next - clk.anchor_qpc) % clk.period_qpc;
            if (rem < 0) rem += clk.period_qpc;
            const int64_t err = (rem <= (clk.period_qpc / 2)) ? -rem : (clk.period_qpc - rem);
            const int64_t max_step = std::max<int64_t>(1, clk.period_qpc / 16);
            next += std::clamp(err / 4, -max_step, max_step);
        }
        pacer_next_qpc_ = next;
    }

    /// Sleeps via a high-res waitable timer + `MsgWaitForMultipleObjectsEx` (staying immediately
    /// responsive to mouse/key/cancel input) until ~1 ms before `pacer_next_qpc_`, then finishes
    /// with a short QPC spin so `Present1(0, 0)` lands cleanly in DWM's safe window every frame.
    bool wait_until_pacer_tick() {
        const auto drain_messages = [&] -> bool {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    PostQuitMessage(static_cast<int>(msg.wParam));
                    return false;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (monitors_.empty()) return false;
            }
            return true;
        };

        const int64_t freq = qpc_freq();
        const int64_t period = (pacer_period_qpc_ > 0) ? pacer_period_qpc_ : (freq / 60);
        const int64_t spin_margin = std::min<int64_t>(freq / 1000, period / 3); // up to 1.0 ms
        const int64_t sleep_until = pacer_next_qpc_ - spin_margin;

        const int64_t now0 = qpc_now();
        if (now0 < sleep_until && pacer_timer_) {
            const int64_t rem_qpc = sleep_until - now0;
            const int64_t rem_100ns = std::max<int64_t>(
                1, static_cast<int64_t>((static_cast<double>(rem_qpc) * 10'000'000.0) / static_cast<double>(freq)));
            LARGE_INTEGER due{};
            due.QuadPart = -rem_100ns;
            if (SetWaitableTimer(pacer_timer_, &due, 0, nullptr, nullptr, FALSE)) {
                while (qpc_now() < sleep_until) {
                    const DWORD rc = MsgWaitForMultipleObjectsEx(1u, &pacer_timer_, 10u, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                    if (rc == WAIT_OBJECT_0 + 1u) {
                        if (!drain_messages()) return false;
                    } else {
                        break;
                    }
                }
            }
        }

        while (qpc_now() < pacer_next_qpc_) {
            YieldProcessor();
        }
        return drain_messages();
    }

    void schedule_all() {
        visible_handles_mask_ = compute_visible_handles_mask();
        for (const auto& m : monitors_) {
            m->full_dirty = true;
            m->pending_dirty.clear();
            m->needs_present = true;
        }
        loupe_dirty_ = false;
    }

    static void schedule_monitor(MonitorWindow& mw, bool force_full = false) noexcept {
        if (force_full) {
            mw.full_dirty = true;
            mw.pending_dirty.clear();
        }
        mw.needs_present = true;
    }

    void schedule_loupe_monitors() noexcept {
        loupe_dirty_ = true;
    }

    void schedule_vrect_dirty(const RECT& vrect) {
        const RECT clipped = rect_intersect(vrect, selection_);
        if (!rect_valid(clipped)) return;
        for (const auto& m : monitors_) {
            const RECT mr = rect_intersect(clipped, m->info.rect);
            if (!rect_valid(mr)) continue;
            const float inv_s = 1.0f / m->target.scale();
            const auto mon_x = static_cast<float>(m->info.rect.left);
            const auto mon_y = static_cast<float>(m->info.rect.top);
            m->pending_dirty.push_back(D2D1::RectF(
                (static_cast<float>(mr.left) - mon_x) * inv_s,
                (static_cast<float>(mr.top) - mon_y) * inv_s,
                (static_cast<float>(mr.right) - mon_x) * inv_s,
                (static_cast<float>(mr.bottom) - mon_y) * inv_s));
            m->needs_present = true;
        }
    }

    void queue_loupe_dirty_rects(MonitorWindow& mw) const {
        const LoupeRects lr = compute_loupe_rects(mw);
        const bool had_any = mw.last_reticle_dirty.has_value() || mw.last_loupe_dirty.has_value() ||
                             mw.last_hint_dirty.has_value() || mw.last_crosshair_v_dirty.has_value() ||
                             mw.last_crosshair_h_dirty.has_value();
        const bool has_any = lr.reticle.has_value() || lr.card.has_value() || lr.hint.has_value() ||
                             lr.crosshair_v.has_value() || lr.crosshair_h.has_value();
        if (!had_any && !has_any && mw.pending_dirty.empty() && !mw.full_dirty) return;

        if (!mw.full_dirty) {
            if (mw.last_reticle_dirty) mw.pending_dirty.push_back(*mw.last_reticle_dirty);
            if (mw.last_loupe_dirty) mw.pending_dirty.push_back(*mw.last_loupe_dirty);
            if (lr.reticle) mw.pending_dirty.push_back(*lr.reticle);
            if (lr.card) mw.pending_dirty.push_back(*lr.card);
            if (mw.last_crosshair_v_dirty) mw.pending_dirty.push_back(*mw.last_crosshair_v_dirty);
            if (mw.last_crosshair_h_dirty) mw.pending_dirty.push_back(*mw.last_crosshair_h_dirty);
            if (lr.crosshair_v) mw.pending_dirty.push_back(*lr.crosshair_v);
            if (lr.crosshair_h) mw.pending_dirty.push_back(*lr.crosshair_h);
            const bool hint_changed = (lr.hint.has_value() != mw.last_hint_dirty.has_value()) ||
                                      (lr.hint && mw.last_hint_dirty && !rect_equal(*lr.hint, *mw.last_hint_dirty));
            if (hint_changed) {
                if (mw.last_hint_dirty) mw.pending_dirty.push_back(*mw.last_hint_dirty);
                if (lr.hint) mw.pending_dirty.push_back(*lr.hint);
            }
        }
        mw.needs_present = true;
    }

    [[nodiscard]] LoupeRects compute_loupe_rects(const MonitorWindow& mw) const noexcept {
        LoupeRects out;
        const D2D1_SIZE_F sz = mw.target.size();
        const float inv_s = 1.0f / mw.target.scale();

        if (should_show_crosshairs()) {
            if (cursor_vpt_.x >= mw.info.rect.left && cursor_vpt_.x < mw.info.rect.right) {
                const float lx = (static_cast<float>(cursor_vpt_.x - mw.info.rect.left) + 0.5f) * inv_s;
                out.crosshair_v = D2D1::RectF(lx - 2.0f, 0.0f, lx + 2.0f, sz.height);
            }
            if (cursor_vpt_.y >= mw.info.rect.top && cursor_vpt_.y < mw.info.rect.bottom) {
                const float ly = (static_cast<float>(cursor_vpt_.y - mw.info.rect.top) + 0.5f) * inv_s;
                out.crosshair_h = D2D1::RectF(0.0f, ly - 2.0f, sz.width, ly + 2.0f);
            }
        }

        if (!should_show_loupe(mw)) return out;

        const bool is_cp = (mode_ == OverlayMode::ColorPicker);
        const bool is_drop = (mode_ == OverlayMode::Screenshot && annotation_dropper_active_ &&
                              drag_kind_ == DragKind::None && hover_id_ == IdNone);
        const float cx = (static_cast<float>(cursor_vpt_.x) - static_cast<float>(mw.info.rect.left)) * inv_s;
        const float cy = (static_cast<float>(cursor_vpt_.y) - static_cast<float>(mw.info.rect.top)) * inv_s;
        if (is_cp || is_drop) {
            const float px_dip = std::max(1.0f, inv_s);
            out.reticle = D2D1::RectF(cx - px_dip - 3.0f, cy - px_dip - 3.0f, cx + (px_dip * 2.0f) + 3.0f, cy + (px_dip * 2.0f) + 3.0f);
        }

        constexpr float card_w = 189.0f;
        constexpr float card_h = 231.0f;
        float lx = cx + 22.0f;
        float ly = cy + 22.0f;
        if (lx + card_w > sz.width - 10.0f) lx = cx - card_w - 22.0f;
        if (ly + card_h > sz.height - 10.0f) ly = cy - card_h - 22.0f;
        lx = std::clamp(lx, 10.0f, std::max(10.0f, sz.width - card_w - 10.0f));
        ly = std::clamp(ly, 10.0f, std::max(10.0f, sz.height - card_h - 10.0f));
        out.card = D2D1::RectF(lx - 10.0f, ly - 5.0f, lx + card_w + 10.0f, ly + card_h + 15.0f);

        if (is_cp) {
            const float hy = (cy < 96.0f) ? (sz.height - 50.0f) : 16.0f;
            out.hint = D2D1::RectF(0.0f, hy - 6.0f, sz.width, hy + 46.0f);
        }
        return out;
    }

    static void queue_hit_dirty(const MonitorWindow& mw, int id, int idx, std::vector<D2D1_RECT_F>& out) {
        if (id == IdNone) return;
        for (const Hit& h : mw.hits) {
            if (h.id == id && h.index == idx) {
                out.push_back(D2D1::RectF(h.r.left - 4.0f, h.r.top - 4.0f, h.r.right + 4.0f, h.r.bottom + 4.0f));
            }
        }
    }

    void render_all() {
        visible_handles_mask_ = compute_visible_handles_mask();
        for (const auto& m : monitors_) {
            m->full_dirty = true;
            m->pending_dirty.clear();
            (void)render_monitor(*m, true);
        }
    }

    bool render_monitor(MonitorWindow& mw, bool force_full = false,
                        WindowTarget::PresentMode present_mode = WindowTarget::PresentMode::Immediate,
                        bool keepalive = false) {
        if (!mw.target.ready()) return false;
        const bool show_toolbar = has_selection_ && (drag_kind_ != DragKind::Creating) && (mw.index == toolbar_monitor_index());
        const bool request_full = force_full || mw.full_dirty;

        std::optional<D2D1_RECT_F> curr_tip_dirty;
        if (mw.hwnd == tooltip_hwnd_ && open_dropdown_ == AudioDropdown::None &&
            !color_picker_open_ && drag_kind_ == DragKind::None && tooltip_.visible()) {
            const TooltipLayout tl = measure_tooltip_layout(sh_.fonts, mw.target.size(), tooltip_.anchor, tooltip_.title, tooltip_.subtitle);
            if (tl.valid) curr_tip_dirty = tl.dirty;
        }
        if (!request_full) {
            if (curr_tip_dirty && (tooltip_.alpha.active() || mw.last_tooltip_revision != tooltip_.revision ||
                                   !mw.last_tooltip_dirty || !rect_equal(*mw.last_tooltip_dirty, *curr_tip_dirty))) {
                mw.pending_dirty.push_back(*curr_tip_dirty);
            }
            if (mw.last_tooltip_dirty && (!curr_tip_dirty || !rect_equal(*mw.last_tooltip_dirty, *curr_tip_dirty))) {
                mw.pending_dirty.push_back(*mw.last_tooltip_dirty);
            }
            if (mw.pending_dirty.empty()) {
                if (!keepalive) return false;
                mw.pending_dirty.push_back(D2D1::RectF(0.0f, 0.0f, 1.0f, 1.0f));
            }
        } else {
            mw.pending_dirty.clear();
        }

        // Warm the 256x256 CPU pixel tile outside D2D BeginDraw/EndDraw when the loupe will render.
        if (should_show_loupe(mw)) {
            ensure_loupe_tile_cached(cursor_vpt_);
        }

        const bool ok = mw.target.render_frame(request_full, mw.pending_dirty, present_mode,
                                               [&](std::optional<D2D1_RECT_F> clip, bool full_frame) {
            std::vector<Hit>& target_hits = full_frame ? mw.hits : mw.scratch_hits;
            target_hits.clear();
            Canvas cv{mw.target, sh_.fonts, target_hits, default_theme(), clip};
            draw_monitor(mw, cv, show_toolbar);
        });
        if (ok) {
            if (mw.hwnd) ValidateRect(mw.hwnd, nullptr);
            if (mw.last_present_qpc == 0) {
                mw.last_present_qpc = qpc_now();
            }
            mw.full_dirty = false;
            mw.needs_present = false;
            mw.pending_dirty.clear();
            mw.last_tooltip_dirty = curr_tip_dirty;
            mw.last_tooltip_revision = curr_tip_dirty ? tooltip_.revision : 0;
            const LoupeRects lr = compute_loupe_rects(mw);
            mw.last_reticle_dirty = lr.reticle;
            mw.last_loupe_dirty = lr.card;
            mw.last_hint_dirty = lr.hint;
            mw.last_crosshair_v_dirty = lr.crosshair_v;
            mw.last_crosshair_h_dirty = lr.crosshair_h;
        }
        return ok;
    }

    void draw_monitor(MonitorWindow& mw, Canvas& cv, bool show_toolbar) {
        const D2D1_SIZE_F sz = mw.target.size();
        const float s = mw.target.scale();
        const float inv_s = 1.0f / s;
        const auto mon_x = static_cast<float>(mw.info.rect.left);
        const auto mon_y = static_cast<float>(mw.info.rect.top);

        // 1. Frozen desktop background (1:1 crisp pixels; sub-rect blit on partial dirty frames)
        if (mw.frozen_bmp) {
            if (const auto clip = cv.dirty_clip()) {
                const D2D1_RECT_F sub = D2D1::RectF(
                    std::clamp(clip->left, 0.0f, sz.width),
                    std::clamp(clip->top, 0.0f, sz.height),
                    std::clamp(clip->right, 0.0f, sz.width),
                    std::clamp(clip->bottom, 0.0f, sz.height));
                if (sub.right > sub.left && sub.bottom > sub.top) {
                    cv.dc()->DrawBitmap(mw.frozen_bmp.get(), &sub, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &sub);
                }
            } else {
                cv.dc()->DrawBitmap(mw.frozen_bmp.get(), D2D1::RectF(0.0f, 0.0f, sz.width, sz.height), 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            }
        }

        if (mode_ == OverlayMode::ColorPicker) {
            const bool cursor_here = rect_contains_pt(mw.info.rect, cursor_vpt_);
            if (cursor_here) {
                const std::wstring_view hint = L"Click to copy #HEX  •  Arrow keys to nudge  •  Esc to cancel";
                const float hw = std::min(sz.width - 32.0f, cv.measure(hint, Font::SmallSemi) + 28.0f);
                const float cy_dip = (static_cast<float>(cursor_vpt_.y) - mon_y) * inv_s;
                const float hy = (cy_dip < 96.0f) ? (sz.height - 50.0f) : 16.0f;
                const D2D1_RECT_F hr = rect((sz.width - hw) * 0.5f, hy, hw, 34.0f);
                cv.shadow(hr, 17.0f, 8.0f, 0.35f);
                cv.fill_round(hr, 17.0f, with_alpha(cv.theme().surface, 0.94f));
                cv.stroke_round(hr, 17.0f, with_alpha(cv.theme().outline_variant, 0.85f));
                cv.text(hint, hr, Font::SmallSemi, cv.theme().on_surface, Align::Center);

                draw_color_loupe(mw, cv);
            }
            return;
        }

        if (mode_ == OverlayMode::RecordMonitor) {
            const bool hovered = (hovered_monitor_idx_ == mw.index);
            if (!hovered) {
                cv.fill(D2D1::RectF(0.0f, 0.0f, sz.width, sz.height), hex(0x09080c, 0.56f));
            } else {
                cv.fill(D2D1::RectF(0.0f, 0.0f, sz.width, sz.height), hex(0xff5c5c, 0.04f));
                const bool thin = sh_.settings.thin_selection_border;
                const float border_w = thin ? inv_s : 4.0f;
                cv.stroke(D2D1::RectF(0.0f, 0.0f, sz.width, sz.height), hex(0xff5c5c, 0.95f), border_w,
                          thin ? thin_border_dash_stroke_.get() : nullptr);
            }

            if (hovered || (hovered_monitor_idx_ >= monitors_.size() && mw.info.primary)) {
                FixedWString<96> hint{L"Click a monitor to start full-screen recording  •  Press 1–"};
                hint.append(to_fixed_wstr<8>(std::min<size_t>(monitors_.size(), 9u)));
                hint.append(L" or Enter  •  Esc to cancel");
                const float hw = std::min(sz.width - 32.0f, cv.measure(hint, Font::SmallSemi) + 28.0f);
                const D2D1_RECT_F hr = rect((sz.width - hw) * 0.5f, 18.0f, hw, 34.0f);
                cv.shadow(hr, 17.0f, 8.0f, 0.35f);
                cv.fill_round(hr, 17.0f, with_alpha(cv.theme().surface, 0.95f));
                cv.stroke_round(hr, 17.0f, with_alpha(cv.theme().outline_variant, 0.85f));
                cv.text(hint, hr, Font::SmallSemi, cv.theme().on_surface, Align::Center);
            }

            const float card_w = std::min(sz.width - 32.0f, 320.0f);
            constexpr float card_h = 114.0f;
            const D2D1_RECT_F card = rect((sz.width - card_w) * 0.5f, (sz.height - card_h) * 0.5f, card_w, card_h);
            cv.shadow(card, 14.0f, 14.0f, hovered ? 0.52f : 0.35f);
            cv.fill_round(card, 14.0f, with_alpha(cv.theme().surface, hovered ? 0.96f : 0.88f));
            cv.stroke_round(card, 14.0f, hovered ? hex(0xff5c5c, 0.92f) : with_alpha(cv.theme().outline_variant, 0.8f), hovered ? 2.0f : 1.0f);

            FixedWString<64> title{L"Display "};
            title.append(to_fixed_wstr<8>(mw.index + 1));
            if (mw.info.primary) title.append(L"  •  Primary");

            const int mw_px = mw.info.rect.right - mw.info.rect.left;
            const int mh_px = mw.info.rect.bottom - mw.info.rect.top;
            const auto scale_pct = static_cast<uint32_t>(std::lround((static_cast<double>(mw.info.dpi) * 100.0) / 96.0));
            FixedWString<64> res;
            res.assign(to_fixed_wstr<16>(mw_px));
            res.append(L" × ");
            res.append(to_fixed_wstr<16>(mh_px));
            if (scale_pct != 100u) {
                res.append(L"  •  ");
                res.append(to_fixed_wstr<8>(scale_pct));
                res.push_back(L'%');
            }

            cv.icon(glyph::monitor, rect(card.left, card.top + 14.0f, card_w, 24.0f),
                    hovered ? hex(0xff5c5c) : cv.theme().on_surface_variant, Font::IconLarge);
            cv.text(title, rect(card.left + 14.0f, card.top + 40.0f, card_w - 28.0f, 24.0f),
                    Font::Large, cv.theme().on_surface, Align::Center);
            cv.text(res, rect(card.left + 14.0f, card.top + 64.0f, card_w - 28.0f, 20.0f),
                    Font::MonoSmall, cv.theme().on_surface_variant, Align::Center);

            FixedWString<64> action;
            if (hovered) {
                action.assign(L"Click to record  (stops from tray)");
            } else {
                action.assign(L"Click or press ");
                action.append(to_fixed_wstr<8>(mw.index + 1));
                action.append(L" to record");
            }
            cv.text(action, rect(card.left + 14.0f, card.top + 86.0f, card_w - 28.0f, 18.0f),
                    Font::SmallSemi, hovered ? hex(0xff5c5c) : cv.theme().outline, Align::Center);
            return;
        }

        // Determine active spotlight rect (either selected region or hover snap target)
        const std::optional<RECT> spot = has_selection_ ? std::optional<RECT>{selection_} : hover_snap_;

        // 2. Dimmed scrim outside the spotlight region
        const D2D1_COLOR_F scrim_col = hex(0x09080c, 0.56f);
        if (spot && rect_valid(*spot)) {
            const D2D1_RECT_F sr = D2D1::RectF(
                (static_cast<float>(spot->left) - mon_x) * inv_s,
                (static_cast<float>(spot->top) - mon_y) * inv_s,
                (static_cast<float>(spot->right) - mon_x) * inv_s,
                (static_cast<float>(spot->bottom) - mon_y) * inv_s);
            const D2D1_RECT_F cl = D2D1::RectF(
                std::clamp(sr.left, 0.0f, sz.width),
                std::clamp(sr.top, 0.0f, sz.height),
                std::clamp(sr.right, 0.0f, sz.width),
                std::clamp(sr.bottom, 0.0f, sz.height));
            if (cl.right > cl.left && cl.bottom > cl.top) {
                if (cl.top > 0.0f) cv.fill(D2D1::RectF(0.0f, 0.0f, sz.width, cl.top), scrim_col);
                if (cl.bottom < sz.height) cv.fill(D2D1::RectF(0.0f, cl.bottom, sz.width, sz.height), scrim_col);
                if (cl.left > 0.0f) cv.fill(D2D1::RectF(0.0f, cl.top, cl.left, cl.bottom), scrim_col);
                if (cl.right < sz.width) cv.fill(D2D1::RectF(cl.right, cl.top, sz.width, cl.bottom), scrim_col);
            } else {
                cv.fill(D2D1::RectF(0.0f, 0.0f, sz.width, sz.height), scrim_col);
            }

            // 3. Vector annotations clipped inside the selection
            if (has_selection_ && mode_ == OverlayMode::Screenshot && cl.right > cl.left && cl.bottom > cl.top &&
                (!cv.has_dirty_clip() || cv.intersects_clip(cl, 2.0f))) {
                cv.push_clip(cl);
                ID2D1SolidColorBrush* br = mw.target.solid_brush();
                ID2D1Factory* fac = sh_.gfx.d2d_factory();
                for (const Annotation& a : annotations_) {
                    if (cv.has_dirty_clip() && !cv.intersects_clip(annotation_bounds_dip(a, mon_x, mon_y, inv_s), 2.0f)) continue;
                    render_annotation(cv.dc(), fac, br, round_stroke_.get(), a, mon_x, mon_y, s);
                }
                if (active_annotation_ &&
                    (!cv.has_dirty_clip() || cv.intersects_clip(annotation_bounds_dip(*active_annotation_, mon_x, mon_y, inv_s), 2.0f))) {
                    D2D1_RECT_F active_clip = cl;
                    if (const auto dclip = cv.dirty_clip()) {
                        active_clip.left = std::max(active_clip.left, dclip->left);
                        active_clip.top = std::max(active_clip.top, dclip->top);
                        active_clip.right = std::min(active_clip.right, dclip->right);
                        active_clip.bottom = std::min(active_clip.bottom, dclip->bottom);
                    }
                    if (active_clip.right > active_clip.left && active_clip.bottom > active_clip.top) {
                        render_annotation(cv.dc(), fac, br, round_stroke_.get(), *active_annotation_, mon_x, mon_y, s, true, active_clip);
                    }
                }
                cv.pop_clip();
            }

            // 4. Crisp border & resize handles
            const D2D1_COLOR_F accent = (mode_ == OverlayMode::RecordRegion) ? hex(0xff5c5c) : cv.theme().primary;
            const bool thin = sh_.settings.thin_selection_border;
            const float border_w = thin ? inv_s : (has_selection_ ? 2.0f : 1.5f);
            cv.stroke(sr, accent, border_w, thin ? thin_border_dash_stroke_.get() : nullptr);

            const uint8_t handle_mask = compute_visible_handles_mask();
            if (handle_mask != 0u) {
                draw_resize_handles(cv, sr, accent, thin ? std::max(inv_s, 1.0f) : 1.8f, handle_mask);
            }

            // 5. Dimension badge above top-left of selection (on the monitor showing its top-left)
            if (sr.left >= -40.0f && sr.left < sz.width && sr.top >= -40.0f && sr.top < sz.height) {
                const int rw_px = spot->right - spot->left;
                const int rh_px = spot->bottom - spot->top;
                FixedWString<48> badge;
                badge.assign(to_fixed_wstr<16>(rw_px));
                badge.append(L" × ");
                badge.append(to_fixed_wstr<16>(rh_px));
                if (!has_selection_) {
                    badge.append((mode_ == OverlayMode::Screenshot && instant_capture_) ? L"  (click to capture)" : L"  (click to snap)");
                }
                const float bw = cv.measure(badge, Font::MonoSmall) + 16.0f;
                const float bh = 24.0f;
                const float bx = std::clamp(sr.left, 8.0f, std::max(8.0f, sz.width - bw - 8.0f));
                const float by = (sr.top >= bh + 10.0f) ? (sr.top - bh - 6.0f) : std::min(sr.top + 8.0f, sz.height - bh - 8.0f);
                const D2D1_RECT_F br = rect(bx, by, bw, bh);
                cv.fill_round(br, 6.0f, with_alpha(cv.theme().surface_lowest, 0.90f));
                cv.stroke_round(br, 6.0f, with_alpha(accent, 0.65f));
                cv.text(badge, br, Font::MonoSmall, cv.theme().on_surface, Align::Center);
            }
        } else {
            cv.fill(D2D1::RectF(0.0f, 0.0f, sz.width, sz.height), scrim_col);
        }

        // 6. Magnetic snap guide lines when dragging
        if (snap_guide_x_) {
            const float gx = (static_cast<float>(*snap_guide_x_) - mon_x) * inv_s;
            if (gx >= 0.0f && gx <= sz.width) cv.vline(gx, 0.0f, sz.height, with_alpha(cv.theme().mint, 0.85f));
        }
        if (snap_guide_y_) {
            const float gy = (static_cast<float>(*snap_guide_y_) - mon_y) * inv_s;
            if (gy >= 0.0f && gy <= sz.height) cv.hline(0.0f, sz.width, gy, with_alpha(cv.theme().mint, 0.85f));
        }

        // 6b. Full-screen cursor alignment crosshair lines
        if (should_show_crosshairs()) {
            draw_crosshairs(mw, cv);
        }

        // 7. Top hint banner before selection is made (on primary monitor)
        if (!has_selection_ && mw.info.primary) {
            if (mode_ == OverlayMode::RecordRegion) {
                const std::wstring_view hint = sh_.settings.region_snap_enabled
                    ? L"Click a window/element or drag to select recording region  •  Hold Shift to disable snap  •  Esc to cancel"
                    : L"Click a window/element or drag to select recording region  •  Hold Shift to enable snap  •  Esc to cancel";
                const float hw = std::min(sz.width - 32.0f, cv.measure(hint, Font::SmallSemi) + 28.0f);
                const D2D1_RECT_F hr = rect((sz.width - hw) * 0.5f, 16.0f, hw, 34.0f);
                cv.shadow(hr, 17.0f, 8.0f, 0.35f);
                cv.fill_round(hr, 17.0f, with_alpha(cv.theme().surface, 0.94f));
                cv.stroke_round(hr, 17.0f, with_alpha(cv.theme().outline_variant, 0.85f));
                cv.text(hint, hr, Font::SmallSemi, cv.theme().on_surface, Align::Center);
            } else {
                const std::wstring_view hint = instant_capture_
                    ? (sh_.settings.region_snap_enabled
                           ? L"Click a window or drag to capture  •  Hold Shift to disable snap  •  Esc to cancel"
                           : L"Click a window or drag to capture  •  Hold Shift to enable snap  •  Esc to cancel")
                    : (sh_.settings.region_snap_enabled
                           ? L"Click a window or drag to select & edit  •  Hold Shift to disable snap  •  Esc to cancel"
                           : L"Click a window or drag to select & edit  •  Hold Shift to enable snap  •  Esc to cancel");
                const wchar_t* mode_lbl = instant_capture_ ? L"Edit Mode (E)" : L"Instant Mode (E)";
                const wchar_t mode_icon = instant_capture_ ? glyph::pen : glyph::camera;
                const float btn_w = button_width(cv, mode_lbl, true, 114.0f);
                const float text_w = cv.measure(hint, Font::SmallSemi);
                const float hw = std::min(sz.width - 32.0f, 16.0f + text_w + 12.0f + btn_w + 8.0f);
                const float hx = (sz.width - hw) * 0.5f;
                const D2D1_RECT_F hr = rect(hx, 16.0f, hw, 38.0f);
                cv.shadow(hr, 19.0f, 8.0f, 0.35f);
                cv.fill_round(hr, 19.0f, with_alpha(cv.theme().surface, 0.94f));
                cv.stroke_round(hr, 19.0f, with_alpha(cv.theme().outline_variant, 0.85f));
                const float avail_text = std::max(60.0f, hw - btn_w - 34.0f);
                cv.text(hint, rect(hx + 16.0f, hr.top, avail_text, height(hr)), Font::SmallSemi, cv.theme().on_surface);
                draw_button(cv, hover_id_ == IdToggleInstant ? 1.0f : 0.0f,
                            rect(hr.right - btn_w - 6.0f, hr.top + 5.0f, btn_w, 28.0f),
                            mode_icon, mode_lbl, IdToggleInstant, 0, instant_capture_ ? 0 : 1);
            }
        }

        // 8. Floating annotation & capture toolbar
        if (show_toolbar) {
            draw_toolbar(mw, cv, mon_x, mon_y, inv_s);
        }

        // 8b. Live pixel magnifier loupe (eyedropper or region select / corner resize)
        if (should_show_loupe(mw)) {
            const bool show_reticle = (mode_ == OverlayMode::ColorPicker) ||
                                      (mode_ == OverlayMode::Screenshot && annotation_dropper_active_ &&
                                       drag_kind_ == DragKind::None && hover_id_ == IdNone);
            draw_color_loupe(mw, cv, show_reticle);
        }

        // 9. Floating hover tooltip (topmost above toolbar)
        if (mw.hwnd == tooltip_hwnd_ && open_dropdown_ == AudioDropdown::None && !color_picker_open_ && drag_kind_ == DragKind::None) {
            draw_tooltip(cv, sz, tooltip_.anchor, tooltip_.title, tooltip_.subtitle, tooltip_.alpha.value);
        }
    }

    [[nodiscard]] bool has_tooltip(int id, int idx) const noexcept {
        if (open_dropdown_ != AudioDropdown::None || color_picker_open_) return false;
        switch (id) {
            case IdUndo:
            case IdRedo:
            case IdClear:
            case IdCapture:
            case IdCancel:
            case IdToggleInstant:
            case IdColorPicker:
            case IdColorDropper:
            case IdRecDesktopToggle:
            case IdRecDesktopDrop:
            case IdRecMicToggle:
            case IdRecMicDrop:
            case IdRecFmtQuick:
                return true;
            case IdTool:
                return idx >= 0 && idx < 7;
            case IdColor:
                return idx >= 0 && std::cmp_less(idx, PALETTE.size());
            case IdThick:
                return idx >= 0 && std::cmp_less(idx, THICKNESSES.size());
            default:
                return false;
        }
    }

    bool build_tooltip(int id, int idx, std::wstring& title, std::wstring& subtitle) const {
        title.clear();
        subtitle.clear();
        if (open_dropdown_ != AudioDropdown::None || color_picker_open_) return false;
        switch (id) {
            case IdToggleInstant:
                if (instant_capture_) {
                    title = L"Switch to Edit Mode (E)";
                    subtitle = L"Adjust region & annotate before saving";
                } else {
                    title = L"Switch to Instant Mode (E)";
                    subtitle = L"Capture immediately on click or drag release";
                }
                return true;
            case IdTool: {
                switch (static_cast<DrawTool>(idx)) {
                    case DrawTool::Select:
                        title = L"Select & Resize";
                        subtitle = L"Move or resize the capture region";
                        return true;
                    case DrawTool::Pen:
                        title = L"Pen";
                        subtitle = L"Freehand draw  •  Scroll to change size";
                        return true;
                    case DrawTool::Highlighter:
                        title = L"Highlighter";
                        subtitle = L"Translucent marker  •  Scroll to change size";
                        return true;
                    case DrawTool::Rect:
                        title = L"Rectangle";
                        subtitle = L"Drag to draw outline  •  Scroll to change size";
                        return true;
                    case DrawTool::Ellipse:
                        title = L"Oval / Ellipse";
                        subtitle = L"Drag to draw outline  •  Scroll to change size";
                        return true;
                    case DrawTool::Line:
                        title = L"Line";
                        subtitle = L"Drag to draw straight line  •  Scroll to change size";
                        return true;
                    case DrawTool::Arrow:
                        title = L"Arrow";
                        subtitle = L"Drag to draw arrow  •  Scroll to change size";
                        return true;
                    default:
                        return false;
                }
            }
            case IdUndo: title = L"Undo (Ctrl+Z)"; return true;
            case IdRedo: title = L"Redo (Ctrl+Y / Ctrl+Shift+Z)"; return true;
            case IdClear: title = L"Clear all annotations"; return true;
            case IdColorPicker:
                title = L"Custom color picker";
                subtitle = std::wstring{format_hex_rgb(u32_to_rgb(current_color_rgb_)).view()};
                return true;
            case IdColorDropper:
                title = annotation_dropper_active_ ? L"Cancel color dropper (Esc)" : L"Pick color from screen";
                subtitle = L"Click any pixel on screen to use its color";
                return true;
            case IdCapture:
                if (mode_ == OverlayMode::RecordRegion) {
                    title = L"Start recording (Enter)";
                } else {
                    title = L"Save screenshot (Enter)";
                    subtitle = L"Or double-click inside the selection";
                }
                return true;
            case IdCancel: title = L"Cancel (Esc)"; return true;
            case IdColor: {
                static constexpr std::array<const wchar_t*, 8> names = {
                    L"Red", L"Orange", L"Yellow", L"Green", L"Teal", L"Blue", L"White", L"Dark ink",
                };
                if (idx >= 0 && std::cmp_less(idx, names.size())) {
                    title = names[static_cast<size_t>(idx)];
                    return true;
                }
                return false;
            }
            case IdThick: {
                static constexpr std::array<const wchar_t*, 4> names = {
                    L"Thin (2 px)", L"Medium (4 px)", L"Thick (8 px)", L"Extra thick (14 px)",
                };
                if (idx >= 0 && std::cmp_less(idx, names.size())) {
                    title = names[static_cast<size_t>(idx)];
                    subtitle = L"Scroll wheel to adjust";
                    return true;
                }
                return false;
            }
            case IdRecDesktopToggle:
                title = sh_.settings.record_desktop_audio ? L"Mute desktop audio" : L"Record desktop audio";
                return true;
            case IdRecDesktopDrop:
                title = L"Select desktop audio device";
                subtitle = resolve_audio_device_label(sh_.settings.record_desktop_device_id, desktop_devices_, L"Default Output");
                return true;
            case IdRecMicToggle:
                title = sh_.settings.record_mic_audio ? L"Mute microphone" : L"Record microphone audio";
                return true;
            case IdRecMicDrop:
                title = L"Select microphone device";
                subtitle = resolve_audio_device_label(sh_.settings.record_mic_device_id, mic_devices_, L"Default Mic");
                return true;
            case IdRecFmtQuick:
                if (idx == 0) {
                    title = L"Record as MP4 (H.264/HEVC + AAC)";
                } else if (idx == 1) {
                    title = L"Record as WMV (WMV9 + WMA)";
                } else {
                    title = L"Record as animated GIF (no audio)";
                }
                return true;
            default:
                return false;
        }
    }

    void start_tooltip_anim(HWND hwnd) noexcept {
        if (!hwnd) return;
        if (!sh_.sys_prefs.animations_enabled) {
            (void)tooltip_.step(10.0f);
            return;
        }
        last_tooltip_anim_ = std::chrono::steady_clock::now();
        SetTimer(hwnd, TIMER_TOOLTIP_ANIM, usylibpp::ui::refresh_timer_interval_ms(hwnd), nullptr);
    }

    bool dismiss_tooltip() noexcept {
        const bool was_vis = tooltip_.visible();
        if (tooltip_hwnd_) {
            KillTimer(tooltip_hwnd_, TIMER_TOOLTIP);
            KillTimer(tooltip_hwnd_, TIMER_TOOLTIP_ANIM);
        }
        tooltip_.clear(nullptr, 0, false);
        return was_vis;
    }

    static void draw_resize_handles(Canvas& cv, D2D1_RECT_F sr, D2D1_COLOR_F accent, float stroke_w = 1.8f, uint8_t mask = 0xFFu) noexcept {
        const float mx = (sr.left + sr.right) * 0.5f;
        const float my = (sr.top + sr.bottom) * 0.5f;
        const std::array<D2D1_POINT_2F, 8> pts = {{
            {.x = sr.left, .y = sr.top}, {.x = mx, .y = sr.top}, {.x = sr.right, .y = sr.top}, {.x = sr.right, .y = my},
            {.x = sr.right, .y = sr.bottom}, {.x = mx, .y = sr.bottom}, {.x = sr.left, .y = sr.bottom}, {.x = sr.left, .y = my},
        },};
        for (size_t i = 0; i < pts.size(); ++i) {
            if ((mask & (1u << i)) == 0u) continue;
            cv.fill_circle(pts[i], 4.5f, cv.theme().surface_lowest);
            cv.stroke_circle(pts[i], 4.5f, accent, stroke_w);
        }
    }

    void draw_toolbar(MonitorWindow& mw, Canvas& cv, float mon_x, float mon_y, float inv_s) {
        const D2D1_SIZE_F sz = mw.target.size();
        const D2D1_RECT_F sr = D2D1::RectF(
            (static_cast<float>(selection_.left) - mon_x) * inv_s,
            (static_cast<float>(selection_.top) - mon_y) * inv_s,
            (static_cast<float>(selection_.right) - mon_x) * inv_s,
            (static_cast<float>(selection_.bottom) - mon_y) * inv_s);

        if (mode_ == OverlayMode::RecordRegion) {
            const RecordFormat fmt = sh_.settings.resolved_record_format();
            const bool audio_supported = record_format_supports_audio(fmt);
            const float rec_w = button_width(cv, L"Start Recording", true, 148.0f);
            const float cancel_w = button_width(cv, L"Cancel", true, 88.0f);
            const float pad = 12.0f;
            const float toggle_w = 108.0f;
            const float tw = std::min(sz.width - 24.0f, 460.0f);
            const float th = audio_supported ? 174.0f : 98.0f;
            const float tx = std::clamp(((sr.left + sr.right) * 0.5f) - (tw * 0.5f), 12.0f, std::max(12.0f, sz.width - tw - 12.0f));
            float ty = sr.bottom + 12.0f;
            if (ty + th > sz.height - 12.0f) ty = sr.top - th - 12.0f;
            ty = std::clamp(ty, 12.0f, std::max(12.0f, sz.height - th - 12.0f));

            const D2D1_RECT_F bar = rect(tx, ty, tw, th);
            cv.shadow(bar, 12.0f, 10.0f, 0.45f);
            cv.fill_round(bar, 12.0f, with_alpha(cv.theme().surface, 0.96f));
            cv.stroke_round(bar, 12.0f, cv.theme().outline_variant);

            const float inner_w = tw - (pad * 2.0f);

            // Row 0: Quick Format switch + live recording spec summary
            const float y0 = ty + 10.0f;
            static constexpr std::array<const wchar_t*, 3> fmt_lbls = {L"MP4", L"WMV", L"GIF"};
            float fx = tx + pad;
            for (int fi = 0; fi < 3; ++fi) {
                const bool active = (static_cast<int>(fmt) == fi);
                draw_button(cv, (hover_id_ == IdRecFmtQuick && hover_idx_ == fi) ? 1.0f : 0.0f,
                            rect(fx, y0, 52.0f, 28.0f), 0, fmt_lbls[static_cast<size_t>(fi)],
                            IdRecFmtQuick, fi, active ? 1 : 0);
                fx += 58.0f;
            }
            const float spec_l = fx + 4.0f;
            const float spec_r = tx + tw - pad;
            if (spec_r - spec_l >= 60.0f) {
                const FixedWString<80> spec = format_recording_spec_summary(
                    fmt, sh_.settings.resolved_record_codec(), sh_.settings.resolved_rate_control(),
                    sh_.settings.record_fps, sh_.settings.record_bitrate_mbps, sh_.settings.record_quality,
                    sh_.settings.record_scale_pct, sh_.settings.record_gif_colors);
                cv.text(spec, D2D1::RectF(spec_l, y0, spec_r, y0 + 28.0f), Font::Caption, cv.theme().on_surface_variant, Align::Right);
            }

            D2D1_RECT_F desk_drop{};
            D2D1_RECT_F mic_drop{};
            float div_y = y0 + 36.0f;

            if (audio_supported) {
                const float drop_w = std::max(110.0f, inner_w - toggle_w - 8.0f);
                const float drop_x = tx + pad + toggle_w + 8.0f;

                // Row 1: Desktop audio toggle + output device dropdown
                const float y1 = y0 + 36.0f;
                const bool desk_on = sh_.settings.record_desktop_audio;
                draw_button(cv, hover_id_ == IdRecDesktopToggle ? 1.0f : 0.0f,
                            rect(tx + pad, y1, toggle_w, 32.0f),
                            desk_on ? glyph::volume : glyph::mute, L"Desktop",
                            IdRecDesktopToggle, 0, desk_on ? 1 : 0);
                desk_drop = rect(drop_x, y1, drop_w, 32.0f);
                const std::wstring desk_lbl = resolve_audio_device_label(sh_.settings.record_desktop_device_id, desktop_devices_, L"Default Output");
                draw_dropdown_field(cv, hover_id_ == IdRecDesktopDrop ? 1.0f : 0.0f, desk_drop, desk_lbl,
                                    open_dropdown_ == AudioDropdown::Desktop, desk_on && !desktop_devices_.empty(),
                                    desktop_devices_.empty() ? IdNone : IdRecDesktopDrop);

                // Row 2: Microphone toggle + input device dropdown
                const float y2 = y1 + 38.0f;
                const bool mic_on = sh_.settings.record_mic_audio;
                draw_button(cv, hover_id_ == IdRecMicToggle ? 1.0f : 0.0f,
                            rect(tx + pad, y2, toggle_w, 32.0f),
                            mic_on ? glyph::mic : glyph::mute, L"Mic",
                            IdRecMicToggle, 0, mic_on ? 1 : 0);
                mic_drop = rect(drop_x, y2, drop_w, 32.0f);
                const std::wstring mic_lbl = resolve_audio_device_label(sh_.settings.record_mic_device_id, mic_devices_, L"Default Mic");
                draw_dropdown_field(cv, hover_id_ == IdRecMicDrop ? 1.0f : 0.0f, mic_drop, mic_lbl,
                                    open_dropdown_ == AudioDropdown::Mic, mic_on && !mic_devices_.empty(),
                                    mic_devices_.empty() ? IdNone : IdRecMicDrop);
                div_y = y2 + 40.0f;
            }

            // Divider + Final row: Start Recording + Cancel
            cv.hline(tx + pad, tx + tw - pad, div_y, with_alpha(cv.theme().outline_variant, 0.55f));
            const float y3 = div_y + 8.0f;
            draw_button(cv, hover_id_ == IdCapture ? 1.0f : 0.0f, rect(tx + pad, y3, rec_w, 32.0f),
                        glyph::video, L"Start Recording", IdCapture, 0, 2);
            if (!audio_supported) {
                const float mid_l = tx + pad + rec_w + 8.0f;
                const float mid_r = tx + tw - pad - cancel_w - 8.0f;
                if (mid_r - mid_l >= 60.0f) {
                    cv.text(L"No audio (GIF)", D2D1::RectF(mid_l, y3, mid_r, y3 + 32.0f), Font::Caption, cv.theme().outline, Align::Center);
                }
            }
            draw_button(cv, hover_id_ == IdCancel ? 1.0f : 0.0f, rect(tx + tw - pad - cancel_w, y3, cancel_w, 32.0f),
                        glyph::close, L"Cancel", IdCancel, 0, 3);

            // Open audio device dropdown popup (rendered last so it wins hit-testing)
            if (audio_supported && open_dropdown_ != AudioDropdown::None) {
                const bool is_desk = (open_dropdown_ == AudioDropdown::Desktop);
                const auto& devs = is_desk ? desktop_devices_ : mic_devices_;
                const std::string& cur_id = is_desk ? sh_.settings.record_desktop_device_id : sh_.settings.record_mic_device_id;
                std::vector<DropdownOption> opts;
                opts.reserve(devs.size() + 1);
                opts.push_back({
                    .label = resolve_audio_device_label("", devs, L"System Default"),
                    .selected = cur_id.empty(),
                    .index = -1,
                });
                for (size_t i = 0; i < devs.size(); ++i) {
                    opts.push_back({
                        .label = devs[i].name,
                        .selected = (!cur_id.empty() && cur_id == devs[i].id),
                        .index = static_cast<int>(i),
                    });
                }
                draw_dropdown_popup(cv, is_desk ? desk_drop : mic_drop, sz, opts, IdRecDropdownItem, hover_id_, hover_idx_);
            }
            return;
        }

        // Screenshot mode: 2-row compact toolbar (Row 1: Tools + Undo/Redo/Clear + Capture/Cancel, Row 2: Colors + Thickness)
        struct ToolBtn { DrawTool tool; wchar_t icon; const wchar_t* label; };
        static constexpr std::array<ToolBtn, 7> tools = {{
            {.tool = DrawTool::Select, .icon = glyph::cursor, .label = L""},
            {.tool = DrawTool::Pen, .icon = glyph::pen, .label = L""},
            {.tool = DrawTool::Highlighter, .icon = glyph::highlighter, .label = L""},
            {.tool = DrawTool::Rect, .icon = 0, .label = L"Rect"},
            {.tool = DrawTool::Ellipse, .icon = 0, .label = L"Oval"},
            {.tool = DrawTool::Line, .icon = 0, .label = L"Line"},
            {.tool = DrawTool::Arrow, .icon = 0, .label = L"Arrow"},
        },};

        const bool show_style_row = (tool_ != DrawTool::Select);
        const float cap_w = button_width(cv, L"Capture", true, 96.0f);
        float row1_w = 10.0f;
        for (const auto& tb : tools) row1_w += (tb.label[0] ? 48.0f : 34.0f) + 4.0f;
        row1_w += 10.0f + (32.0f * 3.0f) + (4.0f * 2.0f) + 10.0f + cap_w + 6.0f + 34.0f + 10.0f;
        const float row2_w = 14.0f + (static_cast<float>(PALETTE.size()) * 28.0f) + 4.0f + 30.0f + 4.0f + 30.0f + 18.0f + (static_cast<float>(THICKNESSES.size()) * 34.0f) + 10.0f;

        const float tw = std::min(sz.width - 24.0f, show_style_row ? std::max(row1_w, row2_w) : row1_w);
        const float th = show_style_row ? 88.0f : 48.0f;
        const float tx = std::clamp(((sr.left + sr.right) * 0.5f) - (tw * 0.5f), 12.0f, std::max(12.0f, sz.width - tw - 12.0f));
        float ty = sr.bottom + 12.0f;
        if (ty + th > sz.height - 12.0f) ty = sr.top - th - 12.0f;
        ty = std::clamp(ty, 12.0f, std::max(12.0f, sz.height - th - 12.0f));

        const D2D1_RECT_F bar = rect(tx, ty, tw, th);
        cv.shadow(bar, 12.0f, 10.0f, 0.45f);
        cv.fill_round(bar, 12.0f, with_alpha(cv.theme().surface, 0.96f));
        cv.stroke_round(bar, 12.0f, cv.theme().outline_variant);

        float x = tx + 10.0f;
        const float y1 = ty + 8.0f;
        for (size_t i = 0; i < tools.size(); ++i) {
            const auto& tb = tools[i];
            const float bw = tb.label[0] ? 48.0f : 34.0f;
            const bool active = (tool_ == tb.tool);
            const float ha = (hover_id_ == IdTool && std::cmp_equal(hover_idx_, i)) ? 1.0f : 0.0f;
            draw_button(cv, ha, rect(x, y1, bw, 32.0f), tb.icon, tb.label, IdTool, static_cast<int>(i), active ? 1 : 3);
            x += bw + 4.0f;
        }

        cv.vline(x + 2.0f, y1 + 4.0f, y1 + 28.0f, with_alpha(cv.theme().outline_variant, 0.7f));
        x += 10.0f;

        draw_button(cv, hover_id_ == IdUndo ? 1.0f : 0.0f, rect(x, y1, 32.0f, 32.0f), glyph::undo, L"", IdUndo, 0, 3);
        x += 36.0f;
        draw_button(cv, hover_id_ == IdRedo ? 1.0f : 0.0f, rect(x, y1, 32.0f, 32.0f), glyph::redo, L"", IdRedo, 0, 3);
        x += 36.0f;
        draw_button(cv, hover_id_ == IdClear ? 1.0f : 0.0f, rect(x, y1, 32.0f, 32.0f), glyph::del, L"", IdClear, 0, 3);
        x += 36.0f;

        cv.vline(x + 2.0f, y1 + 4.0f, y1 + 28.0f, with_alpha(cv.theme().outline_variant, 0.7f));
        x += 10.0f;

        draw_button(cv, hover_id_ == IdCapture ? 1.0f : 0.0f, rect(x, y1, cap_w, 32.0f), glyph::check, L"Capture", IdCapture, 0, 1);
        x += cap_w + 6.0f;
        draw_button(cv, hover_id_ == IdCancel ? 1.0f : 0.0f, rect(x, y1, 34.0f, 32.0f), glyph::close, L"", IdCancel, 0, 3);

        if (show_style_row) {
            const float y2 = ty + 48.0f;
            cv.hline(tx + 10.0f, tx + tw - 10.0f, ty + 44.0f, with_alpha(cv.theme().outline_variant, 0.55f));
            float cx = tx + 14.0f;
            bool in_palette = false;
            for (size_t i = 0; i < PALETTE.size(); ++i) {
                const D2D1_RECT_F sr_col = rect(cx, y2 + 4.0f, 24.0f, 24.0f);
                const D2D1_POINT_2F center{.x = cx + 12.0f, .y = y2 + 16.0f};
                const bool sel = (current_color_rgb_ == PALETTE[i]);
                if (sel) in_palette = true;
                cv.fill_circle(center, sel ? 9.0f : 7.5f, hex(PALETTE[i]));
                cv.stroke_circle(center, sel ? 10.5f : 8.0f, sel ? cv.theme().primary : with_alpha(cv.theme().on_surface, 0.35f), sel ? 2.0f : 1.0f);
                cv.hit(sr_col, IdColor, static_cast<int>(i));
                cx += 28.0f;
            }

            // Custom color picker button + screen color dropper button right next to the base colors
            cx += 4.0f;
            const D2D1_RECT_F pick_r = rect(cx, y2 + 2.0f, 30.0f, 28.0f);
            color_picker_anchor_ = pick_r;
            if (!in_palette) {
                const Rgb8 cur_rgb = u32_to_rgb(current_color_rgb_);
                cv.fill_round(pick_r, 8.0f, hex(current_color_rgb_));
                cv.stroke_round(pick_r, 8.0f, cv.theme().primary, 2.0f);
                cv.icon(glyph::palette, pick_r, is_light_rgb(cur_rgb) ? hex(0x141218) : hex(0xffffff), Font::IconSmall);
                cv.hit(pick_r, IdColorPicker);
            } else {
                draw_button(cv, hover_id_ == IdColorPicker ? 1.0f : 0.0f, pick_r, glyph::palette, L"", IdColorPicker, 0, color_picker_open_ ? 1 : 3);
            }
            cx += 34.0f;

            const D2D1_RECT_F drop_r = rect(cx, y2 + 2.0f, 30.0f, 28.0f);
            draw_button(cv, hover_id_ == IdColorDropper ? 1.0f : 0.0f, drop_r, glyph::eyedropper, L"", IdColorDropper, 0, annotation_dropper_active_ ? 1 : 3);
            cx += 30.0f;

            cv.vline(cx + 6.0f, y2 + 4.0f, y2 + 28.0f, with_alpha(cv.theme().outline_variant, 0.7f));
            cx += 18.0f;

            for (size_t i = 0; i < THICKNESSES.size(); ++i) {
                const D2D1_RECT_F tr = rect(cx, y2 + 2.0f, 30.0f, 28.0f);
                const bool sel = (thick_idx_ == i);
                if (sel) cv.fill_round(tr, 8.0f, cv.theme().primary_container);
                const float r = std::clamp((THICKNESSES[i] * 0.55f) + 1.5f, 2.5f, 8.5f);
                cv.fill_circle({.x = cx + 15.0f, .y = y2 + 16.0f}, r, sel ? cv.theme().on_primary_container : cv.theme().on_surface);
                cv.hit(tr, IdThick, static_cast<int>(i));
                cx += 34.0f;
            }

            if (color_picker_open_) {
                draw_color_picker_popover(mw, cv, bar);
            }
        }
    }

    // ------------------------------------------------------------------------------------------
    // Color Picker Popover & Magnified Screen Color Loupe
    // ------------------------------------------------------------------------------------------

    void ensure_loupe_tile_cached(POINT vpt) const noexcept {
        if (!has_frozen_frame_) return;
        if (rect_valid(loupe_tile_rect_) && rect_contains_pt(loupe_tile_rect_, vpt)) return;

        const MonitorWindow* mon = nullptr;
        for (const auto& m : monitors_) {
            if (m->frozen_tex && rect_contains_pt(m->info.rect, vpt)) {
                mon = m.get();
                break;
            }
        }
        if (!mon) return;

        ID3D11Device* d3d = sh_.gfx.d3d();
        ID3D11DeviceContext* ctx = sh_.gfx.d3d_context();
        if (!d3d || !ctx) return;

        if (!loupe_staging_) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = LOUPE_TILE_SIZE;
            sd.Height = LOUPE_TILE_SIZE;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(d3d->CreateTexture2D(&sd, nullptr, &loupe_staging_)) || !loupe_staging_) return;
        }

        const LONG half_tile = static_cast<LONG>(LOUPE_TILE_SIZE / 2u);
        const RECT tile_rect{
            .left = std::max(mon->info.rect.left, vpt.x - half_tile),
            .top = std::max(mon->info.rect.top, vpt.y - half_tile),
            .right = std::min(mon->info.rect.right, vpt.x + half_tile),
            .bottom = std::min(mon->info.rect.bottom, vpt.y + half_tile),
        };
        if (!rect_valid(tile_rect)) return;

        const auto tw = static_cast<UINT>(tile_rect.right - tile_rect.left);
        const auto th = static_cast<UINT>(tile_rect.bottom - tile_rect.top);
        const auto sx = static_cast<UINT>(tile_rect.left - mon->info.rect.left);
        const auto sy = static_cast<UINT>(tile_rect.top - mon->info.rect.top);
        const D3D11_BOX box{.left = sx, .top = sy, .front = 0, .right = sx + tw, .bottom = sy + th, .back = 1};
        ctx->CopySubresourceRegion(loupe_staging_.get(), 0, 0, 0, 0, mon->frozen_tex.get(), 0, &box);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(loupe_staging_.get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) return;
        try {
            const size_t row_bytes = static_cast<size_t>(tw) * 4u;
            loupe_tile_.resize(row_bytes * th);
            const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
            for (UINT y = 0; y < th; ++y) {
                std::memcpy(loupe_tile_.data() + (static_cast<size_t>(y) * row_bytes),
                            src_base + (static_cast<size_t>(y) * mapped.RowPitch),
                            row_bytes);
            }
            loupe_tile_rect_ = tile_rect;
        } catch (...) {
            loupe_tile_rect_ = {};
        }
        ctx->Unmap(loupe_staging_.get(), 0);
    }

    [[nodiscard]] Rgb8 sample_screen_rgb(POINT vpt) const noexcept {
        if (!has_frozen_frame_) return {};
        ensure_loupe_tile_cached(vpt);
        if (rect_valid(loupe_tile_rect_) && rect_contains_pt(loupe_tile_rect_, vpt)) {
            const auto tw = static_cast<uint32_t>(loupe_tile_rect_.right - loupe_tile_rect_.left);
            const auto th = static_cast<uint32_t>(loupe_tile_rect_.bottom - loupe_tile_rect_.top);
            const int rx = vpt.x - loupe_tile_rect_.left;
            const int ry = vpt.y - loupe_tile_rect_.top;
            if (const auto c = sample_bgra_pixel(loupe_tile_, tw, th, rx, ry)) {
                return *c;
            }
        }
        return {};
    }

    void sync_picker_hsv_from_current() noexcept {
        const Hsv hsv = rgb_to_hsv(u32_to_rgb(current_color_rgb_));
        picker_h_ = hsv.h;
        picker_s_ = hsv.s;
        picker_v_ = hsv.v;
    }

    void set_current_color_rgb(uint32_t rgb) noexcept {
        current_color_rgb_ = rgb & 0xFFFFFFu;
        sync_picker_hsv_from_current();
    }

    void ensure_picker_bitmaps(ID2D1DeviceContext6* dc) noexcept {
        if (!dc) return;
        if (picker_bmp_dc_ != dc) {
            picker_sv_bmp_.reset();
            picker_hue_bmp_.reset();
            picker_sv_bmp_h_ = -1.0f;
            picker_bmp_dc_ = dc;
        }
        const auto props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);

        if (!picker_hue_bmp_) {
            constexpr size_t hw = 256;
            std::array<uint8_t, hw * 4u> buf; // NOLINT(cppcoreguidelines-pro-type-member-init)
            for (size_t x = 0; x < hw; ++x) {
                const Rgb8 c = hsv_to_rgb((static_cast<float>(x) / static_cast<float>(hw - 1)) * 360.0f, 1.0f, 1.0f);
                buf[(x * 4u) + 0u] = c.b;
                buf[(x * 4u) + 1u] = c.g;
                buf[(x * 4u) + 2u] = c.r;
                buf[(x * 4u) + 3u] = 255;
            }
            (void)dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(hw), 1), buf.data(), static_cast<UINT32>(hw * 4u), &props, &picker_hue_bmp_);
        }

        if (!picker_sv_bmp_ || std::abs(picker_sv_bmp_h_ - picker_h_) > 0.05f) {
            constexpr size_t sw = 64;
            constexpr size_t sh = 64;
            std::array<uint8_t, sw * sh * 4u> buf; // NOLINT(cppcoreguidelines-pro-type-member-init)
            for (size_t y = 0; y < sh; ++y) {
                const float v = 1.0f - (static_cast<float>(y) / static_cast<float>(sh - 1));
                for (size_t x = 0; x < sw; ++x) {
                    const float s = static_cast<float>(x) / static_cast<float>(sw - 1);
                    const Rgb8 c = hsv_to_rgb(picker_h_, s, v);
                    const size_t idx = ((y * sw) + x) * 4u;
                    buf[idx + 0u] = c.b;
                    buf[idx + 1u] = c.g;
                    buf[idx + 2u] = c.r;
                    buf[idx + 3u] = 255;
                }
            }
            if (picker_sv_bmp_) {
                if (SUCCEEDED(picker_sv_bmp_->CopyFromMemory(nullptr, buf.data(), static_cast<UINT32>(sw * 4u)))) {
                    picker_sv_bmp_h_ = picker_h_;
                } else {
                    picker_sv_bmp_.reset();
                }
            }
            if (!picker_sv_bmp_) {
                if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(sw), static_cast<UINT32>(sh)), buf.data(), static_cast<UINT32>(sw * 4u), &props, &picker_sv_bmp_))) {
                    picker_sv_bmp_h_ = picker_h_;
                }
            }
        }
    }

    void draw_color_picker_popover(MonitorWindow& mw, Canvas& cv, D2D1_RECT_F toolbar_rect) {
        const D2D1_SIZE_F sz = mw.target.size();
        constexpr float pad = 12.0f;
        constexpr float sv_w = 204.0f;
        constexpr float sv_h = 126.0f;
        constexpr float hue_h = 14.0f;
        constexpr float info_h = 26.0f;
        constexpr float pop_w = sv_w + (pad * 2.0f);
        constexpr float pop_h = pad + sv_h + 10.0f + hue_h + 10.0f + info_h + pad;

        const float anchor_cx = (color_picker_anchor_.left + color_picker_anchor_.right) * 0.5f;
        const float px = std::clamp(anchor_cx - (pop_w * 0.5f), 12.0f, std::max(12.0f, sz.width - pop_w - 12.0f));
        float py = toolbar_rect.bottom + 8.0f;
        if (py + pop_h > sz.height - 12.0f) {
            py = toolbar_rect.top - pop_h - 8.0f;
        }
        py = std::clamp(py, 12.0f, std::max(12.0f, sz.height - pop_h - 12.0f));

        const D2D1_RECT_F panel = rect(px, py, pop_w, pop_h);
        picker_panel_rect_ = panel;
        cv.shadow(panel, 12.0f, 12.0f, 0.50f);
        cv.fill_round(panel, 12.0f, with_alpha(cv.theme().surface, 0.98f));
        cv.stroke_round(panel, 12.0f, cv.theme().outline_variant);
        cv.hit(panel, IdPickerPanel);

        ensure_picker_bitmaps(cv.dc());

        // 2D Saturation / Value square
        const D2D1_RECT_F sv_r = rect(px + pad, py + pad, sv_w, sv_h);
        picker_sv_rect_ = sv_r;
        if (picker_sv_bmp_) {
            cv.dc()->DrawBitmap(picker_sv_bmp_.get(), sv_r, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
        }
        cv.stroke(sv_r, with_alpha(cv.theme().outline_variant, 0.9f), 1.0f);
        const D2D1_POINT_2F sv_pt{
            .x = sv_r.left + (std::clamp(picker_s_, 0.0f, 1.0f) * width(sv_r)),
            .y = sv_r.top + ((1.0f - std::clamp(picker_v_, 0.0f, 1.0f)) * height(sv_r)),
        };
        cv.stroke_circle(sv_pt, 6.0f, hex(0x000000, 0.85f), 2.5f);
        cv.stroke_circle(sv_pt, 6.0f, hex(0xffffff), 1.5f);
        cv.hit(sv_r, IdPickerSV);

        // Horizontal Hue rainbow slider
        const D2D1_RECT_F hue_r = rect(px + pad, sv_r.bottom + 10.0f, sv_w, hue_h);
        picker_hue_rect_ = hue_r;
        if (picker_hue_bmp_) {
            cv.dc()->DrawBitmap(picker_hue_bmp_.get(), hue_r, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
        }
        cv.stroke(hue_r, with_alpha(cv.theme().outline_variant, 0.9f), 1.0f);
        const float hx = hue_r.left + ((std::clamp(picker_h_, 0.0f, 360.0f) / 360.0f) * width(hue_r));
        const D2D1_POINT_2F hue_pt{.x = hx, .y = (hue_r.top + hue_r.bottom) * 0.5f};
        cv.fill_circle(hue_pt, 7.0f, hex(rgb_to_u32(hsv_to_rgb(picker_h_, 1.0f, 1.0f))));
        cv.stroke_circle(hue_pt, 7.5f, hex(0x000000, 0.75f), 2.5f);
        cv.stroke_circle(hue_pt, 7.5f, hex(0xffffff), 1.5f);
        cv.hit(D2D1::RectF(hue_r.left - 4.0f, hue_r.top - 4.0f, hue_r.right + 4.0f, hue_r.bottom + 4.0f), IdPickerHue);

        // Live color swatch + HEX & RGB readout
        const float iy = hue_r.bottom + 10.0f;
        const Rgb8 rgb = u32_to_rgb(current_color_rgb_);
        const D2D1_RECT_F sw_r = rect(px + pad, iy, 28.0f, info_h);
        cv.fill_round(sw_r, 6.0f, hex(current_color_rgb_));
        cv.stroke_round(sw_r, 6.0f, with_alpha(cv.theme().on_surface, 0.35f), 1.0f);

        const FixedWString<16> hex_lbl = format_hex_rgb(rgb);
        const FixedWString<32> rgb_lbl = format_rgb_label(rgb);
        cv.text(hex_lbl, rect(sw_r.right + 8.0f, iy, 64.0f, info_h), Font::MonoSmall, cv.theme().on_surface);
        cv.text(rgb_lbl, D2D1::RectF(sw_r.right + 72.0f, iy, px + pop_w - pad, iy + info_h), Font::Caption, cv.theme().on_surface_variant, Align::Right);
    }

    void draw_crosshairs(MonitorWindow& mw, Canvas& cv) const noexcept {
        const D2D1_SIZE_F sz = mw.target.size();
        const float inv_s = 1.0f / mw.target.scale();
        ID2D1DeviceContext6* dc = cv.dc();
        if (!dc) return;

        if (cursor_vpt_.x >= mw.info.rect.left && cursor_vpt_.x < mw.info.rect.right) {
            const float lx = (static_cast<float>(cursor_vpt_.x - mw.info.rect.left) + 0.5f) * inv_s;
            if (!cv.has_dirty_clip() || cv.intersects_clip(D2D1::RectF(lx - inv_s, 0.0f, lx + inv_s, sz.height), 1.0f)) {
                const D2D1_POINT_2F p0{.x = lx, .y = 0.0f};
                const D2D1_POINT_2F p1{.x = lx, .y = sz.height};
                dc->DrawLine(p0, p1, cv.brush(hex(0x000000, 0.42f)), inv_s);
                dc->DrawLine(p0, p1, cv.brush(hex(0xffffff, 0.85f)), inv_s, crosshair_dash_stroke_.get());
            }
        }
        if (cursor_vpt_.y >= mw.info.rect.top && cursor_vpt_.y < mw.info.rect.bottom) {
            const float ly = (static_cast<float>(cursor_vpt_.y - mw.info.rect.top) + 0.5f) * inv_s;
            if (!cv.has_dirty_clip() || cv.intersects_clip(D2D1::RectF(0.0f, ly - inv_s, sz.width, ly + inv_s), 1.0f)) {
                const D2D1_POINT_2F p0{.x = 0.0f, .y = ly};
                const D2D1_POINT_2F p1{.x = sz.width, .y = ly};
                dc->DrawLine(p0, p1, cv.brush(hex(0x000000, 0.42f)), inv_s);
                dc->DrawLine(p0, p1, cv.brush(hex(0xffffff, 0.85f)), inv_s, crosshair_dash_stroke_.get());
            }
        }
    }

    void draw_color_loupe(MonitorWindow& mw, Canvas& cv, bool draw_reticle = true) const {
        const D2D1_SIZE_F sz = mw.target.size();
        const float inv_s = 1.0f / mw.target.scale();
        const float cx = (static_cast<float>(cursor_vpt_.x) - static_cast<float>(mw.info.rect.left)) * inv_s;
        const float cy = (static_cast<float>(cursor_vpt_.y) - static_cast<float>(mw.info.rect.top)) * inv_s;

        const Rgb8 center_rgb = sample_screen_rgb(cursor_vpt_);

        // Subtle pixel-precision crosshair reticle around the sampled pixel (leaves center pixel unobscured)
        if (draw_reticle) {
            const D2D1_COLOR_F ret_outer = is_light_rgb(center_rgb) ? hex(0x000000, 0.85f) : hex(0xffffff, 0.90f);
            const float px_dip = std::max(1.0f, inv_s);
            cv.stroke(D2D1::RectF(cx - px_dip, cy - px_dip, cx + (px_dip * 2.0f), cy + (px_dip * 2.0f)), ret_outer, 1.2f);
        }

        constexpr int half = 6; // 13 x 13 zoomed pixel grid
        constexpr int grid_n = (half * 2) + 1;
        constexpr float cell = 13.0f;
        constexpr float grid_sz = static_cast<float>(grid_n) * cell; // 169 DIPs
        constexpr float pad = 10.0f;
        constexpr float card_w = grid_sz + (pad * 2.0f); // 189 DIPs
        constexpr float footer_h = 34.0f;
        constexpr float card_h = pad + grid_sz + 8.0f + footer_h + pad; // 231 DIPs

        float lx = cx + 22.0f;
        float ly = cy + 22.0f;
        if (lx + card_w > sz.width - 10.0f) lx = cx - card_w - 22.0f;
        if (ly + card_h > sz.height - 10.0f) ly = cy - card_h - 22.0f;
        lx = std::clamp(lx, 10.0f, std::max(10.0f, sz.width - card_w - 10.0f));
        ly = std::clamp(ly, 10.0f, std::max(10.0f, sz.height - card_h - 10.0f));

        const D2D1_RECT_F card = rect(lx, ly, card_w, card_h);
        cv.shadow(card, 12.0f, 12.0f, 0.50f);
        cv.fill_round(card, 12.0f, with_alpha(cv.theme().surface_lowest, 0.96f));
        cv.stroke_round(card, 12.0f, with_alpha(cv.theme().outline_variant, 0.95f));

        const float gx0 = lx + pad;
        const float gy0 = ly + pad;
        // Draw the 13x13 zoomed pixel neighborhood directly from each monitor's GPU frozen texture
        // (1 nearest-neighbor GPU DrawBitmap per overlapping monitor, zero full-desktop CPU readback).
        cv.fill(rect(gx0, gy0, grid_sz, grid_sz), hex(0x000000));
        const RECT loupe_vrect{
            .left = cursor_vpt_.x - half,
            .top = cursor_vpt_.y - half,
            .right = cursor_vpt_.x + half + 1,
            .bottom = cursor_vpt_.y + half + 1,
        };
        for (const auto& m : monitors_) {
            if (!m->frozen_bmp_px) continue;
            const RECT isect = rect_intersect(loupe_vrect, m->info.rect);
            if (!rect_valid(isect)) continue;
            const D2D1_RECT_F src_r = D2D1::RectF(
                static_cast<float>(isect.left - m->info.rect.left),
                static_cast<float>(isect.top - m->info.rect.top),
                static_cast<float>(isect.right - m->info.rect.left),
                static_cast<float>(isect.bottom - m->info.rect.top));
            const D2D1_RECT_F dst_r = D2D1::RectF(
                gx0 + (static_cast<float>(isect.left - loupe_vrect.left) * cell),
                gy0 + (static_cast<float>(isect.top - loupe_vrect.top) * cell),
                gx0 + (static_cast<float>(isect.right - loupe_vrect.left) * cell),
                gy0 + (static_cast<float>(isect.bottom - loupe_vrect.top) * cell));
            cv.dc()->DrawBitmap(m->frozen_bmp_px.get(), dst_r, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &src_r);
        }

        // Subtle pixel grid lines
        const D2D1_COLOR_F grid_line = hex(0x000000, 0.22f);
        for (int i = 1; i < grid_n; ++i) {
            const float off = static_cast<float>(i) * cell;
            cv.vline(gx0 + off, gy0, gy0 + grid_sz, grid_line);
            cv.hline(gx0, gx0 + grid_sz, gy0 + off, grid_line);
        }
        cv.stroke(rect(gx0, gy0, grid_sz, grid_sz), with_alpha(cv.theme().outline_variant, 0.9f), 1.0f);

        // Highlight the exact center pixel cell
        const D2D1_RECT_F center_cell = rect(gx0 + (static_cast<float>(half) * cell), gy0 + (static_cast<float>(half) * cell), cell, cell);
        cv.stroke(D2D1::RectF(center_cell.left - 1.0f, center_cell.top - 1.0f, center_cell.right + 1.0f, center_cell.bottom + 1.0f),
                  hex(0x000000, 0.85f), 1.5f);
        cv.stroke(center_cell, hex(0xffffff), 1.5f);

        // Bottom color swatch + RGB & #HEX readouts
        const float fy = gy0 + grid_sz + 8.0f;
        const D2D1_RECT_F sw_r = rect(gx0, fy + 2.0f, 30.0f, 30.0f);
        cv.fill_round(sw_r, 7.0f, hex(rgb_to_u32(center_rgb)));
        cv.stroke_round(sw_r, 7.0f, with_alpha(cv.theme().on_surface, 0.35f), 1.0f);

        const float tx = sw_r.right + 8.0f;
        const float tw = (lx + card_w - pad) - tx;
        const FixedWString<32> rgb_lbl = format_rgb_label(center_rgb);
        const FixedWString<16> hex_lbl = format_hex_rgb(center_rgb);
        cv.text(rgb_lbl, rect(tx, fy, tw, 17.0f), Font::MonoSmall, cv.theme().on_surface);
        cv.text(hex_lbl, rect(tx, fy + 17.0f, tw, 17.0f), Font::MonoSmall, cv.theme().primary);
    }

    void update_picker_sv(D2D1_POINT_2F dip) noexcept {
        const float rw = std::max(1.0f, width(picker_sv_rect_));
        const float rh = std::max(1.0f, height(picker_sv_rect_));
        picker_s_ = std::clamp((dip.x - picker_sv_rect_.left) / rw, 0.0f, 1.0f);
        picker_v_ = 1.0f - std::clamp((dip.y - picker_sv_rect_.top) / rh, 0.0f, 1.0f);
        current_color_rgb_ = rgb_to_u32(hsv_to_rgb(picker_h_, picker_s_, picker_v_));
    }

    void update_picker_hue(D2D1_POINT_2F dip) noexcept {
        const float rw = std::max(1.0f, width(picker_hue_rect_));
        picker_h_ = std::clamp((dip.x - picker_hue_rect_.left) / rw, 0.0f, 1.0f) * 360.0f;
        if (picker_h_ >= 360.0f) picker_h_ = 359.99f;
        current_color_rgb_ = rgb_to_u32(hsv_to_rgb(picker_h_, picker_s_, picker_v_));
    }

    void nudge_cursor(int dx, int dy) {
        if (!has_frozen_frame_ || !rect_valid(virtual_bounds_)) return;
        const LONG nx = std::clamp<LONG>(cursor_vpt_.x + dx, virtual_bounds_.left, virtual_bounds_.right - 1);
        const LONG ny = std::clamp<LONG>(cursor_vpt_.y + dy, virtual_bounds_.top, virtual_bounds_.bottom - 1);
        cursor_vpt_ = {.x = nx, .y = ny};
        SetCursorPos(nx, ny);
        schedule_loupe_monitors();
    }

    // ------------------------------------------------------------------------------------------
    // Export cropped region + annotations at 1:1 native physical resolution
    // ------------------------------------------------------------------------------------------

    std::optional<Raster> readback_selection_unannotated() {
        const int cw = selection_.right - selection_.left;
        const int ch = selection_.bottom - selection_.top;
        if (cw <= 0 || ch <= 0) return std::nullopt;
        const auto sel_w = static_cast<UINT>(cw);
        const auto sel_h = static_cast<UINT>(ch);

        ID3D11Device* d3d = sh_.gfx.d3d();
        ID3D11DeviceContext* ctx = sh_.gfx.d3d_context();
        if (!d3d || !ctx) return std::nullopt;

        struct Slice {
            ID3D11Texture2D* src_tex = nullptr;
            ID3D11Texture2D* staging = nullptr;
            UINT src_x = 0;
            UINT src_y = 0;
            UINT dst_x = 0;
            UINT dst_y = 0;
            UINT w = 0;
            UINT h = 0;
        };

        std::vector<Slice> slices;
        std::vector<std::pair<UINT, UINT>> staging_sizes;
        std::vector<CaptureRect> covered;
        slices.reserve(monitors_.size());
        staging_sizes.reserve(monitors_.size());
        covered.reserve(monitors_.size());

        for (const auto& m : monitors_) {
            if (!m->frozen_tex) continue;
            const RECT isect = rect_intersect(selection_, m->info.rect);
            if (!rect_valid(isect)) continue;
            const auto src_x = static_cast<UINT>(isect.left - m->info.rect.left);
            const auto src_y = static_cast<UINT>(isect.top - m->info.rect.top);
            const auto dst_x = static_cast<UINT>(isect.left - selection_.left);
            const auto dst_y = static_cast<UINT>(isect.top - selection_.top);
            const auto iw = static_cast<UINT>(isect.right - isect.left);
            const auto ih = static_cast<UINT>(isect.bottom - isect.top);
            slices.push_back(Slice{
                .src_tex = m->frozen_tex.get(),
                .staging = nullptr,
                .src_x = src_x,
                .src_y = src_y,
                .dst_x = dst_x,
                .dst_y = dst_y,
                .w = iw,
                .h = ih,
            });
            staging_sizes.emplace_back(iw, ih);
            covered.push_back(CaptureRect{
                .left = static_cast<int>(dst_x),
                .top = static_cast<int>(dst_y),
                .right = static_cast<int>(dst_x + iw),
                .bottom = static_cast<int>(dst_y + ih),
            });
        }

        Raster out;
        out.w = sel_w;
        out.h = sel_h;
        const size_t total_bytes = static_cast<size_t>(sel_w) * sel_h * 4u;
        out.pixels = sh_.capture_pool ? sh_.capture_pool->acquire(total_bytes) : ByteBuffer(total_bytes);

        if (slices.empty()) {
            fill_dead_space_opaque_black(out.pixels.data(), cw, ch, {});
            return out;
        }

        std::vector<ID3D11Texture2D*> slot_stagings;
        if (!sh_.wgc_staging.acquire_many(d3d, staging_sizes, slot_stagings) || slot_stagings.size() != slices.size()) {
            return std::nullopt;
        }
        for (size_t i = 0; i < slices.size(); ++i) {
            slices[i].staging = slot_stagings[i];
            const Slice& s = slices[i];
            const D3D11_BOX box{.left = s.src_x, .top = s.src_y, .front = 0, .right = s.src_x + s.w, .bottom = s.src_y + s.h, .back = 1};
            ctx->CopySubresourceRegion(s.staging, 0, 0, 0, 0, s.src_tex, 0, &box);
        }

        ctx->Flush();
        const size_t dst_stride = static_cast<size_t>(sel_w) * 4u;
        for (const Slice& s : slices) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(ctx->Map(s.staging, 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) return std::nullopt;
            const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
            for (UINT y = 0; y < s.h; ++y) {
                const uint8_t* srow = src_base + (static_cast<size_t>(y) * mapped.RowPitch);
                uint8_t* drow = out.pixels.data() +
                                (static_cast<size_t>(s.dst_y + y) * dst_stride) +
                                (static_cast<size_t>(s.dst_x) * 4u);
                copy_bgra_opaque_row(srow, drow, s.w);
            }
            ctx->Unmap(s.staging, 0);
        }

        fill_dead_space_opaque_black(out.pixels.data(), cw, ch, covered);
        return out;
    }

    std::optional<Raster> compose_final_raster() {
        if (!has_frozen_frame_ || !has_selection_ || !rect_valid(selection_)) return std::nullopt;
        if (sh_.settings.auto_copy_clipboard) {
            sh_.clipboard_tracker.trim_all();
        }
        if (annotations_.empty()) {
            return readback_selection_unannotated();
        }

        const int cw = selection_.right - selection_.left;
        const int ch = selection_.bottom - selection_.top;
        if (cw <= 0 || ch <= 0) return std::nullopt;
        const auto sel_w = static_cast<UINT>(cw);
        const auto sel_h = static_cast<UINT>(ch);

        // Render overlapping monitor GPU bitmaps + all Direct2D vector annotations directly into `rt`
        // at 1:1 physical pixels (96 DPI), eliminating CPU crop and intermediate GPU re-upload.
        if (!sh_.gfx.ensure_device(nullptr)) return readback_selection_unannotated();
        wil::com_ptr<ID2D1DeviceContext6> dc;
        if (FAILED(sh_.gfx.d2d_device()->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)) || !dc) {
            return readback_selection_unannotated();
        }

        const D2D1_PIXEL_FORMAT pfmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        const auto target_props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pfmt, 96.0f, 96.0f);
        wil::com_ptr<ID2D1Bitmap1> rt;
        if (FAILED(dc->CreateBitmap(D2D1::SizeU(sel_w, sel_h), nullptr, 0, &target_props, &rt)) || !rt) {
            return readback_selection_unannotated();
        }

        wil::com_ptr<ID2D1SolidColorBrush> brush;
        if (FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &brush)) || !brush) {
            return readback_selection_unannotated();
        }

        dc->SetTarget(rt.get());
        dc->SetDpi(96.0f, 96.0f);
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
        for (const auto& m : monitors_) {
            if (!m->frozen_bmp_px) continue;
            const RECT isect = rect_intersect(selection_, m->info.rect);
            if (!rect_valid(isect)) continue;
            const D2D1_RECT_F src_r = D2D1::RectF(
                static_cast<float>(isect.left - m->info.rect.left),
                static_cast<float>(isect.top - m->info.rect.top),
                static_cast<float>(isect.right - m->info.rect.left),
                static_cast<float>(isect.bottom - m->info.rect.top));
            const D2D1_RECT_F dst_r = D2D1::RectF(
                static_cast<float>(isect.left - selection_.left),
                static_cast<float>(isect.top - selection_.top),
                static_cast<float>(isect.right - selection_.left),
                static_cast<float>(isect.bottom - selection_.top));
            dc->DrawBitmap(m->frozen_bmp_px.get(), dst_r, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &src_r);
        }
        const auto ox = static_cast<float>(selection_.left);
        const auto oy = static_cast<float>(selection_.top);
        ID2D1Factory* fac = sh_.gfx.d2d_factory();
        for (const Annotation& a : annotations_) {
            render_annotation(dc.get(), fac, brush.get(), round_stroke_.get(), a, ox, oy, 1.0f);
        }
        const HRESULT end_hr = dc->EndDraw();
        dc->SetTarget(nullptr);
        if (FAILED(end_hr)) return readback_selection_unannotated();

        // Read back GPU target via shared `WgcStagingCache` into a pooled Raster, fusing opaque alpha in one pass.
        wil::com_ptr<IDXGISurface> rt_surf;
        if (FAILED(rt->GetSurface(&rt_surf)) || !rt_surf) {
            return readback_selection_unannotated();
        }
        const auto rt_tex = rt_surf.try_query<ID3D11Texture2D>();
        ID3D11Device* d3d = sh_.gfx.d3d();
        ID3D11DeviceContext* ctx = sh_.gfx.d3d_context();
        if (!rt_tex || !d3d || !ctx) {
            return readback_selection_unannotated();
        }
        bool fits_single_monitor = false;
        for (const auto& m : monitors_) {
            const LONG mw = m->info.rect.right - m->info.rect.left;
            const LONG mh = m->info.rect.bottom - m->info.rect.top;
            if (std::cmp_greater_equal(mw, sel_w) && std::cmp_greater_equal(mh, sel_h)) {
                fits_single_monitor = true;
                break;
            }
        }

        wil::com_ptr<ID3D11Texture2D> transient_staging;
        ID3D11Texture2D* staging = nullptr;
        if (fits_single_monitor) {
            staging = sh_.wgc_staging.acquire_single(d3d, sel_w, sel_h);
        } else {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = sel_w;
            sd.Height = sel_h;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (SUCCEEDED(d3d->CreateTexture2D(&sd, nullptr, &transient_staging))) {
                staging = transient_staging.get();
            }
        }
        if (!staging) {
            return readback_selection_unannotated();
        }
        const D3D11_BOX box{.left = 0, .top = 0, .front = 0, .right = sel_w, .bottom = sel_h, .back = 1};
        ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, rt_tex.get(), 0, &box);
        ctx->Flush();

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return readback_selection_unannotated();
        }

        Raster out;
        out.w = sel_w;
        out.h = sel_h;
        const size_t total_bytes = static_cast<size_t>(sel_w) * sel_h * 4u;
        out.pixels = sh_.capture_pool ? sh_.capture_pool->acquire(total_bytes) : ByteBuffer(total_bytes);
        const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
        const size_t dst_stride = static_cast<size_t>(sel_w) * 4u;
        for (UINT y = 0; y < sel_h; ++y) {
            const uint8_t* srow = src_base + (static_cast<size_t>(y) * mapped.RowPitch);
            uint8_t* drow = out.pixels.data() + (static_cast<size_t>(y) * dst_stride);
            copy_bgra_opaque_row(srow, drow, sel_w);
        }
        ctx->Unmap(staging, 0);
        return out;
    }

    void confirm_capture() {
        if (!has_selection_ || !rect_valid(selection_)) return;
        WindowInfo win_info = window_info_for_rect(snaps_, selection_, foreground_info_);
        if (mode_ == OverlayMode::RecordRegion) {
            const RECT r = selection_;
            const auto cb = on_record_region_selected;
            cancel();
            if (cb) cb(r, std::move(win_info));
            return;
        }
        auto raster = compose_final_raster();
        const auto cb = on_screenshot_captured;
        cancel();
        if (raster && cb) cb(std::move(*raster), std::move(win_info));
    }

    // ------------------------------------------------------------------------------------------
    // Input handling (global virtual-screen coordinates)
    // ------------------------------------------------------------------------------------------

    [[nodiscard]] static POINT to_virtual_px(const MonitorWindow& mw, LPARAM lp) noexcept {
        return {
            .x = mw.info.rect.left + GET_X_LPARAM(lp),
            .y = mw.info.rect.top + GET_Y_LPARAM(lp),
        };
    }

    [[nodiscard]] static D2D1_POINT_2F to_local_dip(const MonitorWindow& mw, LPARAM lp) noexcept {
        const float inv_s = 1.0f / mw.target.scale();
        return {.x = static_cast<float>(GET_X_LPARAM(lp)) * inv_s, .y = static_cast<float>(GET_Y_LPARAM(lp)) * inv_s};
    }

    [[nodiscard]] DragKind hit_selection_handle(POINT pt, float scale) const noexcept {
        if (!has_selection_ || !rect_valid(selection_)) return DragKind::None;
        const LONG pad = static_cast<LONG>(std::lround(10.0f * scale));
        const LONG mx = (selection_.left + selection_.right) / 2;
        const LONG my = (selection_.top + selection_.bottom) / 2;
        const auto near_pt = [&](LONG x, LONG y) noexcept {
            return std::abs(pt.x - x) <= pad && std::abs(pt.y - y) <= pad;
        };
        if (near_pt(selection_.left, selection_.top)) return DragKind::ResizeNW;
        if (near_pt(selection_.right, selection_.top)) return DragKind::ResizeNE;
        if (near_pt(selection_.right, selection_.bottom)) return DragKind::ResizeSE;
        if (near_pt(selection_.left, selection_.bottom)) return DragKind::ResizeSW;
        if (near_pt(mx, selection_.top) || (std::abs(pt.y - selection_.top) <= pad && pt.x > selection_.left && pt.x < selection_.right)) return DragKind::ResizeN;
        if (near_pt(mx, selection_.bottom) || (std::abs(pt.y - selection_.bottom) <= pad && pt.x > selection_.left && pt.x < selection_.right)) return DragKind::ResizeS;
        if (near_pt(selection_.left, my) || (std::abs(pt.x - selection_.left) <= pad && pt.y > selection_.top && pt.y < selection_.bottom)) return DragKind::ResizeW;
        if (near_pt(selection_.right, my) || (std::abs(pt.x - selection_.right) <= pad && pt.y > selection_.top && pt.y < selection_.bottom)) return DragKind::ResizeE;
        if (rect_contains_pt(selection_, pt)) return DragKind::Moving;
        return DragKind::None;
    }

    void update_cursor(const MonitorWindow& mw, POINT vpt, const Hit* h) noexcept {
        HCURSOR cur = cursor_cross_;
        if (mode_ == OverlayMode::RecordMonitor) {
            cur = cursor_hand_;
        } else if (mode_ != OverlayMode::ColorPicker) {
            if (h) {
                if (h->id == IdPickerSV) {
                    cur = cursor_cross_;
                } else if (h->id == IdPickerPanel) {
                    cur = cursor_arrow_;
                } else {
                    cur = cursor_hand_;
                }
            } else if (!annotation_dropper_active_ && has_selection_) {
                if (tool_ != DrawTool::Select && rect_contains_pt(selection_, vpt)) {
                    cur = cursor_cross_;
                } else if (tool_ == DrawTool::Select) {
                    switch (hit_selection_handle(vpt, mw.target.scale())) {
                        case DragKind::ResizeNW:
                        case DragKind::ResizeSE: cur = cursor_nwse_; break;
                        case DragKind::ResizeNE:
                        case DragKind::ResizeSW: cur = cursor_nesw_; break;
                        case DragKind::ResizeN:
                        case DragKind::ResizeS: cur = cursor_ns_; break;
                        case DragKind::ResizeW:
                        case DragKind::ResizeE: cur = cursor_we_; break;
                        case DragKind::Moving: cur = cursor_move_; break;
                        default: cur = cursor_cross_; break;
                    }
                }
            }
        }
        current_cursor_ = cur;
        if (cur) SetCursor(cur);
    }

    void on_toolbar_click(int id, int idx) {
        switch (id) {
            case IdTool:
                tool_ = static_cast<DrawTool>(idx);
                annotation_dropper_active_ = false;
                if (tool_ == DrawTool::Select) color_picker_open_ = false;
                break;
            case IdColor:
                if (idx >= 0 && std::cmp_less(idx, PALETTE.size())) {
                    set_current_color_rgb(PALETTE[static_cast<size_t>(idx)]);
                }
                annotation_dropper_active_ = false;
                break;
            case IdColorPicker:
                color_picker_open_ = !color_picker_open_;
                if (color_picker_open_) {
                    annotation_dropper_active_ = false;
                    sync_picker_hsv_from_current();
                }
                break;
            case IdColorDropper:
                annotation_dropper_active_ = !annotation_dropper_active_;
                if (annotation_dropper_active_) {
                    color_picker_open_ = false;
                }
                break;
            case IdPickerPanel:
                return;
            case IdThick:
                if (idx >= 0 && std::cmp_less(idx, THICKNESSES.size())) thick_idx_ = static_cast<size_t>(idx);
                break;
            case IdUndo:
                if (!annotations_.empty()) {
                    redo_stack_.push_back(std::move(annotations_.back()));
                    annotations_.pop_back();
                }
                break;
            case IdRedo:
                if (!redo_stack_.empty()) {
                    annotations_.push_back(std::move(redo_stack_.back()));
                    redo_stack_.pop_back();
                }
                break;
            case IdClear:
                annotations_.clear();
                redo_stack_.clear();
                break;
            case IdCapture:
                confirm_capture();
                return;
            case IdCancel:
                cancel();
                return;
            case IdToggleInstant:
                instant_capture_ = !instant_capture_;
                break;
            case IdRecDesktopToggle:
                open_dropdown_ = AudioDropdown::None;
                sh_.settings.record_desktop_audio = !sh_.settings.record_desktop_audio;
                sh_.save();
                if (sh_.on_redraw_all) sh_.on_redraw_all();
                break;
            case IdRecDesktopDrop:
                open_dropdown_ = (open_dropdown_ == AudioDropdown::Desktop) ? AudioDropdown::None : AudioDropdown::Desktop;
                break;
            case IdRecMicToggle:
                open_dropdown_ = AudioDropdown::None;
                sh_.settings.record_mic_audio = !sh_.settings.record_mic_audio;
                sh_.save();
                if (sh_.on_redraw_all) sh_.on_redraw_all();
                break;
            case IdRecMicDrop:
                open_dropdown_ = (open_dropdown_ == AudioDropdown::Mic) ? AudioDropdown::None : AudioDropdown::Mic;
                break;
            case IdRecDropdownItem:
                if (open_dropdown_ == AudioDropdown::Desktop) {
                    if (idx < 0) {
                        sh_.settings.record_desktop_device_id.clear();
                    } else if (std::cmp_less(idx, desktop_devices_.size())) {
                        sh_.settings.record_desktop_device_id = desktop_devices_[static_cast<size_t>(idx)].id;
                    }
                    sh_.settings.record_desktop_audio = true;
                    sh_.save();
                    if (sh_.on_redraw_all) sh_.on_redraw_all();
                } else if (open_dropdown_ == AudioDropdown::Mic) {
                    if (idx < 0) {
                        sh_.settings.record_mic_device_id.clear();
                    } else if (std::cmp_less(idx, mic_devices_.size())) {
                        sh_.settings.record_mic_device_id = mic_devices_[static_cast<size_t>(idx)].id;
                    }
                    sh_.settings.record_mic_audio = true;
                    sh_.save();
                    if (sh_.on_redraw_all) sh_.on_redraw_all();
                }
                open_dropdown_ = AudioDropdown::None;
                break;
            case IdRecFmtQuick:
                open_dropdown_ = AudioDropdown::None;
                if (idx == 0) {
                    sh_.settings.record_format = "mp4";
                } else if (idx == 1) {
                    sh_.settings.record_format = "wmv";
                } else if (idx == 2) {
                    sh_.settings.record_format = "gif";
                }
                sh_.save();
                if (sh_.on_redraw_all) sh_.on_redraw_all();
                break;
            default:
                break;
        }
        schedule_all();
    }

    [[nodiscard]] static size_t monitor_index_at(std::span<const MonitorInfo> mons, POINT vpt) noexcept {
        for (size_t i = 0; i < mons.size(); ++i) {
            if (rect_contains_pt(mons[i].rect, vpt)) return i;
        }
        return 0;
    }

    void confirm_record_monitor(size_t mon_idx) {
        if (mon_idx >= monitors_.size()) return;
        const RECT r = monitors_[mon_idx]->info.rect;
        WindowInfo win_info = foreground_info_;
        const auto cb = on_record_monitor_selected;
        cancel();
        if (cb) cb(r, std::move(win_info));
    }

    void confirm_screen_color(POINT vpt) {
        const Rgb8 rgb = sample_screen_rgb(vpt);
        const auto cb = on_color_picked;
        cancel();
        if (cb) cb(rgb);
    }

    void on_lbutton_down(MonitorWindow& mw, LPARAM lp) {
        const POINT vpt = to_virtual_px(mw, lp);
        cursor_vpt_ = vpt;
        if (mode_ == OverlayMode::RecordMonitor) {
            confirm_record_monitor(mw.index);
            return;
        }
        if (mode_ == OverlayMode::ColorPicker) {
            confirm_screen_color(vpt);
            return;
        }

        const bool tip_vis = dismiss_tooltip();
        const D2D1_POINT_2F dip = to_local_dip(mw, lp);
        if (const Hit* h = hit_test(mw.hits, dip)) {
            if (h->id == IdPickerSV) {
                drag_kind_ = DragKind::PickingSV;
                SetCapture(mw.hwnd);
                update_picker_sv(dip);
                mw.pending_dirty.push_back(inset(picker_panel_rect_, -14.0f, -14.0f));
                mw.pending_dirty.push_back(inset(color_picker_anchor_, -4.0f, -4.0f));
                schedule_monitor(mw, false);
                return;
            }
            if (h->id == IdPickerHue) {
                drag_kind_ = DragKind::PickingHue;
                SetCapture(mw.hwnd);
                update_picker_hue(dip);
                mw.pending_dirty.push_back(inset(picker_panel_rect_, -14.0f, -14.0f));
                mw.pending_dirty.push_back(inset(color_picker_anchor_, -4.0f, -4.0f));
                schedule_monitor(mw, false);
                return;
            }
            on_toolbar_click(h->id, h->index);
            return;
        }

        if (color_picker_open_) {
            color_picker_open_ = false;
            schedule_all();
            return;
        }

        if (annotation_dropper_active_) {
            set_current_color_rgb(rgb_to_u32(sample_screen_rgb(vpt)));
            annotation_dropper_active_ = false;
            schedule_all();
            return;
        }

        if (open_dropdown_ != AudioDropdown::None) {
            open_dropdown_ = AudioDropdown::None;
            schedule_all();
            return;
        }

        SetCapture(mw.hwnd);

        if (has_selection_ && tool_ != DrawTool::Select && mode_ == OverlayMode::Screenshot) {
            drag_kind_ = DragKind::Drawing;
            Annotation a;
            a.tool = tool_;
            a.color = hex(current_color_rgb_);
            a.thickness = THICKNESSES[thick_idx_] * mw.target.scale();
            a.points.push_back(D2D1::Point2F(static_cast<float>(vpt.x), static_cast<float>(vpt.y)));
            active_annotation_ = std::move(a);
            const RECT b = annotation_bounds_vpx(*active_annotation_);
            active_ann_prev_vrect_ = b;
            schedule_vrect_dirty(b);
            return;
        }

        if (has_selection_ && tool_ == DrawTool::Select) {
            const DragKind dk = hit_selection_handle(vpt, mw.target.scale());
            if (dk != DragKind::None) {
                drag_kind_ = dk;
                drag_start_ = vpt;
                drag_orig_sel_ = selection_;
                const uint8_t next_handles = compute_visible_handles_mask();
                const auto changed_handles = static_cast<uint8_t>(next_handles ^ visible_handles_mask_);
                visible_handles_mask_ = next_handles;
                if (changed_handles != 0u) queue_handles_dirty(changed_handles);
                if (sh_.settings.region_show_magnifier || sh_.settings.region_show_crosshairs) {
                    schedule_loupe_monitors();
                } else if (tip_vis || changed_handles != 0u) {
                    for (const auto& m : monitors_) {
                        if (!m->pending_dirty.empty() || (tip_vis && m.get() == &mw)) schedule_monitor(*m, false);
                    }
                }
                return;
            }
        }

        // Start a fresh selection (click without drag snaps to hover_snap_ on mouse-up!)
        drag_kind_ = DragKind::Creating;
        drag_start_ = vpt;
        click_snap_candidate_ = hover_snap_;
        has_selection_ = false;
        selection_ = {.left = vpt.x, .top = vpt.y, .right = vpt.x, .bottom = vpt.y};
        annotations_.clear();
        redo_stack_.clear();
        schedule_all();
    }

    void on_mouse_move(MonitorWindow& mw, LPARAM lp) {
        const POINT vpt = to_virtual_px(mw, lp);
        cursor_vpt_ = vpt;
        if (mode_ == OverlayMode::RecordMonitor) {
            update_cursor(mw, vpt, nullptr);
            if (hovered_monitor_idx_ != mw.index) {
                const size_t prev_idx = hovered_monitor_idx_;
                hovered_monitor_idx_ = mw.index;
                if (prev_idx < monitors_.size()) schedule_monitor(*monitors_[prev_idx], true);
                schedule_monitor(mw, true);
            }
            return;
        }
        if (mode_ == OverlayMode::ColorPicker) {
            update_cursor(mw, vpt, nullptr);
            schedule_loupe_monitors();
            return;
        }
        const bool snap_on = is_snap_active();
        const LONG snap_px = static_cast<LONG>(std::lround(10.0f * mw.target.scale()));

        if (drag_kind_ == DragKind::PickingSV) {
            update_picker_sv(to_local_dip(mw, lp));
            mw.pending_dirty.push_back(inset(picker_panel_rect_, -14.0f, -14.0f));
            mw.pending_dirty.push_back(inset(color_picker_anchor_, -4.0f, -4.0f));
            schedule_monitor(mw, false);
            return;
        }
        if (drag_kind_ == DragKind::PickingHue) {
            update_picker_hue(to_local_dip(mw, lp));
            mw.pending_dirty.push_back(inset(picker_panel_rect_, -14.0f, -14.0f));
            mw.pending_dirty.push_back(inset(color_picker_anchor_, -4.0f, -4.0f));
            schedule_monitor(mw, false);
            return;
        }

        if (drag_kind_ == DragKind::None) {
            const D2D1_POINT_2F dip = to_local_dip(mw, lp);
            const Hit* h = hit_test(mw.hits, dip);
            const int nid = h ? h->id : IdNone;
            const int nidx = h ? h->index : 0;
            const int old_id = hover_id_;
            const int old_idx = hover_idx_;
            const bool hover_changed = (nid != old_id || nidx != old_idx);
            const bool mon_changed = (tooltip_hwnd_ != mw.hwnd);
            MonitorWindow* prev_tip_mw = nullptr;
            if (hover_changed || (mon_changed && nid != IdNone)) {
                if (mon_changed && tooltip_hwnd_) {
                    for (const auto& m : monitors_) {
                        if (m->hwnd == tooltip_hwnd_) { prev_tip_mw = m.get(); break; }
                    }
                    KillTimer(tooltip_hwnd_, TIMER_TOOLTIP);
                    KillTimer(tooltip_hwnd_, TIMER_TOOLTIP_ANIM);
                    tooltip_.clear(nullptr, 0, false);
                }
                tooltip_hwnd_ = mw.hwnd;
                if (tooltip_.on_hover_changed(mw.hwnd, TIMER_TOOLTIP, h ? &h->r : nullptr, has_tooltip(nid, nidx), true)) {
                    std::wstring tip_title;
                    std::wstring tip_sub;
                    const bool ok = open_dropdown_ == AudioDropdown::None && !color_picker_open_ &&
                                    build_tooltip(nid, nidx, tip_title, tip_sub);
                    (void)tooltip_.show_now(ok, std::move(tip_title), std::move(tip_sub), true);
                }
                if (tooltip_.alpha.active()) start_tooltip_anim(mw.hwnd);
            }
            hover_id_ = nid;
            hover_idx_ = nidx;
            bool snap_changed = false;
            if (!has_selection_) {
                const auto next_snap = snap_on ? hit_snap_rect(snaps_, vpt) : std::nullopt;
                snap_changed = (next_snap.has_value() != hover_snap_.has_value()) ||
                               (next_snap && hover_snap_ && (next_snap->left != hover_snap_->left || next_snap->top != hover_snap_->top ||
                                                             next_snap->right != hover_snap_->right || next_snap->bottom != hover_snap_->bottom));
                if (snap_changed) {
                    hover_snap_ = next_snap;
                }
            }
            const uint8_t next_handles = compute_visible_handles_mask();
            const auto changed_handles = static_cast<uint8_t>(next_handles ^ visible_handles_mask_);
            visible_handles_mask_ = next_handles;
            update_cursor(mw, vpt, h);
            TRACKMOUSEEVENT tme{.cbSize = sizeof(tme), .dwFlags = TME_LEAVE, .hwndTrack = mw.hwnd};
            TrackMouseEvent(&tme);
            if (snap_changed) {
                schedule_all();
            } else {
                if (hover_changed) {
                    queue_hit_dirty(mw, old_id, old_idx, mw.pending_dirty);
                    queue_hit_dirty(mw, nid, nidx, mw.pending_dirty);
                }
                if (changed_handles != 0u) {
                    queue_handles_dirty(changed_handles);
                }
                if (prev_tip_mw && prev_tip_mw != &mw) {
                    queue_hit_dirty(*prev_tip_mw, old_id, old_idx, prev_tip_mw->pending_dirty);
                    schedule_monitor(*prev_tip_mw, false);
                }
                if (annotation_dropper_active_ || sh_.settings.region_show_magnifier || sh_.settings.region_show_crosshairs) {
                    schedule_loupe_monitors();
                } else if (hover_changed || mon_changed || changed_handles != 0u) {
                    for (const auto& m : monitors_) {
                        if (!m->pending_dirty.empty() || ((hover_changed || mon_changed) && m.get() == &mw)) {
                            schedule_monitor(*m, false);
                        }
                    }
                }
            }
            return;
        }

        snap_guide_x_.reset();
        snap_guide_y_.reset();

        if (drag_kind_ == DragKind::Drawing && active_annotation_) {
            const D2D1_POINT_2F pt = D2D1::Point2F(static_cast<float>(vpt.x), static_cast<float>(vpt.y));
            if (active_annotation_->tool == DrawTool::Pen || active_annotation_->tool == DrawTool::Highlighter) {
                const D2D1_POINT_2F prev = active_annotation_->points.back();
                if (std::hypot(pt.x - prev.x, pt.y - prev.y) >= 1.5f) {
                    const size_t n_before = active_annotation_->points.size();
                    const D2D1_POINT_2F p_anchor = (n_before >= 2) ? active_annotation_->points[n_before - 2] : prev;
                    active_annotation_->points.push_back(pt);
                    const float w = std::max(1.0f, active_annotation_->thickness);
                    const float pad = (active_annotation_->tool == DrawTool::Highlighter) ? ((w * 1.8f) + 8.0f) : ((w * 0.5f) + 8.0f);
                    const float min_x = std::min({p_anchor.x, prev.x, pt.x}) - pad;
                    const float max_x = std::max({p_anchor.x, prev.x, pt.x}) + pad;
                    const float min_y = std::min({p_anchor.y, prev.y, pt.y}) - pad;
                    const float max_y = std::max({p_anchor.y, prev.y, pt.y}) + pad;
                    schedule_vrect_dirty(RECT{
                        .left = static_cast<LONG>(std::floor(min_x)),
                        .top = static_cast<LONG>(std::floor(min_y)),
                        .right = static_cast<LONG>(std::ceil(max_x)),
                        .bottom = static_cast<LONG>(std::ceil(max_y)),
                    });
                }
            } else {
                if (active_annotation_->points.size() < 2) {
                    active_annotation_->points.push_back(pt);
                } else {
                    active_annotation_->points.back() = pt;
                }
                const RECT cur_b = annotation_bounds_vpx(*active_annotation_);
                RECT dirty = cur_b;
                if (active_ann_prev_vrect_) {
                    dirty.left = std::min(dirty.left, active_ann_prev_vrect_->left);
                    dirty.top = std::min(dirty.top, active_ann_prev_vrect_->top);
                    dirty.right = std::max(dirty.right, active_ann_prev_vrect_->right);
                    dirty.bottom = std::max(dirty.bottom, active_ann_prev_vrect_->bottom);
                }
                active_ann_prev_vrect_ = cur_b;
                schedule_vrect_dirty(dirty);
            }
            return;
        }

        apply_selection_drag(vpt, snap_px, snap_on);
    }

    void apply_selection_drag(POINT vpt, LONG snap_px, bool snap_on) {
        if (drag_kind_ == DragKind::Creating) {
            if (std::abs(vpt.x - drag_start_.x) >= 4 || std::abs(vpt.y - drag_start_.y) >= 4) {
                has_selection_ = true;
                LONG cx = vpt.x;
                LONG cy = vpt.y;
                if (snap_on) {
                    cx = snap_coordinate(cx, snaps_.x_guides, snap_px, snap_guide_x_);
                    cy = snap_coordinate(cy, snaps_.y_guides, snap_px, snap_guide_y_);
                }
                selection_ = RECT{
                    .left = std::min(drag_start_.x, cx),
                    .top = std::min(drag_start_.y, cy),
                    .right = std::max(drag_start_.x, cx),
                    .bottom = std::max(drag_start_.y, cy),
                };
                schedule_all();
            } else if (sh_.settings.region_show_magnifier || sh_.settings.region_show_crosshairs) {
                schedule_loupe_monitors();
            }
            return;
        }

        if (drag_kind_ == DragKind::Moving) {
            const LONG w = drag_orig_sel_.right - drag_orig_sel_.left;
            const LONG h = drag_orig_sel_.bottom - drag_orig_sel_.top;
            LONG nl = drag_orig_sel_.left + (vpt.x - drag_start_.x);
            LONG nt = drag_orig_sel_.top + (vpt.y - drag_start_.y);
            if (snap_on) {
                std::optional<LONG> gx;
                const LONG sl = snap_coordinate(nl, snaps_.x_guides, snap_px, gx);
                if (gx) { nl = sl; snap_guide_x_ = gx; }
                else {
                    const LONG sr = snap_coordinate(nl + w, snaps_.x_guides, snap_px, gx);
                    if (gx) { nl = sr - w; snap_guide_x_ = gx; }
                }
                std::optional<LONG> gy;
                const LONG st = snap_coordinate(nt, snaps_.y_guides, snap_px, gy);
                if (gy) { nt = st; snap_guide_y_ = gy; }
                else {
                    const LONG sb = snap_coordinate(nt + h, snaps_.y_guides, snap_px, gy);
                    if (gy) { nt = sb - h; snap_guide_y_ = gy; }
                }
            }
            selection_ = {.left = nl, .top = nt, .right = nl + w, .bottom = nt + h};
            schedule_all();
            return;
        }

        // Resize handles
        RECT r = drag_orig_sel_;
        const auto snap_x = [&](LONG v) { return snap_on ? snap_coordinate(v, snaps_.x_guides, snap_px, snap_guide_x_) : v; };
        const auto snap_y = [&](LONG v) { return snap_on ? snap_coordinate(v, snaps_.y_guides, snap_px, snap_guide_y_) : v; };
        switch (drag_kind_) {
            case DragKind::ResizeNW: r.left = snap_x(vpt.x); r.top = snap_y(vpt.y); break;
            case DragKind::ResizeN:  r.top = snap_y(vpt.y); break;
            case DragKind::ResizeNE: r.right = snap_x(vpt.x); r.top = snap_y(vpt.y); break;
            case DragKind::ResizeE:  r.right = snap_x(vpt.x); break;
            case DragKind::ResizeSE: r.right = snap_x(vpt.x); r.bottom = snap_y(vpt.y); break;
            case DragKind::ResizeS:  r.bottom = snap_y(vpt.y); break;
            case DragKind::ResizeSW: r.left = snap_x(vpt.x); r.bottom = snap_y(vpt.y); break;
            case DragKind::ResizeW:  r.left = snap_x(vpt.x); break;
            default: break;
        }
        selection_ = RECT{
            .left = std::min(r.left, r.right),
            .top = std::min(r.top, r.bottom),
            .right = std::max(r.left, r.right),
            .bottom = std::max(r.top, r.bottom),
        };
        if (selection_.right - selection_.left < 8) selection_.right = selection_.left + 8;
        if (selection_.bottom - selection_.top < 8) selection_.bottom = selection_.top + 8;
        schedule_all();
    }

    void on_snap_modifier_changed() {
        if (mode_ != OverlayMode::Screenshot && mode_ != OverlayMode::RecordRegion) return;
        const bool snap_on = is_snap_active();
        if (drag_kind_ == DragKind::None && !has_selection_) {
            const auto next_snap = snap_on ? hit_snap_rect(snaps_, cursor_vpt_) : std::nullopt;
            const bool snap_changed = (next_snap.has_value() != hover_snap_.has_value()) ||
                                      (next_snap && hover_snap_ && (next_snap->left != hover_snap_->left || next_snap->top != hover_snap_->top ||
                                                                    next_snap->right != hover_snap_->right || next_snap->bottom != hover_snap_->bottom));
            if (snap_changed) {
                hover_snap_ = next_snap;
                schedule_all();
            }
            return;
        }
        if (drag_kind_ == DragKind::Creating || drag_kind_ == DragKind::Moving || is_resize_drag(drag_kind_)) {
            snap_guide_x_.reset();
            snap_guide_y_.reset();
            const MonitorWindow* cmw = cursor_monitor();
            const float scale = cmw ? cmw->target.scale() : (monitors_.empty() ? 1.0f : monitors_[0]->target.scale());
            const LONG snap_px = static_cast<LONG>(std::lround(10.0f * scale));
            apply_selection_drag(cursor_vpt_, snap_px, snap_on);
        }
    }

    void on_lbutton_up(MonitorWindow& mw, LPARAM /*lp*/) {
        if (GetCapture() == mw.hwnd) ReleaseCapture();
        snap_guide_x_.reset();
        snap_guide_y_.reset();

        if (drag_kind_ == DragKind::Drawing) {
            std::optional<RECT> final_b;
            if (active_annotation_) {
                final_b = annotation_bounds_vpx(*active_annotation_);
                annotations_.push_back(std::move(*active_annotation_));
                active_annotation_.reset();
                redo_stack_.clear();
            }
            active_ann_prev_vrect_.reset();
            drag_kind_ = DragKind::None;
            if (final_b) schedule_vrect_dirty(*final_b);
            return;
        }

        if (drag_kind_ == DragKind::PickingSV || drag_kind_ == DragKind::PickingHue) {
            drag_kind_ = DragKind::None;
            return;
        }

        if (drag_kind_ == DragKind::Creating) {
            if (!has_selection_ && click_snap_candidate_ && rect_valid(*click_snap_candidate_)) {
                // Single click selected the hovered window/element!
                selection_ = *click_snap_candidate_;
                has_selection_ = true;
            } else if (has_selection_ && ((selection_.right - selection_.left) < 4 || (selection_.bottom - selection_.top) < 4)) {
                has_selection_ = false;
            }
            drag_kind_ = DragKind::None;
            if (has_selection_ && mode_ == OverlayMode::Screenshot && instant_capture_) {
                confirm_capture();
                return;
            }
            schedule_all();
            return;
        }

        drag_kind_ = DragKind::None;
        schedule_all();
    }

    void on_key_down(UINT vk) {
        const bool ctrl = GetKeyState(VK_CONTROL) < 0;
        const bool shift = GetKeyState(VK_SHIFT) < 0;
        if (mode_ == OverlayMode::RecordMonitor) {
            if (vk == VK_ESCAPE) {
                cancel();
                return;
            }
            if (vk == VK_RETURN || vk == VK_SPACE) {
                confirm_record_monitor(hovered_monitor_idx_ < monitors_.size() ? hovered_monitor_idx_ : 0u);
                return;
            }
            if (vk >= '1' && vk <= '9') {
                const auto idx = static_cast<size_t>(vk - '1');
                if (idx < monitors_.size()) confirm_record_monitor(idx);
                return;
            }
            if (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9) {
                const auto idx = static_cast<size_t>(vk - VK_NUMPAD1);
                if (idx < monitors_.size()) confirm_record_monitor(idx);
                return;
            }
            return;
        }
        if (mode_ == OverlayMode::ColorPicker) {
            if (vk == VK_ESCAPE) {
                cancel();
                return;
            }
            if (vk == VK_RETURN || vk == VK_SPACE) {
                confirm_screen_color(cursor_vpt_);
                return;
            }
            if (vk == VK_LEFT)  { nudge_cursor(-1, 0); return; }
            if (vk == VK_RIGHT) { nudge_cursor(1, 0); return; }
            if (vk == VK_UP)    { nudge_cursor(0, -1); return; }
            if (vk == VK_DOWN)  { nudge_cursor(0, 1); return; }
            return;
        }
        if (vk == VK_ESCAPE) {
            if (color_picker_open_) {
                color_picker_open_ = false;
                schedule_all();
                return;
            }
            if (annotation_dropper_active_) {
                annotation_dropper_active_ = false;
                schedule_all();
                return;
            }
            if (open_dropdown_ != AudioDropdown::None) {
                open_dropdown_ = AudioDropdown::None;
                schedule_all();
                return;
            }
            cancel();
            return;
        }
        if (annotation_dropper_active_) {
            if (vk == VK_LEFT)  { nudge_cursor(-1, 0); return; }
            if (vk == VK_RIGHT) { nudge_cursor(1, 0); return; }
            if (vk == VK_UP)    { nudge_cursor(0, -1); return; }
            if (vk == VK_DOWN)  { nudge_cursor(0, 1); return; }
        }
        if (vk == 'E' && !ctrl && !has_selection_ && mode_ == OverlayMode::Screenshot) {
            instant_capture_ = !instant_capture_;
            schedule_all();
            return;
        }
        if (vk == VK_RETURN && has_selection_ && open_dropdown_ == AudioDropdown::None) {
            confirm_capture();
            return;
        }
        if (ctrl && vk == 'Z') {
            on_toolbar_click(shift ? IdRedo : IdUndo, 0);
            return;
        }
        if (ctrl && vk == 'Y') {
            on_toolbar_click(IdRedo, 0);
            return;
        }
    }

    void on_display_change() {
        if (monitors_.empty()) return;
        const auto fresh = enumerate_monitors();
        if (fresh.size() != monitors_.size()) {
            cancel();
            return;
        }
        for (size_t i = 0; i < monitors_.size(); ++i) {
            const auto& cur = monitors_[i]->info;
            const auto& nxt = fresh[i];
            if (cur.hmon != nxt.hmon || !EqualRect(&cur.rect, &nxt.rect) || cur.dpi != nxt.dpi) {
                cancel();
                return;
            }
        }
        const auto active_refreshes = query_active_display_refresh_periods();
        for (const auto& m : monitors_) {
            m->refresh_hz = usylibpp::ui::monitor_refresh_hz(m->info.hmon);
            m->refresh_period_qpc = resolve_monitor_refresh_period_qpc(m->info.hmon, m->refresh_hz, active_refreshes);
        }
        pacer_next_qpc_ = 0;
    }

    static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* mw = reinterpret_cast<MonitorWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            if (mw) mw->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(mw));
        }
        if (auto* mw = reinterpret_cast<MonitorWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
            if (msg == WM_NCDESTROY) {
                if (mw->owner && mw->owner->esc_hotkey_hwnd_ == hwnd) {
                    UnregisterHotKey(hwnd, HOTKEY_ESCAPE);
                    mw->owner->esc_hotkey_hwnd_ = nullptr;
                }
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            if (mw->owner) return mw->owner->handle(*mw, hwnd, msg, wp, lp);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT handle(MonitorWindow& mw, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_CLOSE:
            case WM_DPICHANGED:
                cancel();
                return 0;
            case WM_DISPLAYCHANGE:
                on_display_change();
                return 0;
            case WM_ERASEBKGND: return 1;
            case WM_PAINT:
                schedule_monitor(mw, true);
                ValidateRect(hwnd, nullptr);
                return 0;
            case WM_LBUTTONDOWN:
                on_lbutton_down(mw, lp);
                return 0;
            case WM_LBUTTONDBLCLK:
                if (open_dropdown_ == AudioDropdown::None && !hit_test(mw.hits, to_local_dip(mw, lp)) &&
                    has_selection_ && tool_ == DrawTool::Select && rect_contains_pt(selection_, to_virtual_px(mw, lp))) {
                    confirm_capture();
                }
                return 0;
            case WM_MOUSEMOVE:
                on_mouse_move(mw, lp);
                return 0;
            case WM_MOUSELEAVE:
                if (tooltip_hwnd_ == hwnd) {
                    const int old_id = hover_id_;
                    const int old_idx = hover_idx_;
                    hover_id_ = IdNone;
                    hover_idx_ = 0;
                    tooltip_.clear(hwnd, TIMER_TOOLTIP, true);
                    if (tooltip_.alpha.active()) start_tooltip_anim(hwnd);
                    queue_hit_dirty(mw, old_id, old_idx, mw.pending_dirty);
                    schedule_monitor(mw, false);
                }
                return 0;
            case WM_TIMER:
                if (wp == TIMER_TOOLTIP) {
                    if (tooltip_hwnd_ != hwnd || open_dropdown_ != AudioDropdown::None || drag_kind_ != DragKind::None) {
                        KillTimer(hwnd, TIMER_TOOLTIP);
                        return 0;
                    }
                    std::wstring tip_title;
                    std::wstring tip_sub;
                    const bool ok = build_tooltip(hover_id_, hover_idx_, tip_title, tip_sub);
                    if (tooltip_.on_timer(hwnd, TIMER_TOOLTIP, ok, std::move(tip_title), std::move(tip_sub), true)) {
                        start_tooltip_anim(hwnd);
                        schedule_monitor(mw);
                    }
                    return 0;
                }
                if (wp == TIMER_TOOLTIP_ANIM) {
                    const auto now = std::chrono::steady_clock::now();
                    const float dt = std::clamp(std::chrono::duration<float>(now - last_tooltip_anim_).count(), 0.001f, 0.05f);
                    last_tooltip_anim_ = now;
                    const bool moving = tooltip_.step(dt);
                    schedule_monitor(mw);
                    if (!moving) KillTimer(hwnd, TIMER_TOOLTIP_ANIM);
                    return 0;
                }
                return 0;
            case WM_LBUTTONUP:
                on_lbutton_up(mw, lp);
                return 0;
            case WM_RBUTTONDOWN:
                dismiss_tooltip();
                if (mode_ == OverlayMode::ColorPicker || mode_ == OverlayMode::RecordMonitor) {
                    cancel();
                    return 0;
                }
                if (color_picker_open_) {
                    color_picker_open_ = false;
                    schedule_all();
                } else if (annotation_dropper_active_) {
                    annotation_dropper_active_ = false;
                    schedule_all();
                } else if (open_dropdown_ != AudioDropdown::None) {
                    open_dropdown_ = AudioDropdown::None;
                    schedule_all();
                } else if (has_selection_) {
                    has_selection_ = false;
                    annotations_.clear();
                    redo_stack_.clear();
                    tool_ = DrawTool::Select;
                    hover_snap_ = is_snap_active() ? hit_snap_rect(snaps_, cursor_vpt_) : std::nullopt;
                    schedule_all();
                } else {
                    cancel();
                }
                return 0;
            case WM_MOUSEWHEEL: {
                const bool tip_vis = dismiss_tooltip();
                if (has_selection_ && tool_ != DrawTool::Select) {
                    const int steps = thick_wheel_.push(GET_WHEEL_DELTA_WPARAM(wp));
                    if (steps != 0) {
                        const auto next = static_cast<size_t>(std::clamp(static_cast<int>(thick_idx_) + steps, 0, static_cast<int>(THICKNESSES.size()) - 1));
                        if (next != thick_idx_) {
                            thick_idx_ = next;
                            schedule_all();
                        } else if (tip_vis) {
                            schedule_monitor(mw);
                        }
                    } else if (tip_vis) {
                        schedule_monitor(mw);
                    }
                } else if (tip_vis) {
                    schedule_monitor(mw);
                }
                return 0;
            }
            case WM_HOTKEY:
                if (static_cast<int>(wp) == HOTKEY_ESCAPE) {
                    const bool tip_vis = dismiss_tooltip();
                    on_key_down(VK_ESCAPE);
                    if (tip_vis && active()) schedule_monitor(mw);
                    return 0;
                }
                break;
            case WM_KEYDOWN: {
                if (wp == VK_SHIFT) {
                    if ((static_cast<uint32_t>(lp) & (1u << 30u)) == 0u) {
                        on_snap_modifier_changed();
                    }
                    return 0;
                }
                const bool tip_vis = dismiss_tooltip();
                on_key_down(static_cast<UINT>(wp));
                if (tip_vis && active()) schedule_monitor(mw);
                return 0;
            }
            case WM_KEYUP: {
                if (wp == VK_SHIFT) {
                    on_snap_modifier_changed();
                    return 0;
                }
                return 0;
            }
            case WM_SETCURSOR:
                if (LOWORD(lp) == HTCLIENT) {
                    if (current_cursor_) SetCursor(current_cursor_);
                    return TRUE;
                }
                break;
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    Shared& sh_;
    HINSTANCE inst_ = nullptr;
    OverlayMode mode_ = OverlayMode::Screenshot;
    bool has_frozen_frame_ = false;
    RECT virtual_bounds_{};
    static constexpr UINT LOUPE_TILE_SIZE = 256u;
    mutable wil::com_ptr<ID3D11Texture2D> loupe_staging_;
    mutable RECT loupe_tile_rect_{};
    mutable std::vector<uint8_t> loupe_tile_;
    SnapTargets snaps_;
    WindowInfo foreground_info_;
    std::vector<std::unique_ptr<MonitorWindow>> monitors_;
    wil::com_ptr<ID2D1StrokeStyle1> round_stroke_;
    wil::com_ptr<ID2D1StrokeStyle1> crosshair_dash_stroke_;
    wil::com_ptr<ID2D1StrokeStyle1> thin_border_dash_stroke_;

    bool has_selection_ = false;
    bool instant_capture_ = true;
    uint8_t visible_handles_mask_ = 0u;
    AudioDropdown open_dropdown_ = AudioDropdown::None;
    std::vector<AudioDeviceInfo> desktop_devices_;
    std::vector<AudioDeviceInfo> mic_devices_;
    RECT selection_{};
    std::optional<RECT> hover_snap_;
    std::optional<RECT> click_snap_candidate_;
    std::optional<LONG> snap_guide_x_;
    std::optional<LONG> snap_guide_y_;

    DragKind drag_kind_ = DragKind::None;
    POINT drag_start_{};
    RECT drag_orig_sel_{};

    DrawTool tool_ = DrawTool::Select;
    uint32_t current_color_rgb_ = PALETTE[0];
    float picker_h_ = 0.0f;
    float picker_s_ = 1.0f;
    float picker_v_ = 1.0f;
    bool color_picker_open_ = false;
    bool annotation_dropper_active_ = false;
    size_t hovered_monitor_idx_ = 0;
    POINT cursor_vpt_{};
    D2D1_RECT_F color_picker_anchor_{};
    D2D1_RECT_F picker_panel_rect_{};
    D2D1_RECT_F picker_sv_rect_{};
    D2D1_RECT_F picker_hue_rect_{};
    ID2D1DeviceContext6* picker_bmp_dc_ = nullptr;
    wil::com_ptr<ID2D1Bitmap1> picker_sv_bmp_;
    wil::com_ptr<ID2D1Bitmap1> picker_hue_bmp_;
    float picker_sv_bmp_h_ = -1.0f;
    size_t thick_idx_ = 1;
    WheelStepAccumulator thick_wheel_;
    std::vector<Annotation> annotations_;
    std::vector<Annotation> redo_stack_;
    std::optional<Annotation> active_annotation_;
    std::optional<RECT> active_ann_prev_vrect_;

    int hover_id_ = IdNone;
    int hover_idx_ = 0;
    HWND esc_hotkey_hwnd_ = nullptr;
    HWND tooltip_hwnd_ = nullptr;
    HoverTooltip tooltip_;
    std::chrono::steady_clock::time_point last_tooltip_anim_{};

    HCURSOR cursor_cross_ = nullptr;
    HCURSOR cursor_arrow_ = nullptr;
    HCURSOR cursor_hand_ = nullptr;
    HCURSOR cursor_move_ = nullptr;
    HCURSOR cursor_nwse_ = nullptr;
    HCURSOR cursor_nesw_ = nullptr;
    HCURSOR cursor_ns_ = nullptr;
    HCURSOR cursor_we_ = nullptr;
    HCURSOR current_cursor_ = nullptr;

    HANDLE pacer_timer_ = nullptr;
    int64_t pacer_next_qpc_ = 0;
    int64_t pacer_period_qpc_ = 0;
    size_t pacer_monitor_idx_ = std::numeric_limits<size_t>::max();
    bool loupe_dirty_ = false;
};

} // namespace capusy::ui
