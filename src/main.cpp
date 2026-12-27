// capusy.exe — lightweight, Per-Monitor DPI-aware Win32 + Direct2D 1.3 screenshot & region recording app.
// Stays tiny in the system tray, registers global hotkeys directly for zero-latency freezeframes and
// unthrottled rapid-fire captures, and releases GPU/UI resources whenever all windows are hidden.

#include <capusy/capture.hpp>
#include <capusy/cli.hpp>
#include <capusy/recorder.hpp>
#include <capusy/ui/history_window.hpp>
#include <capusy/ui/recording_overlay.hpp>
#include <capusy/ui/region_overlay.hpp>
#include <capusy/ui/settings_window.hpp>
#include <capusy/ui/toast_window.hpp>

#include "resource.h"

#if defined(USYLIBPP_ENABLE_MIMALLOC) && __has_include(<mimalloc.h>)
#include <mimalloc.h>
#define CAPUSY_HAS_MIMALLOC_HEADER 1
#endif

#include <shellapi.h>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace {

using namespace capusy;
using namespace capusy::ui;

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT TRAY_ID = 1;
constexpr int HOTKEY_BASE_ID = 100;
constexpr UINT_PTR TIMER_IDLE_TRIM = 50;
constexpr UINT_PTR TIMER_REC_TRAY = 51;
constexpr UINT_PTR TIMER_CLIPBOARD_TRIM = 52;
constexpr UINT CLIPBOARD_TRIM_DELAY_MS = 8000;

enum TrayMenuId : uint8_t {
    IdTrayFull = 200,
    IdTrayRegion,
    IdTrayFullRecord,
    IdTrayRecord,
    IdTrayStopRecord,
    IdTrayCancelRecord,
    IdTrayColorPicker,
    IdTrayHistory,
    IdTrayOpenFolder,
    IdTraySettings,
    IdTrayUpdate,
    IdTrayQuit,
};

struct EncodeJob {
    uint64_t job_id = 0;
    std::shared_ptr<const Raster> raster;
    std::shared_ptr<CapturePipelineState> state;
    fs::path path;
    CaptureMode mode = CaptureMode::Full;
    int64_t created_at = 0;
    ImageFormat image_format = ImageFormat::Png;
    int image_quality = 90;
    bool auto_copy_clipboard = false;
    bool need_preview_downsample = false;
    WindowInfo window_info;
};

struct DiskWriteJob {
    uint64_t job_id = 0;
    std::shared_ptr<CapturePipelineState> state;
    fs::path path;
    CaptureEntry entry;
    bool file_already_written = false;
};

class CapusyApp {
public:
    bool init(HINSTANCE inst, CliAction startup_action = CliAction::None, int startup_settings_tab = 0) {
        inst_ = inst;
        sh_.settings = load_settings();
        sh_.update_state = load_update_state();
        (void)sh_.history.open(history_db_path());

        if (!sh_.gfx.init(sh_.settings.hardware_acceleration)) {
            MessageBoxW(nullptr, L"Failed to initialize Direct3D / Direct2D 1.3.", APP_NAME, MB_ICONERROR | MB_OK);
            return false;
        }
        if (!sh_.fonts.init(sh_.gfx.dwrite(), sh_.sys_prefs.text_scale)) {
            MessageBoxW(nullptr, L"Failed to initialize DirectWrite fonts.", APP_NAME, MB_ICONERROR | MB_OK);
            return false;
        }

        taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
        WNDCLASSEXW wc{.cbSize = sizeof(wc)};
        wc.lpfnWndProc = &CapusyApp::tray_wndproc;
        wc.hInstance = inst;
        wc.lpszClassName = TRAY_CLASS;
        RegisterClassExW(&wc);
        tray_hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, TRAY_CLASS, APP_NAME, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, this);
        if (!tray_hwnd_) return false;
        ChangeWindowMessageFilterEx(tray_hwnd_, msg_open_history(), MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(tray_hwnd_, msg_open_settings(), MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(tray_hwnd_, msg_cli_action(), MSGFLT_ALLOW, nullptr);
        sh_.call_hwnd.store(tray_hwnd_, std::memory_order_release);
        session_power_guard_.attach(tray_hwnd_);
        (void)audio_watcher_.start(tray_hwnd_, WM_APP_AUDIO_DEVICES);

        history_win_ = std::make_unique<HistoryWindow>(sh_);
        settings_win_ = std::make_unique<SettingsWindow>(sh_);
        toast_win_ = std::make_unique<ToastWindow>(sh_);
        region_overlay_ = std::make_unique<RegionOverlay>(sh_);
        rec_overlay_ = std::make_unique<RecordingOverlay>(sh_);

        if (!history_win_->create(inst) || !settings_win_->create(inst) || !toast_win_->create(inst)) {
            return false;
        }

        wire_callbacks();
        start_capture_workers();
        add_tray();
        register_hotkeys(true);

        if (startup_action != CliAction::None) {
            PostMessageW(tray_hwnd_, msg_cli_action(),
                         static_cast<WPARAM>(startup_action),
                         static_cast<LPARAM>(startup_settings_tab));
        }
        settings_win_->maybe_auto_check_updates();

        // Start lean: drop initial GPU device until first UI window or capture opens.
        schedule_idle_trim();
        return true;
    }

    int run() {
        return usylibpp::ui::run_vsync_message_loop(settings_win_, history_win_, region_overlay_);
    }

    void shutdown() {
        sh_.call_hwnd.store(nullptr, std::memory_order_release);
        if (settings_win_) settings_win_->stop_background_jobs();
        unregister_hotkeys();
        remove_tray();
        if (region_overlay_) region_overlay_->cancel();
        if (rec_overlay_) rec_overlay_->hide();
        recorder_.stop_sync();
        stop_capture_workers();
        sh_.pending_captures.clear();
        sh_.thumbs.stop();
        sh_.previews.stop();
        if (toast_win_) toast_win_->hide_immediate();
        if (history_win_) history_win_->hide();
        if (settings_win_) settings_win_->hide();
        (void)OleFlushClipboard();
        sh_.wgc_staging.reset();
        if (sh_.capture_pool) sh_.capture_pool->trim();
        sh_.history.close();
        if (tray_hwnd_) {
            audio_watcher_.stop();
            session_power_guard_.detach();
            MSG leftover;
            while (PeekMessageW(&leftover, tray_hwnd_, WM_APP_CALL, WM_APP_CALL, PM_REMOVE)) {
                if (leftover.lParam) delete reinterpret_cast<std::function<void()>*>(leftover.lParam);
            }
            DestroyWindow(tray_hwnd_);
            tray_hwnd_ = nullptr;
        }
    }

private:
    void wire_callbacks() {
        sh_.gfx.on_device_changed = [this] {
            sh_.wgc_staging.reset();
            sh_.clear_pending_gpu_bitmaps();
            sh_.thumbs.reset_gpu();
            sh_.previews.reset_gpu();
            if (history_win_) history_win_->reset_gpu();
            if (settings_win_) settings_win_->reset_gpu();
            if (toast_win_) toast_win_->reset_gpu();
            if (region_overlay_) region_overlay_->reset_gpu();
            if (rec_overlay_) rec_overlay_->reset_gpu();
        };

        sh_.on_capture_full = [this] { trigger_full_screenshot(); };
        sh_.on_capture_region = [this] { trigger_region_screenshot(); };
        sh_.on_toggle_full_record = [this] { trigger_full_recording(); };
        sh_.on_toggle_record = [this] { trigger_toggle_recording(); };
        sh_.on_color_picker = [this] { trigger_color_picker(); };
        sh_.on_open_history = [this] {
            history_win_->show();
            settings_win_->maybe_auto_check_updates();
        };
        sh_.on_open_folder = [this] { open_current_captures_folder(); };
        sh_.on_open_settings = [this](int tab) {
            settings_win_->show(tab);
            settings_win_->maybe_auto_check_updates();
        };
        sh_.on_reload_hotkeys = [this] { register_hotkeys(false); };
        sh_.on_suspend_hotkeys = [this](bool suspend) {
            if (suspend) {
                unregister_hotkeys();
            } else {
                register_hotkeys(false);
            }
        };
        sh_.clipboard_tracker.set_on_tracked([this] { schedule_clipboard_trim(); });
        sh_.on_test_toast = [this] {
            if (!sh_.gfx.ensure_device(nullptr)) return;
            if (auto cap = capture_virtual_screen(false, sh_.gfx.d3d(), &sh_.wgc_staging, sh_.capture_pool.get())) {
                toast_win_->show_capture(L"", &cap->raster, cap->raster.w, cap->raster.h, false, false);
            }
            schedule_clipboard_trim();
        };
        sh_.on_visibility_changed = [this] { schedule_idle_trim(); };
        sh_.on_history_changed = [this] {
            if (history_win_ && history_win_->visible()) history_win_->reload_entries(true);
            if (settings_win_ && settings_win_->visible()) settings_win_->refresh_history_stats();
        };
        sh_.on_redraw_all = [this] {
            if (history_win_ && history_win_->visible()) history_win_->invalidate();
            if (settings_win_ && settings_win_->visible()) settings_win_->sync_and_invalidate();
        };
        sh_.on_modal_sizemove = [this](bool active) {
            if (history_win_) history_win_->set_modal_sizemove(active);
        };
        sh_.on_update_balloon = [this](std::wstring_view ver_label) {
            balloon_target_tab_ = SettingsWindow::TAB_ABOUT;
            show_balloon(ulp::str::concat_strings(L"Update available: capusy ", ver_label, L". Click to open Settings -> About."), NIIF_INFO);
        };

        toast_win_->on_clicked = [](const std::wstring& path) {
            if (!path.empty()) (void)open_file(path);
        };
        toast_win_->on_reveal = [](const std::wstring& path) {
            if (!path.empty()) (void)reveal_in_explorer(path);
        };
        toast_win_->on_delete = [this](const std::wstring& path, int64_t entry_id) {
            if (path.empty()) return;
            if (history_win_) history_win_->close_video_if_matching(path);
            if (entry_id > 0) {
                (void)sh_.history.remove(entry_id);
                sh_.thumbs.evict(static_cast<uint64_t>(entry_id));
                sh_.previews.evict(static_cast<uint64_t>(entry_id));
            }
            sh_.recycle_bin.enqueue(path);
            if (sh_.on_history_changed) sh_.on_history_changed();
        };

        region_overlay_->on_screenshot_captured = [this](Raster&& raster, WindowInfo&& win_info) {
            enqueue_save(std::move(raster), CaptureMode::Region, std::move(win_info));
        };
        region_overlay_->on_record_region_selected = [this](RECT region, WindowInfo&& win_info) {
            start_recording(region, std::move(win_info), false);
        };
        region_overlay_->on_record_monitor_selected = [this](RECT region, WindowInfo&& win_info) {
            start_recording(region, std::move(win_info), true);
        };
        region_overlay_->on_color_picked = [this](Rgb8 rgb) {
            const FixedWString<16> hex_str = format_hex_rgb(rgb);
            const FixedWString<32> rgb_str = format_rgb_label(rgb);
            const bool copied = set_clipboard_text(tray_hwnd_, hex_str.view());
            if (sh_.settings.show_corner_toast) {
                toast_win_->show_color(rgb, hex_str.view(), rgb_str.view(), copied);
            }
            schedule_idle_trim();
        };
        region_overlay_->on_closed = [this] { schedule_idle_trim(); };

        rec_overlay_->on_stop_clicked = [this] { stop_recording(); };
        rec_overlay_->on_cancel_clicked = [this] { cancel_recording(); };

        recorder_.on_finished = [this](RecordingResult&& res) {
            sh_.call([this, res = std::move(res)] mutable {
                on_recording_finished(std::move(res));
            });
        };
    }

    // ------------------------------------------------------------------------------------------
    // Instant Unthrottled Capture Pipeline
    // ------------------------------------------------------------------------------------------

    void trigger_full_screenshot() {
        // Immediate capture with zero rate limits! Keep the shared GPU device warm so WGC and ToastWindow reuse it.
        if (!sh_.gfx.ensure_device(nullptr)) return;
        // Return any already-saved clipboard Raster buffer to `capture_pool` before acquiring a new capture buffer.
        if (sh_.settings.auto_copy_clipboard) {
            sh_.clipboard_tracker.trim_all();
        }
        WindowInfo win_info = foreground_window_info();
        auto cap = capture_virtual_screen(sh_.settings.capture_cursor, sh_.gfx.d3d(), &sh_.wgc_staging, sh_.capture_pool.get());
        if (!cap) {
            schedule_idle_trim();
            return;
        }
        enqueue_save(std::move(cap->raster), CaptureMode::Full, std::move(win_info));
    }

    void trigger_region_screenshot() {
        if (region_overlay_->active()) {
            const bool same = (region_overlay_->mode() == OverlayMode::Screenshot);
            region_overlay_->cancel();
            if (same) return;
        }
        (void)region_overlay_->start(inst_, OverlayMode::Screenshot, sh_.settings.capture_cursor);
    }

    void trigger_toggle_recording() {
        if (recorder_.recording()) {
            stop_recording();
            return;
        }
        if (region_overlay_->active()) {
            const bool same = (region_overlay_->mode() == OverlayMode::RecordRegion);
            region_overlay_->cancel();
            if (same) return;
        }
        (void)region_overlay_->start(inst_, OverlayMode::RecordRegion, false);
    }

    void trigger_full_recording() {
        if (recorder_.recording()) {
            stop_recording();
            return;
        }
        if (region_overlay_->active()) {
            const bool same = (region_overlay_->mode() == OverlayMode::RecordMonitor);
            region_overlay_->cancel();
            if (same) return;
        }
        const auto mons = enumerate_monitors();
        if (mons.empty()) return;
        if (mons.size() == 1) {
            WindowInfo win_info = foreground_window_info();
            start_recording(mons[0].rect, std::move(win_info), true);
            return;
        }
        (void)region_overlay_->start(inst_, OverlayMode::RecordMonitor, false);
    }

    void trigger_color_picker() {
        if (region_overlay_->active()) {
            const bool same = (region_overlay_->mode() == OverlayMode::ColorPicker);
            region_overlay_->cancel();
            if (same) return;
        }
        (void)region_overlay_->start(inst_, OverlayMode::ColorPicker, false);
    }

    void open_current_captures_folder() const {
        (void)open_file(resolve_current_capture_dir(sh_.settings).wstring());
    }

    void start_recording(RECT region, WindowInfo win_info, bool force_tray_only) {
        if (recorder_.recording()) return;
        const RecordFormat fmt = sh_.settings.resolved_record_format();
        const fs::path out = make_capture_path(resolve_save_dir(sh_.settings), record_format_ext(fmt), sh_.settings.split_by_month);
        RecordingConfig cfg{
            .format = fmt,
            .codec = sh_.settings.resolved_record_codec(),
            .h264_profile = sh_.settings.resolved_h264_profile(),
            .rate_control = sh_.settings.resolved_rate_control(),
            .fps = sh_.settings.record_fps,
            .bitrate_mbps = sh_.settings.record_bitrate_mbps,
            .quality = sh_.settings.record_quality,
            .scale_pct = sh_.settings.record_scale_pct,
            .keyframe_s = sh_.settings.record_keyframe_s,
            .hw_accel = sh_.settings.record_hw_accel,
            .fragmented_mp4 = sh_.settings.record_fragmented_mp4,
            .audio_bitrate_kbps = sh_.settings.record_audio_bitrate_kbps,
            .audio_sample_rate = sh_.settings.record_audio_sample_rate,
            .audio_channels = sh_.settings.record_audio_channels,
            .gif_colors = sh_.settings.record_gif_colors,
            .gif_dither = sh_.settings.record_gif_dither,
            .include_cursor = sh_.settings.record_cursor,
            .record_desktop_audio = sh_.settings.record_desktop_audio,
            .record_mic_audio = sh_.settings.record_mic_audio,
            .desktop_device_id = sh_.settings.record_desktop_device_id,
            .mic_device_id = sh_.settings.record_mic_device_id,
        };
        if (!recorder_.start(region, out, std::move(cfg))) {
            balloon_target_tab_ = SettingsWindow::TAB_RECORDING;
            show_balloon(force_tray_only ? L"Failed to start full-screen recording." : L"Failed to start region recording.", NIIF_ERROR);
            schedule_idle_trim();
            return;
        }
        pending_record_window_ = std::move(win_info);
        pending_record_end_window_ = {};
        recording_stopping_ = false;
        sh_.recording_active = true;

        bool tray_only = force_tray_only;
        if (!tray_only) {
            const RECT rec_r = recorder_.region();
            const HMONITOR mon = MonitorFromRect(&rec_r, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{.cbSize = sizeof(mi)};
            if (mon && GetMonitorInfoW(mon, &mi)) {
                UINT dx = 96;
                UINT dy = 96;
                if (FAILED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) || dx == 0) dx = 96;
                const float s = static_cast<float>(dx) / 96.0f;
                tray_only = should_use_tray_recording_mode(
                    {.left = rec_r.left, .top = rec_r.top, .right = rec_r.right, .bottom = rec_r.bottom},
                    {.left = mi.rcWork.left, .top = mi.rcWork.top, .right = mi.rcWork.right, .bottom = mi.rcWork.bottom},
                    static_cast<int>(std::lround(40.0f * s)),
                    static_cast<int>(std::lround(10.0f * s)));
            }
        }
        if (!tray_only) {
            (void)rec_overlay_->show(inst_, recorder_.region(), &recorder_);
        }
        update_tray_recording_visuals(true);
        if (tray_hwnd_) SetTimer(tray_hwnd_, TIMER_REC_TRAY, 500, nullptr);
        if (history_win_->visible()) history_win_->invalidate();
        if (settings_win_->visible()) settings_win_->invalidate();
    }

    void stop_recording() {
        if (!recorder_.recording() || recording_stopping_) return;
        pending_record_end_window_ = foreground_window_info();
        recording_stopping_ = true;
        recorder_.request_stop();
        rec_overlay_->hide();
        if (tray_hwnd_) KillTimer(tray_hwnd_, TIMER_REC_TRAY);
        update_tray_recording_visuals(false);
    }

    void cancel_recording() {
        if (!recorder_.recording() || recording_stopping_) return;
        recording_stopping_ = true;
        recorder_.request_cancel();
        rec_overlay_->hide();
        if (tray_hwnd_) KillTimer(tray_hwnd_, TIMER_REC_TRAY);
        update_tray_recording_visuals(false);
    }

    void on_recording_finished(RecordingResult res) {
        recorder_.stop_sync();
        sh_.recording_active = false;
        recording_stopping_ = false;
        rec_overlay_->hide();
        if (tray_hwnd_) KillTimer(tray_hwnd_, TIMER_REC_TRAY);
        update_tray_recording_visuals(false);
        WindowInfo win_info = std::move(pending_record_window_);
        const WindowInfo end_win_info = std::move(pending_record_end_window_);
        pending_record_window_ = {};
        pending_record_end_window_ = {};
        if (history_win_->visible()) history_win_->invalidate();
        if (settings_win_->visible()) settings_win_->invalidate();
        if (res.cancelled) {
            schedule_idle_trim();
            return;
        }
        if (!res.ok) {
            if (!res.error.empty()) {
                balloon_target_tab_ = SettingsWindow::TAB_RECORDING;
                show_balloon(to_wide(res.error), NIIF_ERROR);
            }
            schedule_idle_trim();
            return;
        }

        if (same_process_name(win_info.process_name, end_win_info.process_name)) {
            const fs::path renamed = apply_capture_prefix(res.path, to_wide(win_info.process_name));
            if (renamed != res.path) {
                std::error_code ec;
                fs::rename(res.path, renamed, ec);
                if (!ec) res.path = renamed;
            }
        }

        CaptureEntry entry;
        entry.path = to_utf8(res.path.wstring());
        entry.kind = CaptureKind::Video;
        entry.mode = CaptureMode::Recording;
        entry.created_at = unix_now();
        entry.width = res.width;
        entry.height = res.height;
        entry.size_bytes = res.size_bytes;
        entry.duration_ms = res.duration_ms;
        entry.window_title = std::move(win_info.title);
        entry.process_name = std::move(win_info.process_name);
        entry.format = res.format_label.empty() ? "MP4" : std::move(res.format_label);
        (void)sh_.history.insert(entry);

        bool copied = false;
        if (sh_.settings.auto_copy_clipboard) {
            copied = copy_capture_to_clipboard(res.path.wstring(), false, {}, &sh_.clipboard_tracker, sh_.gfx.wic());
        }
        if (history_win_->visible()) history_win_->reload_entries(false);
        if (sh_.settings.show_corner_toast) {
            const std::wstring badge = to_wide(entry.format);
            toast_win_->show_capture(res.path.wstring(), res.first_frame ? &*res.first_frame : nullptr,
                                     res.width, res.height, true, copied, badge, entry.id);
        }
        schedule_idle_trim();
    }

    void start_capture_workers() {
        encode_stop_ = false;
        disk_stop_ = false;

        // Stage 1: CPU in-memory image encoding (unblocks PNG clipboard format as soon as encoded, zero disk I/O)
        encoder_thread_ = std::jthread([this] {
            const ulp::win::COMWrapper<false> com{static_cast<DWORD>(COINIT_MULTITHREADED)};
            wil::com_ptr<IWICImagingFactory> wic;
            (void)CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
            ui::ByteBuffer encode_scratch;
            for (;;) {
                EncodeJob job;
                {
                    std::unique_lock lk{encode_mx_};
                    while (!encode_stop_ && encode_queue_.empty()) {
                        if (encode_scratch.capacity() > 0u) {
                            if (!encode_cv_.wait_for(lk, std::chrono::seconds{15}, [&] { return encode_stop_ || !encode_queue_.empty(); })) {
                                encode_scratch.reset();
                            }
                        } else {
                            encode_cv_.wait(lk, [&] { return encode_stop_ || !encode_queue_.empty(); });
                        }
                    }
                    if (encode_queue_.empty()) return;
                    job = std::move(encode_queue_.front());
                    encode_queue_.pop_front();
                }

                const uint32_t cap_w = job.raster ? job.raster->w : 0u;
                const uint32_t cap_h = job.raster ? job.raster->h : 0u;
                const bool need_memory_png = (job.image_format == ImageFormat::Png) && job.auto_copy_clipboard;

                // When HistoryWindow is open for a >2048 px capture (e.g. 4K), generate its <= 2048 px preview
                // here on the worker thread before WIC encoding so the UI thread never stalls on a 9 MiB downsample.
                if (job.need_preview_downsample && job.raster && cap_w > 0u && cap_h > 0u &&
                    job.raster->pixels.size() >= static_cast<size_t>(cap_w) * cap_h * 4u) {
                    const auto [pw, ph] = fit_scaled_size(cap_w, cap_h, HistoryWindow::PENDING_PREVIEW_MAX_SIDE);
                    std::shared_ptr<const Raster> preview;
                    if (pw > 0u && ph > 0u && (pw != cap_w || ph != cap_h)) {
                        const size_t byte_size = static_cast<size_t>(pw) * ph * 4u;
                        auto built = std::make_shared<Raster>();
                        built->w = pw;
                        built->h = ph;
                        built->pixels = sh_.capture_pool
                            ? sh_.capture_pool->acquire(byte_size)
                            : ui::ByteBuffer(byte_size);
                        downsample_bgra_nearest(job.raster->pixels.data(), cap_w, cap_h,
                                                built->pixels.data(), pw, ph);
                        preview = std::move(built);
                    }
                    sh_.call([this, job_id = job.job_id, preview = std::move(preview)] {
                        on_pending_preview_ready(job_id, preview);
                    });
                }

                uint64_t byte_size = 0;
                bool ok = false;
                if (need_memory_png) {
                    auto encoded = job.raster
                        ? encode_raster_image(*job.raster, job.image_format, job.image_quality, wic.get(), &encode_scratch, sh_.capture_pool.get())
                        : std::nullopt;
                    job.raster.reset();
                    if (encoded && !encoded->empty()) {
                        byte_size = static_cast<uint64_t>(encoded->size());
                        if (job.state) job.state->publish_encoded(std::move(*encoded), true);
                        ok = true;
                    } else if (job.state) {
                        job.state->publish_encoded({}, false);
                    }
                } else {
                    // Non-PNG formats (BMP, TIFF, JPEG) and PNGs when auto-copy is disabled never need
                    // an in-memory clipboard buffer: stream directly to disk with zero full-file RAM buffer.
                    ok = job.raster && save_raster_image(*job.raster, job.path, job.image_format, job.image_quality,
                                                         &byte_size, wic.get(), &encode_scratch);
                    job.raster.reset();
                    if (job.state) job.state->publish_saved_directly(ok);
                }

                if (!ok) {
                    sh_.call([this, job_id = job.job_id] {
                        on_screenshot_saved(job_id, {}, 0, false);
                    });
                    continue;
                }

                DiskWriteJob djob;
                djob.job_id = job.job_id;
                djob.state = std::move(job.state);
                djob.path = std::move(job.path);
                djob.entry.path = to_utf8(djob.path.wstring());
                djob.entry.kind = CaptureKind::Image;
                djob.entry.mode = job.mode;
                djob.entry.created_at = job.created_at;
                djob.entry.width = cap_w;
                djob.entry.height = cap_h;
                djob.entry.size_bytes = byte_size;
                djob.entry.window_title = std::move(job.window_info.title);
                djob.entry.process_name = std::move(job.window_info.process_name);
                djob.entry.format = std::string{image_format_label_utf8(job.image_format)};
                djob.file_already_written = !need_memory_png;

                {
                    const std::scoped_lock lk{disk_mx_};
                    disk_queue_.push_back(std::move(djob));
                }
                disk_cv_.notify_one();
            }
        });

        // Stage 2: Disk write -> unblock CF_HDROP -> deferred SQLite insert -> UI completion
        disk_thread_ = std::jthread([this] {
            for (;;) {
                DiskWriteJob job;
                {
                    std::unique_lock lk{disk_mx_};
                    disk_cv_.wait(lk, [&] { return disk_stop_ || !disk_queue_.empty(); });
                    if (disk_queue_.empty()) return;
                    job = std::move(disk_queue_.front());
                    disk_queue_.pop_front();
                }

                bool saved = job.file_already_written;
                if (!saved) {
                    const auto bytes = job.state ? job.state->acquire_encoded(0u) : std::shared_ptr<const usylibpp::ByteBuffer>{};
                    saved = bytes && !bytes->empty() && write_encoded_image_file(job.path, *bytes);
                    if (job.state) job.state->publish_saved(saved);
                }

                int64_t entry_id = 0;
                if (saved) {
                    (void)sh_.history.insert(job.entry);
                    entry_id = job.entry.id;
                }

                sh_.call([this, job_id = job.job_id, wpath = job.path.wstring(), entry_id, saved] {
                    on_screenshot_saved(job_id, wpath, entry_id, saved);
                });
            }
        });
    }

    void stop_capture_workers() noexcept {
        // Drain encoder first so every encoded capture is handed to the disk writer before shutdown.
        {
            const std::scoped_lock lk{encode_mx_};
            encode_stop_ = true;
        }
        encode_cv_.notify_all();
        if (encoder_thread_.joinable()) encoder_thread_.join();

        {
            const std::scoped_lock lk{disk_mx_};
            disk_stop_ = true;
        }
        disk_cv_.notify_all();
        if (disk_thread_.joinable()) disk_thread_.join();
    }

    void on_pending_preview_ready(uint64_t job_id, std::shared_ptr<const Raster> preview) {
        PendingCapture* pending = sh_.find_pending_by_job_id(job_id);
        if (!pending) return;
        pending->preview_in_flight = false;
        if (history_win_ && history_win_->visible()) {
            pending->preview_raster = std::move(preview);
            history_win_->on_pending_preview_ready(job_id);
        }
    }

    void on_screenshot_saved(uint64_t job_id, const std::wstring& path, int64_t entry_id, bool saved) {
        std::erase_if(sh_.pending_captures, [job_id](const PendingCapture& p) noexcept {
            return p.job_id == job_id;
        });
        if (in_flight_saves_ > 0) --in_flight_saves_;

        if (toast_win_) {
            toast_win_->update_capture_saved(job_id, path, entry_id, saved);
        }
        if (history_win_) {
            history_win_->on_capture_saved(job_id, saved ? entry_id : 0);
        }
        if (settings_win_ && settings_win_->visible()) {
            settings_win_->refresh_history_stats();
        }
        schedule_clipboard_trim();
        schedule_idle_trim();
    }

    void enqueue_save(Raster&& raster, CaptureMode mode, WindowInfo win_info = {}) {
        const uint64_t job_id = ++capture_job_seq_;
        const ImageFormat fmt = sh_.settings.resolved_image_format();
        const std::wstring prefix = win_info.process_name.empty() ? std::wstring{} : to_wide(win_info.process_name);
        const fs::path save_dir = resolve_save_dir_path(sh_.settings);
        const fs::path path = make_capture_path(save_dir, image_format_ext(fmt), sh_.settings.split_by_month, prefix);
        const std::wstring wpath = path.wstring();
        const int64_t created_at = unix_now();
        const uint32_t cap_w = raster.w;
        const uint32_t cap_h = raster.h;

        const auto shared_raster = std::make_shared<const Raster>(std::move(raster));
        const auto state = std::make_shared<CapturePipelineState>();
        state->path = wpath;
        state->has_png_format = (fmt == ImageFormat::Png);

        ++in_flight_saves_;
        if (tray_hwnd_) {
            KillTimer(tray_hwnd_, TIMER_IDLE_TRIM);
            KillTimer(tray_hwnd_, TIMER_CLIPBOARD_TRIM);
        }

        const bool auto_copy = sh_.settings.auto_copy_clipboard;
        const bool history_open = history_win_ && history_win_->visible();
        const bool need_preview_downsample = history_open &&
                                             (cap_w > HistoryWindow::PENDING_PREVIEW_MAX_SIDE ||
                                              cap_h > HistoryWindow::PENDING_PREVIEW_MAX_SIDE);

        // 1. Start in-memory encoding + disk write + SQLite insert in parallel on background workers.
        EncodeJob job{
            .job_id = job_id,
            .raster = shared_raster,
            .state = state,
            .path = path,
            .mode = mode,
            .created_at = created_at,
            .image_format = fmt,
            .image_quality = sh_.settings.image_quality,
            .auto_copy_clipboard = auto_copy,
            .need_preview_downsample = need_preview_downsample,
            .window_info = win_info,
        };
        {
            const std::scoped_lock lk{encode_mx_};
            encode_queue_.push_back(std::move(job));
        }
        encode_cv_.notify_one();

        // 2. Surface a temporary loading entry in History immediately from the in-memory raster.
        PendingCapture pending;
        pending.job_id = job_id;
        pending.entry.id = -static_cast<int64_t>(job_id);
        pending.entry.path = to_utf8(wpath);
        pending.entry.kind = CaptureKind::Image;
        pending.entry.mode = mode;
        pending.entry.created_at = created_at;
        pending.entry.width = cap_w;
        pending.entry.height = cap_h;
        pending.entry.size_bytes = 0;
        pending.entry.window_title = std::move(win_info.title);
        pending.entry.process_name = std::move(win_info.process_name);
        pending.entry.format = std::string{image_format_label_utf8(fmt)};
        pending.raster = shared_raster;
        pending.preview_in_flight = need_preview_downsample;
        pending.state = state;
        sh_.pending_captures.push_back(std::move(pending));
        if (history_open) {
            history_win_->on_pending_capture_added();
        }

        // 3. Put the in-memory capture on the clipboard immediately (instant CF_DIB, zero Shell/disk stalls)
        //    before toast downsampling/presentation so the clipboard is ready sooner and the toast renders once.
        bool copied = false;
        if (auto_copy) {
            copied = copy_live_capture_to_clipboard(shared_raster, state, &sh_.clipboard_tracker, sh_.gfx.wic());
        }

        // 4. Show the corner thumbnail toast immediately with a "Saving…" state (zero disk wait).
        if (sh_.settings.show_corner_toast) {
            toast_win_->show_capture(L"", shared_raster.get(), cap_w, cap_h, false, copied, L"MP4", 0, true, job_id);
        }
    }

    // ------------------------------------------------------------------------------------------
    // Global Hotkeys with Internal + OS Collision Checking
    // ------------------------------------------------------------------------------------------

    struct SnapshotHookSlot {
        bool active = false;
        uint32_t mods = 0;
    };

    static LRESULT CALLBACK ll_snapshot_proc(int code, WPARAM wp, LPARAM lp) {
        if (code == HC_ACTION && snapshot_hook_target_ != nullptr) {
            const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
            if (kb->vkCode == VK_SNAPSHOT) {
                if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN) {
                    if (snapshot_hook_target_->snapshot_hook_down_) {
                        return 1;
                    }
                    uint32_t mods = 0;
                    if (GetAsyncKeyState(VK_CONTROL) < 0) mods |= MOD_CONTROL;
                    if ((kb->flags & LLKHF_ALTDOWN) != 0 || GetAsyncKeyState(VK_MENU) < 0) mods |= MOD_ALT;
                    if (GetAsyncKeyState(VK_SHIFT) < 0) mods |= MOD_SHIFT;
                    if (GetAsyncKeyState(VK_LWIN) < 0 || GetAsyncKeyState(VK_RWIN) < 0) mods |= MOD_WIN;
                    for (size_t i = 0; i < HOTKEY_COUNT; ++i) {
                        const SnapshotHookSlot& slot = snapshot_hook_target_->snapshot_hook_slots_[i];
                        if (slot.active && slot.mods == mods) {
                            snapshot_hook_target_->snapshot_hook_down_ = true;
                            PostMessageW(snapshot_hook_target_->tray_hwnd_, WM_HOTKEY,
                                         static_cast<WPARAM>(HOTKEY_BASE_ID) + i, 0);
                            return 1;
                        }
                    }
                } else if (wp == WM_KEYUP || wp == WM_SYSKEYUP) {
                    if (snapshot_hook_target_->snapshot_hook_down_) {
                        snapshot_hook_target_->snapshot_hook_down_ = false;
                        return 1;
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    void uninstall_snapshot_hook() noexcept {
        if (snapshot_hook_) {
            UnhookWindowsHookEx(snapshot_hook_);
            snapshot_hook_ = nullptr;
        }
        if (snapshot_hook_target_ == this) snapshot_hook_target_ = nullptr;
        snapshot_hook_slots_ = {};
        snapshot_hook_down_ = false;
    }

    void unregister_hotkeys() noexcept {
        uninstall_snapshot_hook();
        if (!tray_hwnd_) return;
        for (size_t i = 0; i < HOTKEY_COUNT; ++i) {
            UnregisterHotKey(tray_hwnd_, HOTKEY_BASE_ID + static_cast<int>(i));
        }
    }

    void register_hotkeys(bool notify_conflicts) {
        unregister_hotkeys();
        const auto all = sh_.settings.all_hotkeys();
        const bool win_prtscn_disabled = is_windows_printscreen_snipping_disabled();
        last_win_prtscn_disabled_ = win_prtscn_disabled;
        bool need_snapshot_hook = false;
        std::wstring conflicts;

        for (size_t i = 0; i < HOTKEY_COUNT; ++i) {
            const HotkeyBinding& hb = all[i];
            auto& st = sh_.hotkey_status[i];
            st = {};
            if (!hb.enabled || hb.vk == 0) {
                st.state = HotkeyState::Disabled;
                continue;
            }
            if (const auto clash = find_internal_hotkey_conflict(all, i)) {
                st.state = HotkeyState::ConflictInternal;
                st.conflict_with = clash;
                continue;
            }
            if (RegisterHotKey(tray_hwnd_, HOTKEY_BASE_ID + static_cast<int>(i), normalize_hotkey_mods(hb.mods) | MOD_NOREPEAT, hb.vk)) {
                st.state = HotkeyState::Registered;
            } else if (GetLastError() == ERROR_HOTKEY_ALREADY_REGISTERED &&
                       should_use_printscreen_hook_fallback(hb, win_prtscn_disabled)) {
                snapshot_hook_slots_[i] = {.active = true, .mods = normalize_hotkey_mods(hb.mods)};
                need_snapshot_hook = true;
            } else {
                st.state = HotkeyState::Unavailable;
                if (!conflicts.empty()) conflicts += L", ";
                conflicts += hotkey_action_label(static_cast<HotkeyAction>(i));
            }
        }
        if (need_snapshot_hook) {
            snapshot_hook_target_ = this;
            snapshot_hook_down_ = (GetAsyncKeyState(VK_SNAPSHOT) < 0);
            snapshot_hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &CapusyApp::ll_snapshot_proc, inst_, 0);
            if (snapshot_hook_) {
                for (size_t i = 0; i < HOTKEY_COUNT; ++i) {
                    if (snapshot_hook_slots_[i].active) {
                        sh_.hotkey_status[i].state = HotkeyState::RegisteredHook;
                    }
                }
            } else {
                snapshot_hook_target_ = nullptr;
                snapshot_hook_down_ = false;
                for (size_t i = 0; i < HOTKEY_COUNT; ++i) {
                    if (!snapshot_hook_slots_[i].active) continue;
                    snapshot_hook_slots_[i] = {};
                    sh_.hotkey_status[i].state = HotkeyState::Unavailable;
                    if (!conflicts.empty()) conflicts += L", ";
                    conflicts += hotkey_action_label(static_cast<HotkeyAction>(i));
                }
            }
        }
        if (notify_conflicts && !conflicts.empty()) {
            balloon_target_tab_ = SettingsWindow::TAB_HOTKEYS;
            show_balloon(ulp::str::concat_strings(L"Some hotkeys are already in use by another app: ", conflicts, L". Open Settings -> Hotkeys to change them."), NIIF_WARNING);
        }
        if (settings_win_ && settings_win_->visible()) settings_win_->invalidate();
    }

    // ------------------------------------------------------------------------------------------
    // Idle Memory & Resource Trimming
    // ------------------------------------------------------------------------------------------

    [[nodiscard]] bool any_ui_active() const noexcept {
        return (history_win_ && history_win_->visible()) ||
               (settings_win_ && settings_win_->visible()) ||
               (toast_win_ && toast_win_->visible()) ||
               (region_overlay_ && region_overlay_->active()) ||
               (rec_overlay_ && rec_overlay_->visible()) ||
               recorder_.recording() ||
               in_flight_saves_ > 0 ||
               sh_.background_jobs > 0;
    }

    void schedule_clipboard_trim() noexcept {
        if (!tray_hwnd_) return;
        KillTimer(tray_hwnd_, TIMER_CLIPBOARD_TRIM);
        if (in_flight_saves_ == 0) {
            // Release heavy in-memory clipboard raster/PNG buffers (and idle pooled capture buffers)
            // shortly after disk save completes, even while History or Settings stays open.
            SetTimer(tray_hwnd_, TIMER_CLIPBOARD_TRIM, CLIPBOARD_TRIM_DELAY_MS, nullptr);
        }
    }

    void perform_clipboard_trim() {
        sh_.clipboard_tracker.trim_all();
        if (in_flight_saves_ == 0 &&
            !recorder_.recording() &&
            !(region_overlay_ && region_overlay_->active())) {
            if (sh_.capture_pool) sh_.capture_pool->trim();
#ifdef CAPUSY_HAS_MIMALLOC_HEADER
            mi_collect(true);
#endif
        }
    }

    void schedule_idle_trim() noexcept {
        if (!tray_hwnd_) return;
        KillTimer(tray_hwnd_, TIMER_IDLE_TRIM);
        if (!any_ui_active()) {
            // Release GPU device + caches after 15s of full idle so memory footprint drops without
            // thrashing on closely spaced captures.
            SetTimer(tray_hwnd_, TIMER_IDLE_TRIM, 15000, nullptr);
        }
    }

    void perform_idle_trim() {
        if (any_ui_active()) return;
        if (tray_hwnd_) KillTimer(tray_hwnd_, TIMER_CLIPBOARD_TRIM);
        if (history_win_) history_win_->release_idle_resources();
        if (toast_win_) toast_win_->release_idle_resources();
        sh_.clipboard_tracker.trim_all();
        if (sh_.capture_pool) sh_.capture_pool->trim();
        sh_.wgc_staging.reset();
        sh_.thumbs.clear();
        sh_.thumbs.stop();
        sh_.previews.clear();
        sh_.previews.stop();
        sh_.fonts.clear_caches();
        sh_.history.release_memory();
        sh_.gfx.release_device();
#ifdef CAPUSY_HAS_MIMALLOC_HEADER
        mi_collect(true);
#endif
    }

    // ------------------------------------------------------------------------------------------
    // System Tray
    // ------------------------------------------------------------------------------------------

    NOTIFYICONDATAW tray_data() const noexcept {
        NOTIFYICONDATAW nid{.cbSize = sizeof(nid)};
        nid.hWnd = tray_hwnd_;
        nid.uID = TRAY_ID;
        return nid;
    }

    static wil::unique_hicon create_recording_tray_icon(HICON base_icon, int w, int h) noexcept {
        if (!base_icon || w <= 0 || h <= 0) return {};
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h; // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        const wil::unique_hdc_window screen_dc{GetDC(nullptr)};
        const wil::unique_hdc mem_dc{CreateCompatibleDC(screen_dc.get())};
        if (!mem_dc) return {};
        const wil::unique_hbitmap color_bmp{CreateDIBSection(mem_dc.get(), &bi, DIB_RGB_COLORS, &bits, nullptr, 0)};
        if (!color_bmp || !bits) return {};

        std::memset(bits, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        {
            const auto old_bmp = wil::SelectObject(mem_dc.get(), color_bmp.get());
            DrawIconEx(mem_dc.get(), 0, 0, base_icon, w, h, 0, nullptr, DI_NORMAL);
        }

        // Composite an anti-aliased red REC badge with a dark outer ring in the bottom-right corner
        auto* px = static_cast<uint8_t*>(bits);
        const auto fw = static_cast<float>(w);
        const auto fh = static_cast<float>(h);
        const float cx = fw * 0.72f;
        const float cy = fh * 0.72f;
        const float r_dot = std::max(2.5f, fw * 0.25f);
        const float r_ring = std::max(r_dot + 1.2f, fw * 0.34f);

        const auto blend_px = [](uint8_t* p, float sr, float sg, float sb, float sa) noexcept {
            if (sa <= 0.001f) return;
            const float da = static_cast<float>(p[3]) / 255.0f;
            const float out_a = sa + (da * (1.0f - sa));
            if (out_a <= 0.001f) return;
            const auto mix = [&](float s, uint8_t d) noexcept -> uint8_t {
                const float v = ((s * sa) + ((static_cast<float>(d) / 255.0f) * da * (1.0f - sa))) / out_a;
                return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v * 255.0f)), 0, 255));
            };
            p[0] = mix(sb, p[0]);
            p[1] = mix(sg, p[1]);
            p[2] = mix(sr, p[2]);
            p[3] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(out_a * 255.0f)), 0, 255));
        };

        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float d = std::hypot((static_cast<float>(x) + 0.5f) - cx, (static_cast<float>(y) + 0.5f) - cy);
                if (d > r_ring + 0.75f) continue;
                uint8_t* p = px + (((static_cast<size_t>(y) * static_cast<size_t>(w)) + static_cast<size_t>(x)) * 4u);
                const float ring_a = std::clamp((r_ring + 0.5f) - d, 0.0f, 1.0f);
                blend_px(p, 0.08f, 0.07f, 0.09f, ring_a * 0.92f);
                const float dot_a = std::clamp((r_dot + 0.5f) - d, 0.0f, 1.0f);
                blend_px(p, 1.0f, 0.24f, 0.22f, dot_a);
            }
        }

        const wil::unique_hbitmap mask_bmp{CreateBitmap(w, h, 1, 1, nullptr)};
        if (!mask_bmp) return {};
        ICONINFO ii{};
        ii.fIcon = TRUE;
        ii.hbmMask = mask_bmp.get();
        ii.hbmColor = color_bmp.get();
        return wil::unique_hicon{CreateIconIndirect(&ii)};
    }

    void load_tray_icon() noexcept {
        UINT dpi = GetDpiForWindow(tray_hwnd_);
        if (dpi == 0) dpi = GetDpiForSystem();
        const int w = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
        const int h = GetSystemMetricsForDpi(SM_CYSMICON, dpi);
        wil::unique_hicon next{static_cast<HICON>(LoadImageW(inst_, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, w, h, LR_DEFAULTCOLOR))};
        if (next) {
            tray_icon_ = std::move(next);
            tray_rec_icon_ = create_recording_tray_icon(tray_icon_.get(), w, h);
            tray_icon_dpi_ = dpi;
        }
    }

    [[nodiscard]] HICON active_tray_icon() const noexcept {
        if (recorder_.recording() && !recording_stopping_ && tray_rec_icon_) return tray_rec_icon_.get();
        return tray_icon_.get();
    }

    void update_tray_recording_visuals(bool recording) noexcept {
        if (!tray_hwnd_) return;
        NOTIFYICONDATAW nid = tray_data();
        nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        nid.hIcon = (recording && tray_rec_icon_) ? tray_rec_icon_.get() : tray_icon_.get();
        if (recording) {
            FixedWString<96> tip{L"capusy — Recording "};
            tip.append(format_duration_ms(recorder_.elapsed_ms()));
            tip.append(L" (Click to stop)");
            wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
        } else {
            wcscpy_s(nid.szTip, L"capusy — Screenshot & Recorder");
        }
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void add_tray() {
        NOTIFYICONDATAW nid = tray_data();
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
        nid.uCallbackMessage = WM_TRAY;
        load_tray_icon();
        const bool rec = recorder_.recording() && !recording_stopping_;
        nid.hIcon = active_tray_icon();
        if (rec) {
            FixedWString<96> tip{L"capusy — Recording "};
            tip.append(format_duration_ms(recorder_.elapsed_ms()));
            tip.append(L" (Click to stop)");
            wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
        } else {
            wcscpy_s(nid.szTip, L"capusy — Screenshot & Recorder");
        }
        Shell_NotifyIconW(NIM_ADD, &nid);
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }

    void remove_tray() noexcept {
        if (!tray_hwnd_) return;
        NOTIFYICONDATAW nid = tray_data();
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }

    void show_balloon(const std::wstring& body, DWORD flags) noexcept {
        if (!tray_hwnd_) return;
        NOTIFYICONDATAW nid = tray_data();
        nid.uFlags = NIF_INFO;
        wcscpy_s(nid.szInfoTitle, APP_NAME);
        wcsncpy_s(nid.szInfo, body.c_str(), _TRUNCATE);
        nid.dwInfoFlags = flags;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    std::wstring menu_label(const wchar_t* title, HotkeyAction a) const {
        std::wstring s{title};
        const auto idx = static_cast<size_t>(a);
        if (is_hotkey_active(sh_.hotkey_status[idx].state)) {
            const auto& hb = sh_.settings.hotkey(a);
            append_to(s, L"\t", format_hotkey(hb.mods, hb.vk, true));
        }
        return s;
    }

    void show_tray_menu() {
        const wil::unique_hmenu menu{CreatePopupMenu()};
        const std::wstring header = ulp::str::concat_strings(APP_NAME, L"  v", APP_VERSION);
        AppendMenuW(menu.get(), MF_STRING | MF_DISABLED, 0, header.c_str());
        AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        const bool is_rec = recorder_.recording() && !recording_stopping_;
        if (is_rec) {
            const std::wstring stop_lbl = ulp::str::concat_strings(
                L"Stop Recording (", format_duration_ms(recorder_.elapsed_ms()).view(), L")");
            AppendMenuW(menu.get(), MF_STRING, IdTrayStopRecord, stop_lbl.c_str());
            AppendMenuW(menu.get(), MF_STRING, IdTrayCancelRecord, L"Cancel Recording (Discard)");
            AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        } else {
            AppendMenuW(menu.get(), MF_STRING, IdTrayFull, menu_label(L"Full-Screen Screenshot", HotkeyAction::FullScreenshot).c_str());
            AppendMenuW(menu.get(), MF_STRING, IdTrayRegion, menu_label(L"Region Screenshot", HotkeyAction::RegionScreenshot).c_str());
            AppendMenuW(menu.get(), MF_STRING, IdTrayFullRecord, menu_label(L"Full-Screen Recording", HotkeyAction::FullRecord).c_str());
            AppendMenuW(menu.get(), MF_STRING, IdTrayRecord, menu_label(L"Region Recording", HotkeyAction::RegionRecord).c_str());
            AppendMenuW(menu.get(), MF_STRING, IdTrayColorPicker, menu_label(L"Screen Color Picker", HotkeyAction::ColorPicker).c_str());
            AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        }
        AppendMenuW(menu.get(), MF_STRING, IdTrayHistory, menu_label(L"Open History", HotkeyAction::OpenHistory).c_str());
        AppendMenuW(menu.get(), MF_STRING, IdTrayOpenFolder, menu_label(L"Open Screenshots Folder", HotkeyAction::OpenFolder).c_str());
        AppendMenuW(menu.get(), MF_STRING, IdTraySettings, L"Settings");
        if (sh_.has_update_available()) {
            const std::wstring upd_lbl = ulp::str::concat_strings(
                L"Update Available (",
                sh_.update_state.latest_tag.empty() ? L"v" : L"",
                to_wide(sh_.update_state.latest_tag.empty() ? sh_.update_state.latest_version : sh_.update_state.latest_tag),
                L")…");
            AppendMenuW(menu.get(), MF_STRING, IdTrayUpdate, upd_lbl.c_str());
        }
        AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu.get(), MF_STRING, IdTrayQuit, L"Quit capusy");
        SetMenuDefaultItem(menu.get(), is_rec ? IdTrayStopRecord : IdTrayHistory, FALSE);

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(tray_hwnd_);
        const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(menu.get(), TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, tray_hwnd_, nullptr));
        PostMessageW(tray_hwnd_, WM_NULL, 0, 0);

        switch (cmd) {
            case IdTrayFull: trigger_full_screenshot(); break;
            case IdTrayRegion: trigger_region_screenshot(); break;
            case IdTrayFullRecord: trigger_full_recording(); break;
            case IdTrayRecord: trigger_toggle_recording(); break;
            case IdTrayStopRecord: stop_recording(); break;
            case IdTrayCancelRecord: cancel_recording(); break;
            case IdTrayColorPicker: trigger_color_picker(); break;
            case IdTrayHistory:
                history_win_->show();
                settings_win_->maybe_auto_check_updates();
                break;
            case IdTrayOpenFolder:
                open_current_captures_folder();
                break;
            case IdTraySettings:
                settings_win_->show(SettingsWindow::TAB_GENERAL);
                settings_win_->maybe_auto_check_updates();
                break;
            case IdTrayUpdate:
                settings_win_->show(SettingsWindow::TAB_ABOUT);
                break;
            case IdTrayQuit: PostQuitMessage(0); break;
            default: break;
        }
    }

    static LRESULT CALLBACK tray_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        }
        auto* self = reinterpret_cast<CapusyApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
        return self->handle_tray(hwnd, msg, wp, lp);
    }

    LRESULT handle_tray(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == taskbar_created_ && taskbar_created_) {
            add_tray();
            return 0;
        }
        if (msg == msg_open_history()) {
            history_win_->show();
            return 0;
        }
        if (msg == msg_open_settings()) {
            settings_win_->show(SettingsWindow::TAB_GENERAL);
            return 0;
        }
        if (msg == msg_cli_action()) {
            dispatch_cli_action(static_cast<CliAction>(wp), static_cast<int>(lp));
            return 0;
        }
        switch (msg) {
            case WM_HOTKEY: {
                const int idx = static_cast<int>(wp) - HOTKEY_BASE_ID;
                if (idx == static_cast<int>(HotkeyAction::FullScreenshot)) {
                    trigger_full_screenshot();
                } else if (idx == static_cast<int>(HotkeyAction::RegionScreenshot)) {
                    trigger_region_screenshot();
                } else if (idx == static_cast<int>(HotkeyAction::RegionRecord)) {
                    trigger_toggle_recording();
                } else if (idx == static_cast<int>(HotkeyAction::FullRecord)) {
                    trigger_full_recording();
                } else if (idx == static_cast<int>(HotkeyAction::OpenHistory)) {
                    history_win_->show();
                } else if (idx == static_cast<int>(HotkeyAction::ColorPicker)) {
                    trigger_color_picker();
                } else if (idx == static_cast<int>(HotkeyAction::OpenFolder)) {
                    open_current_captures_folder();
                }
                return 0;
            }
            case WM_APP_CALL:
                if (lp) {
                    const std::unique_ptr<std::function<void()>> fn{reinterpret_cast<std::function<void()>*>(lp)};
                    if (*fn) (*fn)();
                }
                return 0;
            case WM_TIMER:
                if (wp == TIMER_IDLE_TRIM) {
                    KillTimer(hwnd, TIMER_IDLE_TRIM);
                    perform_idle_trim();
                } else if (wp == TIMER_CLIPBOARD_TRIM) {
                    KillTimer(hwnd, TIMER_CLIPBOARD_TRIM);
                    perform_clipboard_trim();
                } else if (wp == TIMER_REC_TRAY) {
                    if (recorder_.recording() && !recording_stopping_) {
                        update_tray_recording_visuals(true);
                    } else {
                        KillTimer(hwnd, TIMER_REC_TRAY);
                    }
                }
                return 0;
            case WM_TRAY:
                switch (LOWORD(lp)) {
                    case NIN_SELECT:
                    case NIN_KEYSELECT:
                    case WM_LBUTTONDBLCLK:
                        if (recorder_.recording()) {
                            stop_recording();
                        } else if (!recording_stopping_) {
                            history_win_->show();
                            settings_win_->maybe_auto_check_updates();
                        }
                        break;
                    case WM_CONTEXTMENU:
                    case WM_RBUTTONUP:
                        show_tray_menu();
                        break;
                    case NIN_BALLOONUSERCLICK:
                        settings_win_->show(balloon_target_tab_);
                        balloon_target_tab_ = SettingsWindow::TAB_GENERAL;
                        break;
                    default:
                        break;
                }
                return 0;
            case WM_APP_AUDIO_DEVICES:
                audio_watcher_.acknowledge();
                if (settings_win_) settings_win_->refresh_audio_devices();
                if (region_overlay_) region_overlay_->refresh_audio_devices();
                return 0;
            case WM_POWERBROADCAST: {
                const auto disp = usylibpp::ui::parse_display_state_powerbroadcast(wp, lp);
                if (wp == PBT_APMSUSPEND || (disp.has_value() && !*disp)) {
                    on_system_suspend_or_lock();
                } else if (wp == PBT_APMRESUMEAUTOMATIC || (disp.has_value() && *disp)) {
                    on_system_resume();
                }
                return TRUE;
            }
            case WM_WTSSESSION_CHANGE:
                if (usylibpp::ui::is_session_lock_or_disconnect(wp)) {
                    on_system_suspend_or_lock();
                } else if (usylibpp::ui::is_session_unlock_or_connect(wp)) {
                    on_system_resume();
                }
                return 0;
            case WM_THEMECHANGED:
                if (sh_.refresh_system_prefs() && sh_.on_redraw_all) {
                    sh_.on_redraw_all();
                }
                return 0;
            case WM_SETTINGCHANGE: {
                if (sh_.refresh_system_prefs() && sh_.on_redraw_all) {
                    sh_.on_redraw_all();
                }
                const bool cur_disabled = is_windows_printscreen_snipping_disabled();
                if (cur_disabled != last_win_prtscn_disabled_) {
                    last_win_prtscn_disabled_ = cur_disabled;
                    sh_.call([this] {
                        if (any_printscreen_hotkey(sh_.settings.all_hotkeys())) {
                            register_hotkeys(false);
                        }
                        if (settings_win_) {
                            settings_win_->refresh_external_state(false);
                        }
                    });
                }
                return 0;
            }
            case WM_DPICHANGED:
            case WM_DISPLAYCHANGE: {
                const UINT dpi = GetDpiForWindow(hwnd);
                if (dpi != 0 && dpi != tray_icon_dpi_) {
                    wil::unique_hicon old = std::move(tray_icon_);
                    wil::unique_hicon old_rec = std::move(tray_rec_icon_);
                    load_tray_icon();
                    if (tray_icon_) {
                        NOTIFYICONDATAW nid = tray_data();
                        nid.uFlags = NIF_ICON;
                        nid.hIcon = active_tray_icon();
                        Shell_NotifyIconW(NIM_MODIFY, &nid);
                    } else {
                        tray_icon_ = std::move(old);
                        tray_rec_icon_ = std::move(old_rec);
                    }
                }
                return 0;
            }
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void dispatch_cli_action(CliAction action, int settings_tab) {
        switch (action) {
            case CliAction::None:
                break;
            case CliAction::FullScreenshot:
                trigger_full_screenshot();
                break;
            case CliAction::RegionScreenshot:
                trigger_region_screenshot();
                break;
            case CliAction::FullRecord:
                trigger_full_recording();
                break;
            case CliAction::RegionRecord:
                trigger_toggle_recording();
                break;
            case CliAction::StopRecording:
                stop_recording();
                break;
            case CliAction::CancelRecording:
                cancel_recording();
                break;
            case CliAction::ColorPicker:
                trigger_color_picker();
                break;
            case CliAction::OpenHistory:
                history_win_->show();
                settings_win_->maybe_auto_check_updates();
                break;
            case CliAction::OpenSettings:
                settings_win_->show(std::clamp(settings_tab, 0, SettingsWindow::TAB_COUNT - 1));
                settings_win_->maybe_auto_check_updates();
                break;
            case CliAction::OpenFolder:
                open_current_captures_folder();
                break;
            case CliAction::Quit:
                PostQuitMessage(0);
                break;
        }
    }

    void on_system_suspend_or_lock() {
        if (region_overlay_ && region_overlay_->active()) {
            region_overlay_->cancel();
        }
        if (sh_.recording_active && !recording_stopping_) {
            stop_recording();
        }
    }

    void on_system_resume() {
        if (sh_.gfx.ready() && sh_.gfx.adapter_stale(tray_hwnd_)) {
            if (sh_.on_redraw_all) sh_.on_redraw_all();
        }
    }

    HINSTANCE inst_ = nullptr;
    HWND tray_hwnd_ = nullptr;
    usylibpp::ui::SessionPowerGuard session_power_guard_;
    AudioDeviceWatcher audio_watcher_;
    UINT taskbar_created_ = 0;
    wil::unique_hicon tray_icon_;
    wil::unique_hicon tray_rec_icon_;
    UINT tray_icon_dpi_ = 0;
    bool recording_stopping_ = false;
    HHOOK snapshot_hook_ = nullptr;
    std::array<SnapshotHookSlot, HOTKEY_COUNT> snapshot_hook_slots_{};
    bool snapshot_hook_down_ = false;
    bool last_win_prtscn_disabled_ = false;
    static inline CapusyApp* snapshot_hook_target_ = nullptr;

    Shared sh_;
    RegionRecorder recorder_;
    WindowInfo pending_record_window_;
    WindowInfo pending_record_end_window_;
    int balloon_target_tab_ = SettingsWindow::TAB_GENERAL;
    std::unique_ptr<HistoryWindow> history_win_;
    std::unique_ptr<SettingsWindow> settings_win_;
    std::unique_ptr<ToastWindow> toast_win_;
    std::unique_ptr<RegionOverlay> region_overlay_;
    std::unique_ptr<RecordingOverlay> rec_overlay_;

    uint64_t capture_job_seq_ = 0;
    size_t in_flight_saves_ = 0;

    std::mutex encode_mx_;
    std::condition_variable encode_cv_;
    std::deque<EncodeJob> encode_queue_;
    bool encode_stop_ = false;
    std::jthread encoder_thread_;

    std::mutex disk_mx_;
    std::condition_variable disk_cv_;
    std::deque<DiskWriteJob> disk_queue_;
    bool disk_stop_ = false;
    std::jthread disk_thread_;
};

int run_apply_update(DWORD wait_pid, const fs::path& staging_root, const fs::path& target_dir, bool open_about) {
    if (wait_pid != 0) {
        if (const wil::unique_handle proc{OpenProcess(SYNCHRONIZE, FALSE, wait_pid)}) {
            WaitForSingleObject(proc.get(), 15'000);
        }
    }

    std::error_code ec;
    const auto copy_one = [&](const fs::path& src, const fs::path& dst) -> bool {
        for (int attempt = 0; attempt < 30; ++attempt) {
            if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
            const DWORD err = GetLastError();
            if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION || err == ERROR_ACCESS_DENIED) {
                if (attempt >= 5) {
                    const fs::path backup = ulp::str::concat_strings(dst.wstring(), L".old");
                    if (MoveFileExW(dst.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                        MoveFileExW(backup.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                        if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
                    }
                }
                Sleep(150);
                continue;
            }
            return false;
        }
        return false;
    };

    for (const auto& entry : fs::recursive_directory_iterator(staging_root, ec)) {
        if (ec) {
            MessageBoxW(nullptr, concat_wide(L"Failed to read update staging directory: ", ec.message()).c_str(),
                        APP_NAME, MB_ICONERROR | MB_OK);
            return 1;
        }
        const fs::path rel = fs::relative(entry.path(), staging_root, ec);
        if (ec || rel.empty()) continue;
        // Never overwrite user data/
        if (_wcsicmp(rel.begin()->c_str(), L"data") == 0) continue;

        const fs::path dst = target_dir / rel;
        if (entry.is_directory(ec)) {
            fs::create_directories(dst, ec);
            if (ec) {
                MessageBoxW(nullptr, concat_wide(L"Could not create directory ", dst).c_str(), APP_NAME, MB_ICONERROR | MB_OK);
                return 1;
            }
        } else if (entry.is_regular_file(ec)) {
            fs::create_directories(dst.parent_path(), ec);
            if (!copy_one(entry.path(), dst)) {
                const std::wstring msg = concat_wide(
                    L"Could not update ", dst.filename(),
                    L" (", win32_error_utf8(GetLastError()), L").");
                MessageBoxW(nullptr, msg.c_str(), APP_NAME, MB_ICONERROR | MB_OK);
                return 1;
            }
        }
    }

    const fs::path next_exe = target_dir / L"capusy.exe";
    const fs::path update_dir = target_dir / L"data" / L"update";
    std::wstring cmd = concat_wide(
        L"\"", next_exe, L"\" --cleanup-update \"", update_dir, L"\"",
        open_about ? L" --open-about" : L"");
    STARTUPINFOW si{.cb = sizeof(STARTUPINFOW)};
    wil::unique_process_information pi;
    if (!CreateProcessW(next_exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_UNICODE_ENVIRONMENT, nullptr, target_dir.c_str(), &si, &pi)) {
        MessageBoxW(nullptr, concat_wide(L"Update was installed, but capusy.exe could not restart: ", win32_error_utf8(GetLastError())).c_str(),
                    APP_NAME, MB_ICONWARNING | MB_OK);
        return 1;
    }
    return 0;
}

void cleanup_update_artifacts(const fs::path& update_dir, const fs::path& target_dir) {
    std::error_code ec;
    for (int attempt = 0; attempt < 20 && fs::exists(update_dir, ec); ++attempt) {
        fs::remove_all(update_dir, ec);
        if (!fs::exists(update_dir, ec)) break;
        Sleep(150);
    }
    for (const auto& entry : fs::recursive_directory_iterator(target_dir, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec) && entry.path().extension() == L".old") {
            fs::remove(entry.path(), ec);
        }
    }
}

} // namespace

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int) {
    (void)ulp::win::set_cwd_to_executable_directory();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 5 && std::wstring_view{argv[1]} == L"--apply-update") {
        const auto wait_pid = static_cast<DWORD>(_wtol(argv[2]));
        const fs::path staging_root{argv[3]};
        const fs::path target_dir{argv[4]};
        bool open_about = false;
        for (int i = 5; i < argc; ++i) {
            if (std::wstring_view{argv[i]} == L"--open-about") open_about = true;
        }
        LocalFree(static_cast<HLOCAL>(argv));
        return run_apply_update(wait_pid, staging_root, target_dir, open_about);
    }

    std::vector<std::wstring_view> cli_args;
    if (argv && argc > 1) {
        cli_args.reserve(static_cast<size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            cli_args.emplace_back(argv[i]);
        }
    }
    const CliOptions cli = parse_cli_args(cli_args);
    if (argv) LocalFree(static_cast<HLOCAL>(argv));

    if (cli.show_help) {
        (void)ulp::win::cli::write_output(format_cli_help(APP_VERSION), false, L"capusy — Help");
        return 0;
    }
    if (cli.show_version) {
        (void)ulp::win::cli::write_output(format_cli_version(APP_VERSION), false, L"capusy — Version");
        return 0;
    }
    if (!cli.error.empty()) {
        const std::wstring msg = ulp::str::concat_strings(cli.error, L"\nRun 'capusy --help' for usage.\n");
        (void)ulp::win::cli::write_output(msg, true, L"capusy — Invalid Argument");
        return 2;
    }
    if (!cli.cleanup_update_dir.empty()) {
        cleanup_update_artifacts(fs::path{cli.cleanup_update_dir}, exe_dir());
    }

    struct OleScope {
        HRESULT hr = OleInitialize(nullptr);
        OleScope() = default;
        OleScope(const OleScope&) = delete;
        OleScope& operator=(const OleScope&) = delete;
        OleScope(OleScope&&) = delete;
        OleScope& operator=(OleScope&&) = delete;
        ~OleScope() {
            if (SUCCEEDED(hr)) OleUninitialize();
        }
    };
    const OleScope ole;
    ulp::win::dark::init_dark_mode();

    NamedMutexLock single_instance;
    if (!single_instance.try_lock(INSTANCE_MUTEX, 0)) {
        HWND existing = FindWindowW(TRAY_CLASS, nullptr);
        for (int i = 0; i < 20 && !existing; ++i) {
            Sleep(25);
            existing = FindWindowW(TRAY_CLASS, nullptr);
        }
        if (existing) {
            AllowSetForegroundWindow(ASFW_ANY);
            if (cli.action != CliAction::None) {
                PostMessageW(existing, msg_cli_action(),
                             static_cast<WPARAM>(cli.action),
                             static_cast<LPARAM>(cli.settings_tab));
            } else {
                PostMessageW(existing, msg_open_history(), 0, 0);
            }
        }
        return 0;
    }

    if (cli_action_requires_existing_instance(cli.action)) {
        return 0;
    }

    const auto app = std::make_unique<CapusyApp>();
    if (!app->init(hInstance, cli.action, cli.settings_tab)) return 1;
    const int code = app->run();
    app->shutdown();
    return code;
}
