#pragma once

#include "canvas.hpp"
#include "thumbs.hpp"

#include <capusy/history_store.hpp>
#include <capusy/hotkeys.hpp>
#include <capusy/settings.hpp>
#include <capusy/update_logic.hpp>
#include <capusy/wgc_capture.hpp>

#include <usylibpp/ui/drag_drop.hpp>
#include <usylibpp/ui/system_events.hpp>
#include <usylibpp/ui/vsync_loop.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <dwmapi.h>
#include <memory>
#include <mutex>
#include <new>
#include <shellapi.h>
#include <shlobj.h>
#include <thread>
#include <vector>
#include <windowsx.h>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace capusy::ui {

inline constexpr UINT WM_APP_THUMBS = WM_APP + 10;
inline constexpr UINT WM_APP_CALL = WM_APP + 11;
inline constexpr UINT WM_APP_VIDEO = WM_APP + 12;
inline constexpr UINT WM_APP_CAPTURE_SAVED = WM_APP + 13;
inline constexpr UINT WM_APP_AUDIO_DEVICES = WM_APP + 14;

inline bool delete_files_to_recycle_bin(std::span<const std::wstring> paths);

/// Background STA worker that moves files to the Windows Recycle Bin off the UI thread.
/// Rapid deletions coalesce into a single `SHFileOperationW` batch, excess vector capacity
/// is released after large bulk deletes, the STA thread exits after an idle timeout to avoid
/// retaining an idle thread/apartment forever, and the destructor drains all pending paths.
class AsyncRecycleBin {
public:
    static constexpr size_t MAX_RETAINED_CAPACITY = 64;
    static constexpr auto IDLE_TIMEOUT = std::chrono::seconds{10};

    AsyncRecycleBin() = default;
    AsyncRecycleBin(const AsyncRecycleBin&) = delete;
    AsyncRecycleBin& operator=(const AsyncRecycleBin&) = delete;
    AsyncRecycleBin(AsyncRecycleBin&&) = delete;
    AsyncRecycleBin& operator=(AsyncRecycleBin&&) = delete;
    ~AsyncRecycleBin() { shutdown(); }

    void enqueue(std::vector<std::wstring> paths) {
        if (paths.empty()) return;
        {
            const std::scoped_lock lk{mx_};
            if (stopping_) return;
            const size_t before = pending_.size();
            pending_.reserve(before + paths.size());
            for (auto& p : paths) {
                if (!p.empty()) pending_.push_back(std::move(p));
            }
            if (pending_.size() == before) {
                shrink_if_empty_and_large(pending_);
                return;
            }
            ensure_worker_locked();
        }
        cv_.notify_one();
    }

    void enqueue(std::wstring path) {
        if (path.empty()) return;
        {
            const std::scoped_lock lk{mx_};
            if (stopping_) return;
            pending_.push_back(std::move(path));
            ensure_worker_locked();
        }
        cv_.notify_one();
    }

    /// Reaps an idle-exited worker thread handle without blocking an active worker
    /// and releases excess pending vector capacity.
    void trim() noexcept {
        std::jthread finished;
        {
            const std::scoped_lock lk{mx_};
            shrink_if_empty_and_large(pending_);
            if (!worker_running_ && worker_.joinable()) {
                finished = std::move(worker_);
            }
        }
        if (finished.joinable()) finished.join();
    }

    void shutdown() noexcept {
        std::jthread to_join;
        {
            const std::scoped_lock lk{mx_};
            stopping_ = true;
            to_join = std::move(worker_);
        }
        cv_.notify_one();
        if (to_join.joinable()) to_join.join();
        const std::scoped_lock lk{mx_};
        std::vector<std::wstring>{}.swap(pending_);
    }

private:
    static void shrink_if_empty_and_large(std::vector<std::wstring>& v) noexcept {
        if (v.empty() && v.capacity() > MAX_RETAINED_CAPACITY) {
            std::vector<std::wstring>{}.swap(v);
        }
    }

    void ensure_worker_locked() {
        if (worker_running_) return;
        // Once worker_running_ is false, any previous worker has exited its loop and will never
        // re-acquire mx_, so joining here only waits for thread teardown.
        if (worker_.joinable()) worker_.join();
        worker_ = std::jthread([this] { run(); });
        worker_running_ = true;
    }

    void run() {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool com_inited = SUCCEEDED(com_hr);
        const auto com_guard = wil::scope_exit([com_inited] {
            if (com_inited) CoUninitialize();
        });

        std::vector<std::wstring> batch;
        for (;;) {
            batch.clear();
            const bool shrank_batch = batch.capacity() > MAX_RETAINED_CAPACITY;
            if (shrank_batch) {
                std::vector<std::wstring>{}.swap(batch);
                collect_heap_memory(true);
            }
            {
                std::unique_lock lk{mx_};
                shrink_if_empty_and_large(pending_);
                const bool ready = cv_.wait_for(lk, IDLE_TIMEOUT, [this] {
                    return stopping_ || !pending_.empty();
                });
                if (pending_.empty()) {
                    if (stopping_ || !ready) {
                        std::vector<std::wstring>{}.swap(pending_);
                        worker_running_ = false;
                        break;
                    }
                    continue;
                }
                batch.swap(pending_);
            }
            try {
                (void)delete_files_to_recycle_bin(batch);
            } catch (...) { // NOLINT(bugprone-empty-catch)
            }
        }
        std::vector<std::wstring>{}.swap(batch);
    }

    std::mutex mx_;
    std::condition_variable cv_;
    std::vector<std::wstring> pending_;
    bool stopping_ = false;
    bool worker_running_ = false;
    std::jthread worker_;
};

/// In-flight screenshot that is already displayed in the UI and copied to clipboard while
/// in-memory encoding, disk write, and SQLite insertion finish in the background.
struct PendingCapture {
    uint64_t job_id = 0;
    CaptureEntry entry; // Uses negative id (`-static_cast<int64_t>(job_id)`) until persisted in SQLite.
    std::shared_ptr<const Raster> raster;
    std::shared_ptr<const Raster> preview_raster; // Optional <= 2048 px raster built off the UI thread.
    std::shared_ptr<const Raster> thumb_raster;   // Optional <= ~512 px raster shared between Toast & History.
    wil::com_ptr<ID2D1Bitmap1> toast_bmp;         // Device-bound D2D bitmap shared across windows on sh_.gfx.
    uint64_t toast_bmp_epoch = 0;
    bool preview_in_flight = false;
    std::shared_ptr<CapturePipelineState> state;
};

/// Shared trimmable payload held by `ClipboardDataObject` and weakly tracked by `ClipboardTrimTracker`.
/// Lets idle trim drop large retained `Raster` and PNG buffers once the backing file is on disk,
/// while `GetData()` lazily re-reads/decodes from disk if a consumer pastes later.
struct ClipboardPayload {
    std::shared_ptr<CapturePipelineState> state;
    std::vector<std::wstring> static_paths;
    bool static_single_is_image = false;
    bool static_single_is_png = false;
    wil::com_ptr<IWICImagingFactory> wic;

    mutable std::mutex mx;
    std::shared_ptr<const Raster> raster;
    std::shared_ptr<const std::string> static_png;

    bool trim_if_backed_by_disk() noexcept {
        const bool can_trim = state ? (state->is_saved_ok() && !state->path.empty()) : !static_paths.empty();
        if (!can_trim) return false;

        std::shared_ptr<const Raster> drop_raster;
        std::shared_ptr<const std::string> drop_png;
        {
            const std::scoped_lock lk{mx};
            drop_raster = std::move(raster);
            drop_png = std::move(static_png);
        }
        if (state) {
            (void)state->trim_encoded_if_saved();
        }
        return true;
    }

    [[nodiscard]] bool has_cached_buffers() const noexcept {
        {
            const std::scoped_lock lk{mx};
            if (raster || (static_png && !static_png->empty())) return true;
        }
        return state && state->acquire_encoded(0u) != nullptr;
    }
};

/// Weakly tracks active `ClipboardDataObject` payloads so `perform_idle_trim()` can release
/// multi-megabyte cached image/PNG buffers even while Windows holds a COM ref on the clipboard.
class ClipboardTrimTracker {
public:
    void set_on_tracked(std::function<void()> cb) {
        const std::scoped_lock lk{mx_};
        on_tracked_ = std::move(cb);
    }

    void track(const std::shared_ptr<ClipboardPayload>& payload) {
        if (!payload) return;
        std::function<void()> notify;
        {
            const std::scoped_lock lk{mx_};
            std::erase_if(entries_, [](const std::weak_ptr<ClipboardPayload>& w) noexcept {
                return w.expired();
            });
            entries_.emplace_back(payload);
            const bool disk_backed_now = payload->state
                ? (payload->state->is_saved_ok() && !payload->state->path.empty())
                : !payload->static_paths.empty();
            if (disk_backed_now && payload->has_cached_buffers()) {
                notify = on_tracked_;
            }
        }
        if (notify) notify();
    }

    [[nodiscard]] bool has_cached_buffers() const noexcept {
        const std::scoped_lock lk{mx_};
        return std::ranges::any_of(entries_, [](const std::weak_ptr<ClipboardPayload>& w) noexcept {
            const auto p = w.lock();
            return p && p->has_cached_buffers();
        });
    }

    void trim_all() {
        std::vector<std::shared_ptr<ClipboardPayload>> live;
        {
            const std::scoped_lock lk{mx_};
            live.reserve(entries_.size());
            std::erase_if(entries_, [&](const std::weak_ptr<ClipboardPayload>& w) {
                if (auto p = w.lock()) {
                    live.push_back(std::move(p));
                    return false;
                }
                return true;
            });
            if (entries_.empty()) {
                std::vector<std::weak_ptr<ClipboardPayload>>{}.swap(entries_);
            }
        }
        for (const auto& p : live) {
            (void)p->trim_if_backed_by_disk();
        }
    }

private:
    mutable std::mutex mx_;
    std::vector<std::weak_ptr<ClipboardPayload>> entries_;
    std::function<void()> on_tracked_;
};

/// Shared application state (UI thread only unless noted).
struct Shared {
    Gfx gfx;
    Fonts fonts;
    usylibpp::ui::SystemUiPrefs sys_prefs = usylibpp::ui::SystemUiPrefs::query();
    Settings settings;
    HistoryStore history;
    Thumbs thumbs{96, false};
    Thumbs previews{4, true};
    AsyncRecycleBin recycle_bin;
    ClipboardTrimTracker clipboard_tracker;
    WgcStagingCache wgc_staging;
    std::shared_ptr<ByteBufferPool> capture_pool = ByteBufferPool::create(ByteBufferPool::DEFAULT_MIN_POOLED_BYTES, 4u);
    std::vector<PendingCapture> pending_captures;

    Shared() {
        thumbs.set_buffer_pool(capture_pool);
        previews.set_buffer_pool(capture_pool);
    }

    std::array<HotkeyStatus, HOTKEY_COUNT> hotkey_status{};
    std::atomic<HWND> call_hwnd{nullptr};
    bool recording_active = false;
    int background_jobs = 0;

    [[nodiscard]] const PendingCapture* find_pending_by_entry_id(int64_t id) const noexcept {
        if (id >= 0) return nullptr;
        for (const auto& p : pending_captures) {
            if (p.entry.id == id) return &p;
        }
        return nullptr;
    }

    [[nodiscard]] PendingCapture* find_pending_by_entry_id(int64_t id) noexcept {
        if (id >= 0) return nullptr;
        for (auto& p : pending_captures) {
            if (p.entry.id == id) return &p;
        }
        return nullptr;
    }

    [[nodiscard]] PendingCapture* find_pending_by_job_id(uint64_t job_id) noexcept {
        if (job_id == 0) return nullptr;
        for (auto& p : pending_captures) {
            if (p.job_id == job_id) return &p;
        }
        return nullptr;
    }

    void clear_pending_gpu_bitmaps() noexcept {
        for (auto& p : pending_captures) {
            p.toast_bmp.reset();
            p.toast_bmp_epoch = 0;
        }
    }

    UpdateState update_state;
    bool update_checking = false;

    [[nodiscard]] bool has_update_available() const {
        return !update_state.latest_version.empty() && is_newer_version(update_state.latest_version, to_utf8(APP_VERSION));
    }

    std::function<void()> on_capture_full;
    std::function<void()> on_capture_region;
    std::function<void()> on_toggle_full_record;
    std::function<void()> on_toggle_record;
    std::function<void()> on_color_picker;
    std::function<void()> on_open_history;
    std::function<void()> on_open_folder;
    std::function<void(int)> on_open_settings;
    std::function<void()> on_reload_hotkeys;
    std::function<void(bool)> on_suspend_hotkeys;
    std::function<void()> on_test_toast;
    std::function<void()> on_visibility_changed;
    std::function<void()> on_history_changed;
    std::function<void()> on_redraw_all;
    std::function<void(bool)> on_modal_sizemove;
    std::function<void(std::wstring_view)> on_update_balloon;

    void call(std::function<void()> fn) {
        const HWND hwnd = call_hwnd.load(std::memory_order_acquire);
        if (!hwnd) return;
        auto p = std::make_unique<std::function<void()>>(std::move(fn));
        const auto* const raw = p.release();
        if (!PostMessageW(hwnd, WM_APP_CALL, 0, reinterpret_cast<LPARAM>(raw))) delete raw;
    }

    void save() const {
        (void)save_settings(settings);
    }

    bool refresh_system_prefs() {
        const auto next = usylibpp::ui::SystemUiPrefs::query();
        if (next == sys_prefs) return false;
        sys_prefs = next;
        (void)fonts.reapply_text_scale(sys_prefs.text_scale);
        return true;
    }
};

/// Title-bar/taskbar icons loaded at the window's current DPI.
struct WindowIcons {
    wil::unique_hicon big_icon;
    wil::unique_hicon small_icon;

    void apply(HWND hwnd, HINSTANCE inst, int res_id) noexcept {
        if (!hwnd) return;
        UINT dpi = GetDpiForWindow(hwnd);
        if (dpi == 0) dpi = GetDpiForSystem();
        const auto load = [&](int cx_metric, int cy_metric) noexcept {
            return static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(res_id), IMAGE_ICON,
                                                 GetSystemMetricsForDpi(cx_metric, dpi),
                                                 GetSystemMetricsForDpi(cy_metric, dpi), LR_DEFAULTCOLOR));
        };
        wil::unique_hicon new_big{load(SM_CXICON, SM_CYICON)};
        wil::unique_hicon new_small{load(SM_CXSMICON, SM_CYSMICON)};
        if (new_big) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(new_big.get()));
        if (new_small) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(new_small.get()));
        if (new_big) big_icon = std::move(new_big);
        if (new_small) small_icon = std::move(new_small);
    }
};

inline void cloak_window(HWND hwnd, bool cloak) noexcept {
    if (!hwnd) return;
    const BOOL val = cloak ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &val, sizeof(val));
}

inline void exclude_window_from_capture(HWND hwnd, bool exclude = true) noexcept {
    if (!hwnd) return;
    SetWindowDisplayAffinity(hwnd, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
}

/// Applies Midnight Dark DWM immersive frame, Mica/Acrylic backdrop, and rounded corners.
inline void apply_dark_window(HWND hwnd, int backdrop = DWMSBT_MAINWINDOW, bool round = true) noexcept {
    if (!hwnd) return;
    ulp::win::dark::allow_dark_mode_for_window(hwnd, true);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    const DWM_WINDOW_CORNER_PREFERENCE corner = round ? DWMWCP_ROUND : DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop));
    const MARGINS m{.cxLeftWidth = -1, .cxRightWidth = -1, .cyTopHeight = -1, .cyBottomHeight = -1};
    DwmExtendFrameIntoClientArea(hwnd, &m);
}

inline bool open_file(const std::wstring& path) {
    SHELLEXECUTEINFOW sei{.cbSize = sizeof(sei)};
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = path.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

inline bool reveal_in_explorer(const std::wstring& path) {
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (!pidl) return false;
    const HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
    ILFree(pidl);
    return SUCCEEDED(hr);
}

inline bool reveal_in_explorer(std::span<const std::wstring> paths) {
    if (paths.empty()) return false;
    if (paths.size() == 1) return reveal_in_explorer(paths[0]);

    std::vector<PIDLIST_ABSOLUTE> pidls;
    pidls.reserve(paths.size());
    for (const auto& p : paths) {
        if (PIDLIST_ABSOLUTE id = ILCreateFromPathW(p.c_str())) {
            pidls.push_back(id);
        }
    }
    const auto free_pidls = wil::scope_exit([&] {
        for (auto* id : pidls) ILFree(id);
    });
    if (pidls.empty()) return false;
    if (pidls.size() == 1) {
        return SUCCEEDED(SHOpenFolderAndSelectItems(pidls[0], 0, nullptr, 0));
    }

    PIDLIST_ABSOLUTE parent = ILCloneFull(pidls.front());
    if (!parent) return false;
    const auto free_parent = wil::scope_exit([&] { ILFree(parent); });
    ILRemoveLastID(parent);

    std::vector<PCUITEMID_CHILD> children;
    children.reserve(pidls.size());
    for (const auto* id : pidls) {
        PIDLIST_ABSOLUTE pp = ILCloneFull(id);
        if (!pp) continue;
        ILRemoveLastID(pp);
        const bool same = ILIsEqual(pp, parent) != FALSE;
        ILFree(pp);
        if (same) children.push_back(ILFindLastID(id));
    }
    if (children.size() <= 1) {
        return SUCCEEDED(SHOpenFolderAndSelectItems(pidls.front(), 0, nullptr, 0));
    }
    return SUCCEEDED(SHOpenFolderAndSelectItems(parent, static_cast<UINT>(children.size()), children.data(), 0));
}

/// Moves one or more files to the Windows Recycle Bin in a single shell operation
/// (falls back to std::filesystem::remove per file if Recycle Bin fails).
inline bool delete_files_to_recycle_bin(std::span<const std::wstring> paths) {
    std::wstring double_nul;
    std::vector<std::wstring_view> existing;
    existing.reserve(paths.size());
    std::error_code ec;
    for (const auto& path : paths) {
        if (fs::exists(path, ec)) {
            existing.push_back(path);
            double_nul.append(path);
            double_nul.push_back(L'\0');
        }
    }
    if (existing.empty()) return true;
    double_nul.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = double_nul.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
    if (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted) return true;

    bool all_ok = true;
    for (const auto path : existing) {
        std::error_code rm_ec;
        if (fs::exists(path, rm_ec) && !fs::remove(path, rm_ec)) {
            all_ok = false;
        }
    }
    return all_ok;
}

/// Moves a file to the Windows Recycle Bin (falls back to std::filesystem::remove if Recycle Bin fails).
inline bool delete_file_to_recycle_bin(const std::wstring& path) {
    return delete_files_to_recycle_bin(std::span<const std::wstring>{&path, 1});
}

inline std::optional<std::wstring> browse_folder_dialog(HWND owner, const wchar_t* title, const std::wstring& initial) {
    wil::com_ptr<IFileDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) {
        return std::nullopt;
    }
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | static_cast<DWORD>(FOS_PICKFOLDERS) | static_cast<DWORD>(FOS_FORCEFILESYSTEM) | static_cast<DWORD>(FOS_PATHMUSTEXIST));
    }
    if (title) dlg->SetTitle(title);
    if (!initial.empty()) {
        wil::com_ptr<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
            dlg->SetFolder(item.get());
        }
    }
    if (FAILED(dlg->Show(owner))) return std::nullopt;
    wil::com_ptr<IShellItem> res;
    if (FAILED(dlg->GetResult(&res)) || !res) return std::nullopt;
    PWSTR p = nullptr;
    if (FAILED(res->GetDisplayName(SIGDN_FILESYSPATH, &p)) || !p) return std::nullopt;
    std::wstring out{p};
    CoTaskMemFree(p);
    return out;
}

inline std::optional<std::wstring> browse_file_dialog(HWND owner, const wchar_t* title, const std::wstring& initial_dir,
                                                      std::span<const COMDLG_FILTERSPEC> filters = {}) {
    wil::com_ptr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) {
        return std::nullopt;
    }
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | static_cast<DWORD>(FOS_FORCEFILESYSTEM) | static_cast<DWORD>(FOS_FILEMUSTEXIST) | static_cast<DWORD>(FOS_PATHMUSTEXIST));
    }
    if (title) dlg->SetTitle(title);
    if (!filters.empty()) {
        (void)dlg->SetFileTypes(static_cast<UINT>(filters.size()), filters.data());
        (void)dlg->SetFileTypeIndex(1);
    }
    if (!initial_dir.empty()) {
        wil::com_ptr<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial_dir.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
            dlg->SetFolder(item.get());
        }
    }
    if (FAILED(dlg->Show(owner))) return std::nullopt;
    wil::com_ptr<IShellItem> res;
    if (FAILED(dlg->GetResult(&res)) || !res) return std::nullopt;
    PWSTR p = nullptr;
    if (FAILED(res->GetDisplayName(SIGDN_FILESYSPATH, &p)) || !p) return std::nullopt;
    std::wstring out{p};
    CoTaskMemFree(p);
    return out;
}

// ---------------------------------------------------------------------------------------------
// OLE Drag & Drop + Fast Zero-Shell Clipboard
// ---------------------------------------------------------------------------------------------

using ulp::ui::AsyncDataObject;
using ulp::ui::media_data_object;
using ulp::ui::set_data_bytes;

inline wil::com_ptr<AsyncDataObject> drag_media(HWND hwnd, std::span<const std::wstring> paths) {
    return ulp::ui::drag_files(hwnd, paths);
}

inline CLIPFORMAT clipboard_format_png() noexcept {
    static const auto cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"PNG"));
    return cf;
}

inline CLIPFORMAT clipboard_format_drop_effect() noexcept {
    static const auto cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT));
    return cf;
}

inline HGLOBAL alloc_hglobal_bytes(const void* data, size_t n) noexcept {
    if (!data || n == 0u) return nullptr;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, n);
    if (!h) return nullptr;
    void* p = GlobalLock(h);
    if (!p) {
        GlobalFree(h);
        return nullptr;
    }
    std::memcpy(p, data, n);
    GlobalUnlock(h);
    return h;
}

/// Streams a file directly into a newly allocated `HGLOBAL` via `CreateFileW` + `ReadFile`
/// with an upfront size check (zero intermediate buffer and zero extra copy).
inline HGLOBAL alloc_hglobal_from_file(const std::wstring& path, size_t max_bytes = 128ull << 20u) noexcept {
    if (path.empty() || max_bytes == 0u) return nullptr;
    const wil::unique_hfile file{CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (!file) return nullptr;

    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(file.get(), &fsz) || fsz.QuadPart <= 0 || std::cmp_greater_equal(fsz.QuadPart, max_bytes)) {
        return nullptr;
    }

    const auto total = static_cast<size_t>(fsz.QuadPart);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, total);
    if (!h) return nullptr;
    auto* dst = static_cast<uint8_t*>(GlobalLock(h));
    if (!dst) {
        GlobalFree(h);
        return nullptr;
    }

    size_t offset = 0;
    while (offset < total) {
        const auto chunk = static_cast<DWORD>(std::min<size_t>(total - offset, 64ull << 20u));
        DWORD got = 0;
        if (!ReadFile(file.get(), dst + offset, chunk, &got, nullptr) || got == 0u) {
            GlobalUnlock(h);
            GlobalFree(h);
            return nullptr;
        }
        offset += got;
    }
    GlobalUnlock(h);
    return h;
}

/// Builds a bottom-up 32bpp `CF_DIB` HGLOBAL directly from a top-down BGRA `Raster` in a single pass.
inline HGLOBAL alloc_hglobal_dib_from_raster(const Raster& image) noexcept {
    if (image.w == 0 || image.h == 0) return nullptr;
    const uint64_t total_pixels = static_cast<uint64_t>(image.w) * image.h;
    constexpr uint64_t MAX_DIB_PIXELS = 1ull << 28u;
    if (total_pixels > MAX_DIB_PIXELS) return nullptr;
    const size_t stride = static_cast<size_t>(image.w) * 4u;
    const size_t byte_size = static_cast<size_t>(total_pixels) * 4u;
    if (image.pixels.size() < byte_size) return nullptr;

    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + byte_size);
    if (!h) return nullptr;
    auto* dst = static_cast<uint8_t*>(GlobalLock(h));
    if (!dst) {
        GlobalFree(h);
        return nullptr;
    }
    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(image.w);
    bih.biHeight = static_cast<LONG>(image.h); // bottom-up
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = static_cast<DWORD>(byte_size);
    std::memcpy(dst, &bih, sizeof(bih));
    uint8_t* pixels_dst = dst + sizeof(BITMAPINFOHEADER);
    for (UINT y = 0; y < image.h; ++y) {
        std::memcpy(pixels_dst + (stride * (image.h - 1u - y)),
                    image.pixels.data() + (stride * y), stride);
    }
    GlobalUnlock(h);
    return h;
}

/// Decodes an image file into a bottom-up 32bpp `CF_DIB` HGLOBAL without repopulating `capture_pool`.
/// For normal EXIF orientation (1), decodes strip-by-strip (~1 MiB scratch) directly into the HGLOBAL,
/// eliminating the full-frame intermediate `Raster` allocation and copy.
inline HGLOBAL alloc_hglobal_dib_from_file(const std::wstring& path, IWICImagingFactory* shared_wic = nullptr) {
    if (path.empty()) return nullptr;
    constexpr uint64_t MAX_DIB_PIXELS = 1ull << 28u;

    wil::com_ptr<IWICImagingFactory> owned_wic;
    IWICImagingFactory* wic = shared_wic;
    if (!wic) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&owned_wic)))) {
            return nullptr;
        }
        wic = owned_wic.get();
    }

    wil::com_ptr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) {
        return nullptr;
    }
    wil::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return nullptr;

    UINT w = 0;
    UINT h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0u || h == 0u) return nullptr;
    const uint64_t total_pixels = static_cast<uint64_t>(w) * h;
    if (total_pixels > MAX_DIB_PIXELS || w > (std::numeric_limits<UINT>::max() / 4u) ||
        total_pixels > (std::numeric_limits<UINT>::max() / 4u)) {
        return nullptr;
    }

    USHORT orientation = 1;
    wil::com_ptr<IWICMetadataQueryReader> meta;
    if (SUCCEEDED(frame->GetMetadataQueryReader(&meta))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(meta->GetMetadataByName(L"System.Photo.Orientation", &v)) && v.vt == VT_UI2) {
            orientation = v.uiVal;
        }
        PropVariantClear(&v);
    }

    // Rotated/flipped EXIF images fall back to full unpooled decode (never repopulating capture_pool).
    if (orientation >= 2u && orientation <= 8u) {
        if (const auto decoded = decode_image(path, 0, false, wic, MAX_DIB_PIXELS, nullptr, nullptr)) {
            return alloc_hglobal_dib_from_raster(*decoded);
        }
        return nullptr;
    }

    wil::com_ptr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }

    const size_t stride = static_cast<size_t>(w) * 4u;
    const size_t byte_size = static_cast<size_t>(total_pixels) * 4u;
    constexpr size_t TARGET_STRIP_BYTES = 1ull << 20u; // ~1 MiB scratch
    const auto max_rows_for_budget = static_cast<UINT>(std::max<size_t>(1u, TARGET_STRIP_BYTES / stride));
    const UINT strip_rows = std::min<UINT>({h, 64u, max_rows_for_budget});
    ByteBuffer strip_buf(static_cast<size_t>(strip_rows) * stride);

    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + byte_size);
    if (!hg) return nullptr;
    auto* dst = static_cast<uint8_t*>(GlobalLock(hg));
    if (!dst) {
        GlobalFree(hg);
        return nullptr;
    }

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(w);
    bih.biHeight = static_cast<LONG>(h); // bottom-up
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = static_cast<DWORD>(byte_size);
    std::memcpy(dst, &bih, sizeof(bih));
    uint8_t* pixels_dst = dst + sizeof(BITMAPINFOHEADER);

    for (UINT y = 0; y < h; y += strip_rows) {
        const UINT rows = std::min<UINT>(strip_rows, h - y);
        const WICRect rc{
            .X = 0,
            .Y = static_cast<INT>(y),
            .Width = static_cast<INT>(w),
            .Height = static_cast<INT>(rows),
        };
        const auto strip_bytes = static_cast<UINT>(static_cast<size_t>(rows) * stride);
        if (FAILED(conv->CopyPixels(&rc, static_cast<UINT>(stride), strip_bytes, strip_buf.data()))) {
            GlobalUnlock(hg);
            GlobalFree(hg);
            return nullptr;
        }
        for (UINT r = 0; r < rows; ++r) {
            std::memcpy(pixels_dst + (stride * (h - 1u - (y + r))),
                        strip_buf.data() + (stride * r), stride);
        }
    }

    GlobalUnlock(hg);
    return hg;
}

inline HGLOBAL alloc_hglobal_hdrop(std::span<const std::wstring> paths) noexcept {
    if (paths.empty()) return nullptr;
    size_t total = sizeof(DROPFILES) + sizeof(wchar_t); // trailing double-NUL
    for (const auto& p : paths) {
        total += (p.size() + 1u) * sizeof(wchar_t);
    }
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, total);
    if (!h) return nullptr;
    auto* dst = static_cast<uint8_t*>(GlobalLock(h));
    if (!dst) {
        GlobalFree(h);
        return nullptr;
    }
    DROPFILES df{};
    df.pFiles = sizeof(DROPFILES);
    df.fWide = TRUE;
    std::memcpy(dst, &df, sizeof(df));
    size_t off = sizeof(DROPFILES);
    for (const auto& p : paths) {
        const size_t bytes = (p.size() + 1u) * sizeof(wchar_t);
        std::memcpy(dst + off, p.c_str(), bytes);
        off += bytes;
    }
    const wchar_t nul = L'\0';
    std::memcpy(dst + off, &nul, sizeof(nul));
    GlobalUnlock(h);
    return h;
}

/// Lightweight COM `IDataObject` for the clipboard that avoids `ILCreateFromPathW` / `SHCreateDataObject`
/// (eliminating Shell/OneDrive namespace stalls) and serves in-memory captures immediately:
///   - `CF_DIB`:   instant single-pass conversion from `Raster` (lazily decoded from disk after idle trim)
///   - `PNG`:      served from in-memory `CapturePipelineState` / preloaded PNG bytes (lazily re-read after idle trim)
///   - `CF_HDROP` + `CFSTR_PREFERREDDROPEFFECT`: served directly from path(s) once flushed to disk
class ClipboardDataObject final : public IDataObject {
public:
    /// Live in-memory screenshot capture (zero wait for disk/SQLite on `OleSetClipboard` and `CF_DIB`).
    ClipboardDataObject(std::shared_ptr<const Raster> raster,
                        std::shared_ptr<CapturePipelineState> state,
                        IWICImagingFactory* shared_wic = nullptr)
        : payload_{std::make_shared<ClipboardPayload>()} {
        payload_->raster = std::move(raster);
        payload_->state = std::move(state);
        payload_->wic = shared_wic;
        init_formats();
    }

    /// Already-saved file(s) from history or recording (optional in-memory raster & PNG bytes).
    /// When `single_is_image` is true without a pre-decoded `raster`, `CF_DIB` is still advertised
    /// and decoded lazily from disk only if a paste target actually requests `CF_DIB`.
    /// Similarly, when `single_is_png` is true without preloaded `png_bytes`, `"PNG"` is advertised
    /// and read lazily from disk only when a paste target asks for `"PNG"`.
    ClipboardDataObject(std::vector<std::wstring> paths,
                        bool single_is_image = false,
                        std::shared_ptr<const Raster> raster = {},
                        std::string png_bytes = {},
                        bool single_is_png = false,
                        IWICImagingFactory* shared_wic = nullptr)
        : payload_{std::make_shared<ClipboardPayload>()} {
        payload_->static_paths = std::move(paths);
        payload_->static_single_is_image = single_is_image;
        payload_->static_single_is_png = single_is_png || !png_bytes.empty();
        payload_->wic = shared_wic;
        payload_->raster = std::move(raster);
        if (!png_bytes.empty()) {
            payload_->static_png = std::make_shared<const std::string>(std::move(png_bytes));
        }
        init_formats();
    }

    ClipboardDataObject(const ClipboardDataObject&) = delete;
    ClipboardDataObject& operator=(const ClipboardDataObject&) = delete;
    ClipboardDataObject(ClipboardDataObject&&) = delete;
    ClipboardDataObject& operator=(ClipboardDataObject&&) = delete;

    [[nodiscard]] const std::shared_ptr<ClipboardPayload>& payload() const noexcept { return payload_; }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDataObject)) {
            *ppv = static_cast<IDataObject*>(this);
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

    IFACEMETHODIMP GetData(FORMATETC* pfe, STGMEDIUM* psm) noexcept override {
        if (!pfe || !psm) return E_POINTER;
        std::memset(psm, 0, sizeof(*psm));
        const HRESULT qhr = QueryGetData(pfe);
        if (FAILED(qhr)) return qhr;

        HGLOBAL h = nullptr;
        try {
            if (pfe->cfFormat == CF_DIB) {
                std::shared_ptr<const Raster> raster;
                {
                    const std::scoped_lock lk{payload_->mx};
                    raster = payload_->raster;
                }
                if (raster) {
                    h = alloc_hglobal_dib_from_raster(*raster);
                } else {
                    const std::wstring* fallback_path = nullptr;
                    if (payload_->state && payload_->state->is_saved_ok() && !payload_->state->path.empty()) {
                        fallback_path = &payload_->state->path;
                    } else if (payload_->static_paths.size() == 1 && !payload_->static_paths[0].empty()) {
                        fallback_path = payload_->static_paths.data();
                    }
                    if (fallback_path) {
                        h = alloc_hglobal_dib_from_file(*fallback_path, payload_->wic.get());
                    }
                }
            } else if (pfe->cfFormat == clipboard_format_png()) {
                const std::wstring* fallback_path = nullptr;
                if (payload_->state) {
                    if (const auto bytes = payload_->state->acquire_encoded(5000u); bytes && !bytes->empty()) {
                        h = alloc_hglobal_bytes(bytes->data(), bytes->size());
                    } else if (payload_->state->is_saved_ok() && !payload_->state->path.empty()) {
                        fallback_path = &payload_->state->path;
                    }
                } else {
                    std::shared_ptr<const std::string> png;
                    {
                        const std::scoped_lock lk{payload_->mx};
                        png = payload_->static_png;
                    }
                    if (png && !png->empty()) {
                        h = alloc_hglobal_bytes(png->data(), png->size());
                    } else if (payload_->static_paths.size() == 1 && !payload_->static_paths[0].empty()) {
                        fallback_path = payload_->static_paths.data();
                    }
                }
                if (!h && fallback_path) {
                    h = alloc_hglobal_from_file(*fallback_path);
                }
            } else if (pfe->cfFormat == CF_HDROP) {
                if (payload_->state) {
                    if (payload_->state->wait_saved(8000u) && !payload_->state->path.empty()) {
                        const std::span<const std::wstring> one{&payload_->state->path, 1};
                        h = alloc_hglobal_hdrop(one);
                    }
                } else if (!payload_->static_paths.empty()) {
                    h = alloc_hglobal_hdrop(payload_->static_paths);
                }
            } else if (pfe->cfFormat == clipboard_format_drop_effect()) {
                const DWORD effect = DROPEFFECT_COPY;
                h = alloc_hglobal_bytes(&effect, sizeof(effect));
            }
        } catch (...) {
            return E_FAIL;
        }

        if (!h) return E_FAIL;
        psm->tymed = TYMED_HGLOBAL;
        psm->hGlobal = h;
        psm->pUnkForRelease = nullptr;
        return S_OK;
    }

    IFACEMETHODIMP GetDataHere(FORMATETC* /*pfe*/, STGMEDIUM* /*psm*/) noexcept override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP QueryGetData(FORMATETC* pfe) noexcept override {
        if (!pfe) return E_POINTER;
        if (pfe->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (pfe->lindex != -1) return DV_E_LINDEX;
        if ((pfe->tymed & static_cast<DWORD>(TYMED_HGLOBAL)) == 0u) return DV_E_TYMED;
        for (size_t i = 0; i < format_count_; ++i) {
            if (formats_[i].cfFormat == pfe->cfFormat) return S_OK;
        }
        return DV_E_FORMATETC;
    }

    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC* pfe_in, FORMATETC* pfe_out) noexcept override {
        if (!pfe_in || !pfe_out) return E_POINTER;
        *pfe_out = *pfe_in;
        pfe_out->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }

    IFACEMETHODIMP SetData(FORMATETC* /*pfe*/, STGMEDIUM* /*psm*/, BOOL /*fRelease*/) noexcept override {
        return E_NOTIMPL;
    }

    IFACEMETHODIMP EnumFormatEtc(DWORD dwDirection, IEnumFORMATETC** ppEnum) noexcept override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = nullptr;
        if (dwDirection != DATADIR_GET) return E_NOTIMPL;
        return SHCreateStdEnumFmtEtc(static_cast<UINT>(format_count_), formats_.data(), ppEnum);
    }

    IFACEMETHODIMP DAdvise(FORMATETC* /*pfe*/, DWORD /*advf*/, IAdviseSink* /*pAdv*/, DWORD* /*pdwConn*/) noexcept override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    IFACEMETHODIMP DUnadvise(DWORD /*dwConn*/) noexcept override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA** /*ppEnum*/) noexcept override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

private:
    ~ClipboardDataObject() = default;

    void add_format(CLIPFORMAT cf) noexcept {
        if (format_count_ >= formats_.size()) return;
        formats_[format_count_++] = FORMATETC{
            .cfFormat = cf,
            .ptd = nullptr,
            .dwAspect = DVASPECT_CONTENT,
            .lindex = -1,
            .tymed = TYMED_HGLOBAL,
        };
    }

    void init_formats() noexcept {
        // Advertise CF_DIB first so clipboard viewers and image paste targets get an instant hit
        // (served from RAM for live captures or lazily decoded from disk for saved history images).
        const bool has_dib = (payload_->raster && payload_->raster->w > 0 && payload_->raster->h > 0) ||
                             (payload_->static_single_is_image && payload_->static_paths.size() == 1 && !payload_->static_paths[0].empty());
        if (has_dib) {
            add_format(CF_DIB);
        }
        const bool has_png = (payload_->state && payload_->state->has_png_format) ||
                             (payload_->static_png && !payload_->static_png->empty()) ||
                             (payload_->static_single_is_png && payload_->static_paths.size() == 1 && !payload_->static_paths[0].empty());
        if (has_png) {
            add_format(clipboard_format_png());
        }
        const bool has_paths = (payload_->state && !payload_->state->path.empty()) ||
                               !payload_->static_paths.empty();
        if (has_paths) {
            add_format(CF_HDROP);
            add_format(clipboard_format_drop_effect());
        }
    }

    std::atomic<ULONG> ref_count_{1};
    std::shared_ptr<ClipboardPayload> payload_;
    std::array<FORMATETC, 4> formats_{};
    size_t format_count_ = 0;
};

inline bool ole_set_clipboard_with_retry(IDataObject* obj) noexcept {
    if (!obj) return false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const HRESULT hr = OleSetClipboard(obj);
        if (SUCCEEDED(hr)) return true;
        if (hr != CLIPBRD_E_CANT_OPEN) return false;
        Sleep(5);
    }
    return false;
}

/// Immediately sets the clipboard for an in-flight screenshot capture using in-memory data.
inline bool copy_live_capture_to_clipboard(std::shared_ptr<const Raster> raster,
                                           std::shared_ptr<CapturePipelineState> state,
                                           ClipboardTrimTracker* tracker = nullptr,
                                           IWICImagingFactory* shared_wic = nullptr) {
    if (!raster && !state) return false;
    wil::com_ptr<ClipboardDataObject> obj;
    obj.attach(new (std::nothrow) ClipboardDataObject(std::move(raster), std::move(state), shared_wic));
    if (!obj) return false;
    const bool ok = ole_set_clipboard_with_retry(obj.get());
    if (ok && tracker) tracker->track(obj->payload());
    return ok;
}

inline bool copy_captures_to_clipboard(std::span<const std::wstring> paths, bool single_is_image,
                                       std::shared_ptr<const Raster> raster = {},
                                       ClipboardTrimTracker* tracker = nullptr,
                                       IWICImagingFactory* shared_wic = nullptr) {
    if (paths.empty()) return false;
    std::vector<std::wstring> path_list(paths.begin(), paths.end());
    std::shared_ptr<const Raster> owned_raster;
    const bool lazy_single_image = (path_list.size() == 1 && single_is_image);
    bool lazy_single_png = false;
    if (lazy_single_image) {
        owned_raster = std::move(raster);
        const std::wstring& p0 = path_list[0];
        lazy_single_png = p0.size() >= 4 && _wcsicmp(p0.c_str() + (p0.size() - 4), L".png") == 0;
    }
    wil::com_ptr<ClipboardDataObject> obj;
    obj.attach(new (std::nothrow) ClipboardDataObject(
        std::move(path_list), lazy_single_image, std::move(owned_raster), {}, lazy_single_png, shared_wic));
    if (!obj) return false;
    const bool ok = ole_set_clipboard_with_retry(obj.get());
    if (ok && tracker) tracker->track(obj->payload());
    return ok;
}

inline bool copy_capture_to_clipboard(const std::wstring& path, bool is_image,
                                      std::shared_ptr<const Raster> raster = {},
                                      ClipboardTrimTracker* tracker = nullptr,
                                      IWICImagingFactory* shared_wic = nullptr) {
    return copy_captures_to_clipboard(std::span<const std::wstring>{&path, 1}, is_image, std::move(raster), tracker, shared_wic);
}

} // namespace capusy::ui
