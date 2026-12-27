#pragma once

#include "canvas.hpp"
#include "shared.hpp"
#include "window_bounds.hpp"

#include <capusy/color_logic.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <string>

namespace capusy::ui {

/// Non-activating corner preview thumbnail on the primary monitor.
/// Never steals focus, never blocks user input elsewhere, excludes itself from screen capture,
/// supports configurable width & auto-dismiss timeout, and releases GPU resources when hidden.
class ToastWindow {
public:
    explicit ToastWindow(Shared& sh) : sh_{sh} {}
    ToastWindow(const ToastWindow&) = delete;
    ToastWindow& operator=(const ToastWindow&) = delete;
    ToastWindow(ToastWindow&&) = delete;
    ToastWindow& operator=(ToastWindow&&) = delete;
    ~ToastWindow() {
        hide_immediate();
        if (hwnd_) DestroyWindow(hwnd_);
    }

    std::function<void(const std::wstring&)> on_clicked;
    std::function<void(const std::wstring&)> on_reveal;
    std::function<void(const std::wstring&, int64_t)> on_delete;

    bool create(HINSTANCE inst) {
        WNDCLASSEXW wc{.cbSize = sizeof(wc)};
        wc.lpfnWndProc = &ToastWindow::wndproc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        wc.lpszClassName = TOAST_CLASS;
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP,
            TOAST_CLASS, L"capusy preview", WS_POPUP,
            0, 0, 10, 10, nullptr, nullptr, inst, this);
        if (!hwnd_) return false;
        exclude_window_from_capture(hwnd_, true);
        cloak_window(hwnd_, true);
        return true;
    }

    [[nodiscard]] bool visible() const noexcept { return shown_; }
    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }

    void show_capture(const std::wstring& path, const Raster* raster, uint32_t cap_w, uint32_t cap_h,
                      bool is_video, bool copied, std::wstring_view video_badge = L"MP4", int64_t entry_id = 0,
                      bool saving = false, uint64_t job_id = 0) {
        if (!hwnd_ || !sh_.settings.show_corner_toast) return;
        if (!sh_.gfx.ensure_device(hwnd_)) return;

        color_mode_ = false;
        path_ = path;
        entry_id_ = entry_id;
        capture_job_id_ = job_id;
        saving_ = saving;
        save_failed_ = false;
        saving_phase_ = 0.0f;
        is_video_ = is_video;
        video_badge_.assign(video_badge.empty() ? L"MP4" : video_badge);
        copied_ = copied;
        meta_w_ = cap_w;
        meta_h_ = cap_h;

        // Position on the PRIMARY monitor's bottom-right work area
        const HMONITOR primary = MonitorFromPoint(POINT{.x = 0, .y = 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{.cbSize = sizeof(mi)};
        GetMonitorInfoW(primary, &mi);
        UINT dx = 96;
        UINT dy = 96;
        if (FAILED(GetDpiForMonitor(primary, MDT_EFFECTIVE_DPI, &dx, &dy)) || dx == 0) dx = 96;
        const float s = static_cast<float>(dx) / 96.0f;

        const float w_dip = std::clamp(sh_.settings.toast_width_dip, 160.0f, 420.0f);
        const float aspect = (cap_w > 0 && cap_h > 0) ? (static_cast<float>(cap_h) / static_cast<float>(cap_w)) : 0.5625f;
        const float img_h_dip = std::clamp(w_dip * aspect, 84.0f, w_dip * 0.72f);
        const float h_dip = img_h_dip + 34.0f;

        const int margin = static_cast<int>(std::lround(16.0f * s));
        const int raw_w = static_cast<int>(std::lround(w_dip * s));
        const int raw_h = static_cast<int>(std::lround(h_dip * s));
        const WindowRect work{.left = mi.rcWork.left, .top = mi.rcWork.top, .right = mi.rcWork.right, .bottom = mi.rcWork.bottom};
        const WindowRect desired{
            .left = mi.rcWork.right - raw_w - margin,
            .top = mi.rcWork.bottom - raw_h - margin,
            .right = mi.rcWork.right - margin,
            .bottom = mi.rcWork.bottom - margin,
        };
        const WindowRect placed = clamp_rect_to_work_area(desired, work);
        const int x = placed.left;
        const int y = placed.top;
        const int px_w = placed.width();
        const int px_h = placed.height();

        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, px_w, px_h, SWP_NOACTIVATE);
        if (!target_.ready()) {
            if (!target_.attach(sh_.gfx, hwnd_)) {
                if (sh_.on_visibility_changed) sh_.on_visibility_changed();
                return;
            }
        } else {
            (void)target_.resize(static_cast<UINT>(px_w), static_cast<UINT>(px_h));
        }

        // Upload thumbnail bitmap (downscaled if huge so VRAM footprint stays tiny)
        thumb_bmp_.reset();
        if (raster && raster->w > 0 && raster->h > 0 && raster->pixels.size() >= static_cast<size_t>(raster->w) * raster->h * 4u) {
            PendingCapture* pending = sh_.find_pending_by_job_id(job_id);
            const auto props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
            const auto max_side = static_cast<uint32_t>(std::max<int>(px_w, px_h));
            if (raster->w <= max_side * 2u && raster->h <= max_side * 2u) {
                (void)target_.dc()->CreateBitmap(D2D1::SizeU(raster->w, raster->h), raster->pixels.data(), raster->w * 4u, &props, &thumb_bmp_);
                if (pending && thumb_bmp_) {
                    pending->toast_bmp = thumb_bmp_;
                    pending->toast_bmp_epoch = sh_.gfx.epoch();
                }
            } else {
                const auto [sw, sh_px] = fit_scaled_size(raster->w, raster->h, std::max<uint32_t>(max_side, 512u));
                const Raster* src = raster;
                if (pending) {
                    const std::array<const Raster*, 3> rasters = {
                        raster,
                        pending->preview_raster.get(),
                        pending->thumb_raster.get(),
                    };
                    const std::array<RasterDimensions, 3> dims = {{
                        {.w = raster->w, .h = raster->h},
                        {
                            .w = pending->preview_raster ? pending->preview_raster->w : 0u,
                            .h = pending->preview_raster ? pending->preview_raster->h : 0u,
                        },
                        {
                            .w = pending->thumb_raster ? pending->thumb_raster->w : 0u,
                            .h = pending->thumb_raster ? pending->thumb_raster->h : 0u,
                        },
                    },};
                    const size_t chosen = select_best_downsample_source_index(dims, sw, sh_px);
                    if (rasters[chosen] &&
                        rasters[chosen]->pixels.size() >= static_cast<size_t>(rasters[chosen]->w) * rasters[chosen]->h * 4u) {
                        src = rasters[chosen];
                    }
                }

                if (src->w == sw && src->h == sh_px) {
                    (void)target_.dc()->CreateBitmap(D2D1::SizeU(sw, sh_px), src->pixels.data(), sw * 4u, &props, &thumb_bmp_);
                } else {
                    const size_t byte_size = static_cast<size_t>(sw) * sh_px * 4u;
                    if (pending && !pending->thumb_raster && byte_size < ByteBufferPool::DEFAULT_MIN_POOLED_BYTES) {
                        auto shared_thumb = std::make_shared<Raster>();
                        shared_thumb->w = sw;
                        shared_thumb->h = sh_px;
                        shared_thumb->pixels.resize_for_overwrite(byte_size);
                        downsample_bgra_nearest(src->pixels.data(), src->w, src->h,
                                                shared_thumb->pixels.data(), sw, sh_px);
                        (void)target_.dc()->CreateBitmap(D2D1::SizeU(sw, sh_px), shared_thumb->pixels.data(), sw * 4u, &props, &thumb_bmp_);
                        pending->thumb_raster = std::move(shared_thumb);
                    } else {
                        ByteBuffer pooled_scratch;
                        ByteBuffer* scratch = nullptr;
                        if (byte_size < ByteBufferPool::DEFAULT_MIN_POOLED_BYTES || !sh_.capture_pool) {
                            thumb_scratch_.resize_for_overwrite(byte_size);
                            scratch = &thumb_scratch_;
                        } else {
                            pooled_scratch = sh_.capture_pool->acquire(byte_size);
                            scratch = &pooled_scratch;
                        }
                        downsample_bgra_nearest(src->pixels.data(), src->w, src->h,
                                                scratch->data(), sw, sh_px);
                        (void)target_.dc()->CreateBitmap(D2D1::SizeU(sw, sh_px), scratch->data(), sw * 4u, &props, &thumb_bmp_);
                    }
                }
                if (pending && thumb_bmp_) {
                    pending->toast_bmp = thumb_bmp_;
                    pending->toast_bmp_epoch = sh_.gfx.epoch();
                }
            }
        }

        shown_ = true;
        fading_out_ = false;
        hovered_ = false;
        pressed_id_ = IdNone;
        elapsed_s_ = 0.0f;
        timeout_s_ = std::clamp(sh_.settings.toast_timeout_s, 1.0f, 15.0f);
        const bool animate = sh_.sys_prefs.animations_enabled;
        if (opacity_.value < 0.05f) opacity_.snap(animate ? 0.0f : 1.0f);
        opacity_.set(1.0f, animate);
        overlay_alpha_.snap(0.0f);
        btn_hover_.set(IdNone, 0, false);
        full_dirty_ = true;
        reset_draw_cache();

        render();
        cloak_window(hwnd_, false);
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, px_w, px_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        stop_anim_timer();
        ensure_anim_timer();
        if (sh_.on_visibility_changed) sh_.on_visibility_changed();
    }

    void show_color(Rgb8 rgb, std::wstring_view hex_str, std::wstring_view rgb_str, bool copied) {
        if (!hwnd_ || !sh_.settings.show_corner_toast) return;
        if (!sh_.gfx.ensure_device(hwnd_)) return;

        color_mode_ = true;
        picked_rgb_ = rgb;
        color_hex_.assign(hex_str);
        color_rgb_.assign(rgb_str);
        path_.clear();
        entry_id_ = 0;
        capture_job_id_ = 0;
        saving_ = false;
        save_failed_ = false;
        is_video_ = false;
        copied_ = copied;
        thumb_bmp_.reset();

        const HMONITOR primary = MonitorFromPoint(POINT{.x = 0, .y = 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{.cbSize = sizeof(mi)};
        GetMonitorInfoW(primary, &mi);
        UINT dx = 96;
        UINT dy = 96;
        if (FAILED(GetDpiForMonitor(primary, MDT_EFFECTIVE_DPI, &dx, &dy)) || dx == 0) dx = 96;
        const float s = static_cast<float>(dx) / 96.0f;

        const float w_dip = std::clamp(sh_.settings.toast_width_dip, 210.0f, 320.0f);
        constexpr float h_dip = 70.0f;
        const int margin = static_cast<int>(std::lround(16.0f * s));
        const int raw_w = static_cast<int>(std::lround(w_dip * s));
        const int raw_h = static_cast<int>(std::lround(h_dip * s));
        const WindowRect work{.left = mi.rcWork.left, .top = mi.rcWork.top, .right = mi.rcWork.right, .bottom = mi.rcWork.bottom};
        const WindowRect desired{
            .left = mi.rcWork.right - raw_w - margin,
            .top = mi.rcWork.bottom - raw_h - margin,
            .right = mi.rcWork.right - margin,
            .bottom = mi.rcWork.bottom - margin,
        };
        const WindowRect placed = clamp_rect_to_work_area(desired, work);
        const int x = placed.left;
        const int y = placed.top;
        const int px_w = placed.width();
        const int px_h = placed.height();

        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, px_w, px_h, SWP_NOACTIVATE);
        if (!target_.ready()) {
            if (!target_.attach(sh_.gfx, hwnd_)) {
                if (sh_.on_visibility_changed) sh_.on_visibility_changed();
                return;
            }
        } else {
            (void)target_.resize(static_cast<UINT>(px_w), static_cast<UINT>(px_h));
        }

        shown_ = true;
        fading_out_ = false;
        hovered_ = false;
        pressed_id_ = IdNone;
        elapsed_s_ = 0.0f;
        timeout_s_ = std::clamp(sh_.settings.toast_timeout_s, 1.0f, 15.0f);
        const bool animate = sh_.sys_prefs.animations_enabled;
        if (opacity_.value < 0.05f) opacity_.snap(animate ? 0.0f : 1.0f);
        opacity_.set(1.0f, animate);
        overlay_alpha_.snap(0.0f);
        btn_hover_.set(IdNone, 0, false);
        full_dirty_ = true;
        reset_draw_cache();

        render();
        cloak_window(hwnd_, false);
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, px_w, px_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        stop_anim_timer();
        ensure_anim_timer();
        if (sh_.on_visibility_changed) sh_.on_visibility_changed();
    }

    void update_capture_copied(uint64_t job_id, bool copied) {
        if (!shown_ || color_mode_ || job_id == 0 || capture_job_id_ != job_id) return;
        if (copied_ == copied) return;
        copied_ = copied;
        full_dirty_ = true;
        render();
    }

    void update_capture_saved(uint64_t job_id, const std::wstring& path, int64_t entry_id, bool ok) {
        if (!shown_ || color_mode_ || job_id == 0 || capture_job_id_ != job_id) return;
        saving_ = false;
        save_failed_ = !ok;
        if (ok) {
            path_ = path;
            entry_id_ = entry_id;
            if (hovered_ && has_actions()) {
                overlay_alpha_.set(1.0f, true);
            }
        } else {
            path_.clear();
            entry_id_ = 0;
        }
        full_dirty_ = true;
        ensure_anim_timer();
        render();
    }

    void hide_immediate() noexcept {
        if (!hwnd_) return;
        const bool was = shown_;
        stop_anim_timer();
        shown_ = false;
        fading_out_ = false;
        hovered_ = false;
        pressed_id_ = IdNone;
        entry_id_ = 0;
        capture_job_id_ = 0;
        saving_ = false;
        save_failed_ = false;
        saving_phase_ = 0.0f;
        opacity_.snap(0.0f);
        overlay_alpha_.snap(0.0f);
        btn_hover_.set(IdNone, 0, false);
        full_dirty_ = true;
        reset_draw_cache();
        std::wstring{}.swap(path_);
        thumb_bmp_.reset();
        cloak_window(hwnd_, true);
        ShowWindow(hwnd_, SW_HIDE);
        if (was && sh_.on_visibility_changed) sh_.on_visibility_changed();
    }

    void release_idle_resources() noexcept {
        if (!shown_) {
            thumb_scratch_.reset();
        }
    }

    void reset_gpu() noexcept {
        thumb_bmp_.reset();
        thumb_scratch_.reset();
        target_.release();
        full_dirty_ = true;
        reset_draw_cache();
    }

private:
    static constexpr UINT_PTR TIMER_ANIM = 1;

    enum HitId : uint8_t {
        IdNone = 0,
        IdCard = 1,
        IdBtnOpen = 2,
        IdBtnExplorer = 3,
        IdBtnDelete = 4,
    };

    struct ActionBarLayout {
        D2D1_RECT_F pill{};
        D2D1_RECT_F open_r{};
        D2D1_RECT_F explorer_r{};
        D2D1_RECT_F delete_r{};
    };

    [[nodiscard]] bool has_actions() const noexcept {
        return !color_mode_ && !saving_ && !path_.empty();
    }

    [[nodiscard]] static ActionBarLayout compute_action_bar(D2D1_SIZE_F sz) noexcept {
        const D2D1_RECT_F img_r = D2D1::RectF(6.0f, 6.0f, sz.width - 6.0f, sz.height - 30.0f);
        constexpr float btn_sz = 28.0f;
        constexpr float gap = 4.0f;
        constexpr float pad_x = 5.0f;
        constexpr float pad_y = 4.0f;
        const float pill_w = (pad_x * 2.0f) + (btn_sz * 3.0f) + (gap * 2.0f);
        const float pill_h = (pad_y * 2.0f) + btn_sz;
        const float px = img_r.left + ((width(img_r) - pill_w) * 0.5f);
        const float py = std::max(img_r.top + 6.0f, img_r.bottom - pill_h - 8.0f);
        const float bx = px + pad_x;
        const float by = py + pad_y;
        return {
            .pill = rect(px, py, pill_w, pill_h),
            .open_r = rect(bx, by, btn_sz, btn_sz),
            .explorer_r = rect(bx + btn_sz + gap, by, btn_sz, btn_sz),
            .delete_r = rect(bx + ((btn_sz + gap) * 2.0f), by, btn_sz, btn_sz),
        };
    }

    [[nodiscard]] int hit_test_action(D2D1_POINT_2F p) const noexcept {
        if (!has_actions() || !target_.ready()) return IdNone;
        const ActionBarLayout bar = compute_action_bar(target_.size());
        if (contains(bar.open_r, p)) return IdBtnOpen;
        if (contains(bar.explorer_r, p)) return IdBtnExplorer;
        if (contains(bar.delete_r, p)) return IdBtnDelete;
        return IdNone;
    }

    [[nodiscard]] D2D1_POINT_2F client_to_dip(LPARAM lp) const noexcept {
        const float inv_s = 1.0f / std::max(0.25f, target_.scale());
        return {.x = static_cast<float>(GET_X_LPARAM(lp)) * inv_s, .y = static_cast<float>(GET_Y_LPARAM(lp)) * inv_s};
    }

    void ensure_anim_timer() noexcept {
        if (!hwnd_ || timer_active_) return;
        last_tick_ = std::chrono::steady_clock::now();
        SetTimer(hwnd_, TIMER_ANIM, usylibpp::ui::refresh_timer_interval_ms(hwnd_), nullptr);
        timer_active_ = true;
    }

    void refresh_anim_timer_rate() noexcept {
        if (!hwnd_ || !timer_active_) return;
        SetTimer(hwnd_, TIMER_ANIM, usylibpp::ui::refresh_timer_interval_ms(hwnd_), nullptr);
    }

    void reposition_on_primary() {
        if (!hwnd_ || !shown_) return;
        const HMONITOR primary = MonitorFromPoint(POINT{.x = 0, .y = 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{.cbSize = sizeof(mi)};
        if (!GetMonitorInfoW(primary, &mi)) return;
        UINT dx = 96;
        UINT dy = 96;
        if (FAILED(GetDpiForMonitor(primary, MDT_EFFECTIVE_DPI, &dx, &dy)) || dx == 0) dx = 96;
        const float s = static_cast<float>(dx) / 96.0f;

        float w_dip = 0.0f;
        float h_dip = 0.0f;
        if (color_mode_) {
            w_dip = std::clamp(sh_.settings.toast_width_dip, 210.0f, 320.0f);
            h_dip = 70.0f;
        } else {
            w_dip = std::clamp(sh_.settings.toast_width_dip, 160.0f, 420.0f);
            const float aspect = (meta_w_ > 0 && meta_h_ > 0) ? (static_cast<float>(meta_h_) / static_cast<float>(meta_w_)) : 0.5625f;
            h_dip = std::clamp(w_dip * aspect, 84.0f, w_dip * 0.72f) + 34.0f;
        }

        const int margin = static_cast<int>(std::lround(16.0f * s));
        const int raw_w = static_cast<int>(std::lround(w_dip * s));
        const int raw_h = static_cast<int>(std::lround(h_dip * s));
        const WindowRect work{.left = mi.rcWork.left, .top = mi.rcWork.top, .right = mi.rcWork.right, .bottom = mi.rcWork.bottom};
        const WindowRect desired{
            .left = mi.rcWork.right - raw_w - margin,
            .top = mi.rcWork.bottom - raw_h - margin,
            .right = mi.rcWork.right - margin,
            .bottom = mi.rcWork.bottom - margin,
        };
        const WindowRect placed = clamp_rect_to_work_area(desired, work);
        const int px_w = placed.width();
        const int px_h = placed.height();

        SetWindowPos(hwnd_, HWND_TOPMOST, placed.left, placed.top, px_w, px_h, SWP_NOACTIVATE);
        if (target_.ready()) {
            (void)target_.resize(static_cast<UINT>(px_w), static_cast<UINT>(px_h));
            (void)target_.sync_dpi();
        }
        refresh_anim_timer_rate();
        full_dirty_ = true;
        reset_draw_cache();
        render();
    }

    void stop_anim_timer() noexcept {
        if (!hwnd_ || !timer_active_) return;
        KillTimer(hwnd_, TIMER_ANIM);
        timer_active_ = false;
    }

    void reset_draw_cache() noexcept {
        last_drawn_alpha_ = -1.0f;
        last_drawn_bar_w_ = -1.0f;
        last_drawn_overlay_ = -1.0f;
        last_drawn_btn_in_ = -1.0f;
        last_drawn_btn_out_ = -1.0f;
        last_drawn_btn_id_ = IdNone;
        last_drawn_btn_prev_ = IdNone;
        last_drawn_saving_ = false;
    }

    bool step_anim() {
        if (!shown_) return false;
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - last_tick_).count(), 0.001f, 0.1f);
        last_tick_ = now;

        if (saving_) {
            saving_phase_ += dt;
            if (saving_phase_ >= 1.2f) saving_phase_ -= 1.2f;
        }
        if (!hovered_ && !fading_out_ && !saving_) {
            elapsed_s_ += dt;
            if (elapsed_s_ >= timeout_s_) {
                fading_out_ = true;
                opacity_.set(0.0f, true);
            }
        }
        (void)opacity_.step(dt, fading_out_ ? 14.0f : 22.0f, 0.005f);
        (void)overlay_alpha_.step(dt, hovered_ ? 26.0f : 20.0f, 0.005f);
        const bool btn_moving = btn_hover_.step(dt);
        if (fading_out_ && opacity_.value <= 0.01f) {
            hide_immediate();
            return false;
        }
        return shown_ && (saving_ || !hovered_ || opacity_.active(0.005f) || overlay_alpha_.active(0.005f) || btn_moving);
    }

    void render(bool force_full = false) {
        if (!target_.ready()) return;
        const D2D1_SIZE_F sz = target_.size();
        const float alpha = std::clamp(opacity_.value, 0.0f, 1.0f);
        const float ov = has_actions() ? std::clamp(overlay_alpha_.value, 0.0f, 1.0f) : 0.0f;
        const float frac = std::clamp(1.0f - (elapsed_s_ / std::max(0.1f, timeout_s_)), 0.0f, 1.0f);
        const float bar_w = (sz.width - 20.0f) * frac;

        const bool need_full = force_full || full_dirty_ ||
                               saving_ || (saving_ != last_drawn_saving_) ||
                               std::abs(alpha - last_drawn_alpha_) > 0.001f ||
                               std::abs(ov - last_drawn_overlay_) > 0.001f ||
                               hovered_ != last_drawn_hovered_ ||
                               btn_hover_.id != last_drawn_btn_id_ ||
                               btn_hover_.prev_id != last_drawn_btn_prev_ ||
                               std::abs(btn_hover_.in_anim.value - last_drawn_btn_in_) > 0.002f ||
                               std::abs(btn_hover_.out_anim.value - last_drawn_btn_out_) > 0.002f;
        if (!need_full && std::abs(bar_w - last_drawn_bar_w_) < 0.25f) {
            return;
        }

        const D2D1_RECT_F bar_dirty = D2D1::RectF(8.0f, sz.height - 8.0f, sz.width - 8.0f, sz.height - 1.0f);
        const std::span<const D2D1_RECT_F> dirty_span = need_full
            ? std::span<const D2D1_RECT_F>{}
            : std::span<const D2D1_RECT_F>{&bar_dirty, 1};

        std::vector<Hit> unused;
        const bool ok = target_.render_frame(need_full, dirty_span, WindowTarget::PresentMode::Immediate, [&](std::optional<D2D1_RECT_F> clip, bool) {
            Canvas cv{target_, sh_.fonts, unused, default_theme(), clip, alpha};
            const D2D1_RECT_F card = D2D1::RectF(1.0f, 1.0f, sz.width - 1.0f, sz.height - 1.0f);
            cv.fill_round(card, 12.0f, with_alpha(cv.theme().surface, 0.96f));
            cv.stroke_round(card, 12.0f, hovered_ ? cv.theme().primary : cv.theme().outline_variant, hovered_ ? 1.5f : 1.0f);

            if (color_mode_) {
                const D2D1_RECT_F sw = rect(10.0f, 10.0f, 44.0f, 44.0f);
                cv.fill_round(sw, 9.0f, hex(rgb_to_u32(picked_rgb_)));
                cv.stroke_round(sw, 9.0f, with_alpha(cv.theme().on_surface, 0.35f), 1.0f);

                const float tx = sw.right + 10.0f;
                const float tw = std::max(40.0f, sz.width - tx - 10.0f);
                FixedWString<48> line1{color_hex_.view()};
                if (copied_) line1.append(L"  •  Copied");
                cv.text(line1, rect(tx, 11.0f, tw, 22.0f), Font::BodySemi, cv.theme().on_surface);
                cv.text(color_rgb_, rect(tx, 33.0f, tw, 20.0f), Font::MonoSmall, cv.theme().on_surface_variant);
            } else {
                const D2D1_RECT_F img_r = D2D1::RectF(6.0f, 6.0f, sz.width - 6.0f, sz.height - 30.0f);
                cv.fill_round(img_r, 8.0f, cv.theme().surface_lowest);
                if (thumb_bmp_) {
                    cv.fill_bitmap_round(thumb_bmp_.get(), img_r, 8.0f, ThumbFit::Contain);
                } else {
                    cv.icon(is_video_ ? glyph::video : glyph::photo, img_r, cv.theme().primary, Font::IconLarge);
                }

                if (is_video_) {
                    const D2D1_RECT_F badge = rect(img_r.right - 46.0f, img_r.top + 6.0f, 40.0f, 18.0f);
                    cv.fill_round(badge, 5.0f, with_alpha(cv.theme().surface_lowest, 0.85f));
                    cv.text(video_badge_, badge, Font::Label, cv.theme().amber, Align::Center);
                } else if (saving_) {
                    const float pulse = 0.45f + (0.55f * (0.5f + (0.5f * std::sin(saving_phase_ * 5.2359877f))));
                    const D2D1_RECT_F badge = rect(img_r.right - 74.0f, img_r.top + 6.0f, 68.0f, 20.0f);
                    cv.fill_round(badge, 6.0f, with_alpha(cv.theme().surface_lowest, 0.88f));
                    cv.stroke_round(badge, 6.0f, with_alpha(cv.theme().outline_variant, 0.7f), 1.0f);
                    cv.fill_circle({.x = badge.left + 10.0f, .y = badge.top + 10.0f}, 3.2f, with_alpha(cv.theme().primary, pulse));
                    cv.text(L"Saving…", rect(badge.left + 17.0f, badge.top, width(badge) - 21.0f, height(badge)),
                            Font::Label, cv.theme().on_surface);
                }

                // Hover-only quick action pill (Open, Show in Explorer, Delete)
                if (ov > 0.005f) {
                    const Canvas::ScopedOpacity ov_scope{cv, ov};
                    cv.fill_round(img_r, 8.0f, hex(0x000000, 0.24f));

                    const ActionBarLayout bar = compute_action_bar(sz);
                    cv.shadow(bar.pill, 10.0f, 6.0f, 0.36f);
                    cv.fill_round(bar.pill, 10.0f, with_alpha(cv.theme().surface_low, 0.94f));
                    cv.stroke_round(bar.pill, 10.0f, with_alpha(cv.theme().outline_variant, 0.85f), 1.0f);

                    const auto draw_action_btn = [&](D2D1_RECT_F r, wchar_t icon_g, int id, bool danger) {
                        const float ha = btn_hover_.alpha(id);
                        if (ha > 0.005f) {
                            const D2D1_COLOR_F bg = danger
                                ? with_alpha(cv.theme().error_container, 0.85f * ha)
                                : with_alpha(cv.theme().surface_highest, 0.95f * ha);
                            cv.fill_round(r, 7.0f, bg);
                        }
                        const D2D1_COLOR_F fg = danger
                            ? lerp_color(cv.theme().on_surface_variant, cv.theme().error, ha)
                            : lerp_color(cv.theme().on_surface_variant, cv.theme().on_surface, ha);
                        cv.icon(icon_g, r, fg, Font::IconSmall);
                    };

                    draw_action_btn(bar.open_r, glyph::open, IdBtnOpen, false);
                    draw_action_btn(bar.explorer_r, glyph::folder, IdBtnExplorer, false);
                    draw_action_btn(bar.delete_r, glyph::del, IdBtnDelete, true);
                }

                // Footer metadata (or hovered action label)
                const D2D1_RECT_F footer_r = D2D1::RectF(10.0f, sz.height - 28.0f, sz.width - 10.0f, sz.height - 6.0f);
                if (has_actions() && hovered_ && btn_hover_.id != IdNone) {
                    const std::wstring_view action_lbl =
                        btn_hover_.id == IdBtnOpen     ? std::wstring_view{L"Open media"}
                      : btn_hover_.id == IdBtnExplorer ? std::wstring_view{L"Show in Explorer"}
                      : btn_hover_.id == IdBtnDelete   ? std::wstring_view{L"Delete to Recycle Bin"}
                                                       : std::wstring_view{};
                    const D2D1_COLOR_F action_fg =
                        btn_hover_.id == IdBtnDelete ? cv.theme().error : cv.theme().primary;
                    cv.text(action_lbl, footer_r, Font::Caption, action_fg);
                } else if (saving_ && hovered_) {
                    cv.text(L"Saving to disk…", footer_r, Font::Caption, cv.theme().primary);
                } else {
                    FixedWString<64> meta;
                    if (meta_w_ > 0 && meta_h_ > 0) {
                        meta.assign(to_fixed_wstr<16>(meta_w_));
                        meta.append(L"×");
                        meta.append(to_fixed_wstr<16>(meta_h_));
                    } else {
                        meta.assign(L"Captured");
                    }
                    if (copied_) meta.append(L"  •  Copied");
                    if (saving_) {
                        meta.append(L"  •  Saving…");
                    } else if (save_failed_) {
                        meta.append(L"  •  Save failed");
                    }
                    cv.text(meta, footer_r, Font::Caption, save_failed_ ? cv.theme().error : cv.theme().on_surface_variant);
                }
            }

            // Indeterminate saving sweep or auto-hide countdown bar
            const float track_w = std::max(0.0f, sz.width - 20.0f);
            if (saving_ && track_w > 4.0f) {
                const D2D1_RECT_F track_r = rect(10.0f, sz.height - 5.0f, track_w, 2.5f);
                cv.fill_round(track_r, 1.2f, with_alpha(cv.theme().surface_highest, 0.7f));
                const float t = std::clamp(saving_phase_ / 1.2f, 0.0f, 1.0f);
                const float eased = t * t * (3.0f - (2.0f * t));
                const float seg_w = track_w * 0.34f;
                const float seg_l = 10.0f + ((track_w + seg_w) * eased) - seg_w;
                const float cl = std::max(10.0f, seg_l);
                const float cr = std::min(10.0f + track_w, seg_l + seg_w);
                if (cr > cl + 1.0f) {
                    cv.fill_round(D2D1::RectF(cl, sz.height - 5.0f, cr, sz.height - 2.5f), 1.2f, with_alpha(cv.theme().primary, 0.9f));
                }
            } else if (bar_w > 1.0f) {
                cv.fill_round(rect(10.0f, sz.height - 5.0f, bar_w, 2.5f), 1.2f, with_alpha(cv.theme().primary, 0.85f));
            }
        });
        if (ok) {
            full_dirty_ = false;
            last_drawn_alpha_ = alpha;
            last_drawn_overlay_ = ov;
            last_drawn_hovered_ = hovered_;
            last_drawn_bar_w_ = bar_w;
            last_drawn_btn_id_ = btn_hover_.id;
            last_drawn_btn_prev_ = btn_hover_.prev_id;
            last_drawn_btn_in_ = btn_hover_.in_anim.value;
            last_drawn_btn_out_ = btn_hover_.out_anim.value;
            last_drawn_saving_ = saving_;
        }
    }

    static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        }
        auto* self = reinterpret_cast<ToastWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
        switch (msg) {
            case WM_MOUSEACTIVATE: return MA_NOACTIVATE; // NEVER steal focus!
            case WM_ERASEBKGND: return 1;
            case WM_DISPLAYCHANGE:
            case WM_DPICHANGED:
                if (self->shown_) {
                    self->reposition_on_primary();
                }
                return 0;
            case WM_SETTINGCHANGE:
                if (self->shown_ && usylibpp::ui::is_workarea_change(wp)) {
                    self->reposition_on_primary();
                }
                return 0;
            case WM_TIMER:
                if (wp == TIMER_ANIM) {
                    const bool keep_going = self->step_anim();
                    if (!keep_going) {
                        self->stop_anim_timer();
                    }
                    if (self->shown_) {
                        self->render();
                    }
                }
                return 0;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                BeginPaint(hwnd, &ps);
                if (self->shown_) self->render();
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_MOUSEMOVE: {
                bool changed = false;
                if (!self->hovered_) {
                    self->hovered_ = true;
                    changed = true;
                    if (self->has_actions()) {
                        self->overlay_alpha_.set(1.0f, true);
                    }
                    if (self->fading_out_) {
                        self->fading_out_ = false;
                        self->opacity_.set(1.0f, true);
                    }
                    TRACKMOUSEEVENT tme{.cbSize = sizeof(tme), .dwFlags = TME_LEAVE, .hwndTrack = hwnd};
                    TrackMouseEvent(&tme);
                }
                if (self->has_actions()) {
                    const int hit = self->hit_test_action(self->client_to_dip(lp));
                    if (self->btn_hover_.set(hit, 0, true)) {
                        changed = true;
                    }
                }
                if (changed) {
                    self->full_dirty_ = true;
                    self->ensure_anim_timer();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_MOUSELEAVE:
                self->hovered_ = false;
                self->pressed_id_ = IdNone;
                self->overlay_alpha_.set(0.0f, true);
                self->btn_hover_.set(IdNone, 0, true);
                self->full_dirty_ = true;
                if (self->shown_) {
                    self->ensure_anim_timer();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONDOWN: {
                const int hit = self->hit_test_action(self->client_to_dip(lp));
                self->pressed_id_ = (hit != IdNone) ? hit : IdCard;
                return 0;
            }
            case WM_LBUTTONUP: {
                const int hit = self->hit_test_action(self->client_to_dip(lp));
                const int up_id = (hit != IdNone) ? hit : IdCard;
                const int down_id = self->pressed_id_;
                self->pressed_id_ = IdNone;
                if (down_id != IdNone && down_id != up_id) return 0;
                if (self->saving_) return 0;

                const std::wstring p = self->path_;
                const int64_t eid = self->entry_id_;
                self->hide_immediate();
                if (p.empty()) return 0;
                if (up_id == IdBtnExplorer) {
                    if (self->on_reveal) self->on_reveal(p);
                } else if (up_id == IdBtnDelete) {
                    if (self->on_delete) self->on_delete(p, eid);
                } else {
                    if (self->on_clicked) self->on_clicked(p);
                }
                return 0;
            }
            case WM_RBUTTONUP:
                self->hide_immediate();
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    Shared& sh_;
    HWND hwnd_ = nullptr;
    WindowTarget target_;
    wil::com_ptr<ID2D1Bitmap1> thumb_bmp_;
    ByteBuffer thumb_scratch_;
    std::wstring path_;
    int64_t entry_id_ = 0;
    uint64_t capture_job_id_ = 0;
    bool saving_ = false;
    bool save_failed_ = false;
    float saving_phase_ = 0.0f;
    uint32_t meta_w_ = 0;
    uint32_t meta_h_ = 0;
    bool is_video_ = false;
    FixedWString<16> video_badge_{L"MP4"};
    bool color_mode_ = false;
    Rgb8 picked_rgb_{};
    FixedWString<16> color_hex_;
    FixedWString<32> color_rgb_;
    bool copied_ = false;
    bool shown_ = false;
    bool fading_out_ = false;
    bool hovered_ = false;
    bool timer_active_ = false;
    int pressed_id_ = IdNone;
    float elapsed_s_ = 0.0f;
    float timeout_s_ = 4.0f;
    AnimFloat opacity_;
    AnimFloat overlay_alpha_;
    HoverTracker btn_hover_;
    std::chrono::steady_clock::time_point last_tick_{};
    bool full_dirty_ = true;
    float last_drawn_alpha_ = -1.0f;
    float last_drawn_overlay_ = -1.0f;
    bool last_drawn_hovered_ = false;
    float last_drawn_bar_w_ = -1.0f;
    int last_drawn_btn_id_ = IdNone;
    int last_drawn_btn_prev_ = IdNone;
    float last_drawn_btn_in_ = -1.0f;
    float last_drawn_btn_out_ = -1.0f;
    bool last_drawn_saving_ = false;
};

} // namespace capusy::ui
