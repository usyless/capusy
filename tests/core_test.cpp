#include "check.hpp"

#include <capusy/audio_capture.hpp>
#include <capusy/capture_logic.hpp>
#include <capusy/cli.hpp>
#include <capusy/color_logic.hpp>
#include <capusy/history_store.hpp>
#include <capusy/hotkeys.hpp>
#include <capusy/recording_logic.hpp>
#include <capusy/sharex_import.hpp>
#include <capusy/startup_logic.hpp>
#include <capusy/update_logic.hpp>
#include <capusy/ui/anim.hpp>
#include <capusy/ui/dirty_rects.hpp>
#include <capusy/ui/fit.hpp>
#include <capusy/ui/flow.hpp>
#include <capusy/ui/window_bounds.hpp>
#include <usylibpp/files.hpp>
#include <usylibpp/ui/tooltip.hpp>
#include <usylibpp/util/byte_buffer.hpp>

#include <array>
#include <filesystem>
#include <thread>

namespace fs = std::filesystem;

static void test_startup_logic() {
    using namespace capusy;
    const std::array<uint8_t, 12> enabled_bytes = {0x02, 0x00, 0x00, 0x00};
    const std::array<uint8_t, 12> disabled_bytes = {0x03, 0x00, 0x00, 0x00};
    CHECK(is_startup_approved_bytes(enabled_bytes));
    CHECK(!is_startup_approved_bytes(disabled_bytes));
    CHECK(is_startup_approved_bytes({}));

    const auto q = extract_startup_command_exe(L"\"C:\\Program Files\\capusy\\capusy.exe\" --minimized");
    CHECK(q.primary == L"C:\\Program Files\\capusy\\capusy.exe");
    CHECK(q.fallback.empty());

    const auto u = extract_startup_command_exe(L"C:\\capusy\\capusy.exe --tray");
    CHECK(u.primary == L"C:\\capusy\\capusy.exe --tray");
    CHECK(u.fallback == L"C:\\capusy\\capusy.exe");

    const auto bad = extract_startup_command_exe(L"\"C:\\unclosed.exe");
    CHECK(bad.primary.empty());
}

static void test_hotkey_collisions() {
    using namespace capusy;
    // OpenFolder hotkey must be disabled by default
    const HotkeyBinding def_folder = default_hotkey(HotkeyAction::OpenFolder);
    CHECK(!def_folder.enabled);
    CHECK(hotkey_action_label(HotkeyAction::OpenFolder)[0] != L'\0');

    std::array<HotkeyBinding, HOTKEY_COUNT> bindings = {{
        {.enabled = true, .mods = MOD_ALT | MOD_SHIFT, .vk = '1'},
        {.enabled = true, .mods = MOD_ALT | MOD_SHIFT, .vk = '2'},
        {.enabled = true, .mods = MOD_ALT | MOD_SHIFT, .vk = '3'},
        {.enabled = true, .mods = MOD_ALT | MOD_SHIFT, .vk = 'H'},
        {.enabled = true, .mods = MOD_ALT | MOD_SHIFT, .vk = 'C'},
        {.enabled = true, .mods = MOD_ALT | MOD_SHIFT, .vk = '4'},
        {.enabled = false, .mods = MOD_ALT | MOD_SHIFT, .vk = 'F'},
    }};

    for (size_t i = 0; i < HOTKEY_COUNT; ++i) {
        CHECK(!find_internal_hotkey_conflict(bindings, i).has_value());
    }

    // Candidate colliding with action 1
    const auto c1 = check_candidate_hotkey_conflict(bindings, 0, MOD_ALT | MOD_SHIFT, '2');
    CHECK(c1.has_value() && *c1 == HotkeyAction::RegionScreenshot);

    // Same key on self is NOT a conflict
    CHECK(!check_candidate_hotkey_conflict(bindings, 0, MOD_ALT | MOD_SHIFT, '1').has_value());

    // Duplicate enabled bindings detected
    bindings[2] = bindings[0];
    const auto c2 = find_internal_hotkey_conflict(bindings, 2);
    CHECK(c2.has_value() && *c2 == HotkeyAction::FullScreenshot);

    // Disabled binding does not collide
    bindings[0].enabled = false;
    CHECK(!find_internal_hotkey_conflict(bindings, 2).has_value());

    // Standalone keys
    CHECK(is_standalone_hotkey_vk(VK_SNAPSHOT));
    CHECK(is_standalone_hotkey_vk(VK_F9));
    CHECK(!is_standalone_hotkey_vk('A'));

    // PrintScreen standalone & modified keybind logic
    CHECK(resolve_recorded_hotkey_mods(0, VK_SNAPSHOT) == 0u);
    CHECK(resolve_recorded_hotkey_mods(MOD_CONTROL, VK_SNAPSHOT) == MOD_CONTROL);
    CHECK(resolve_recorded_hotkey_mods(MOD_SHIFT | MOD_ALT, VK_SNAPSHOT) == (MOD_SHIFT | MOD_ALT));
    CHECK(resolve_recorded_hotkey_mods(MOD_WIN, VK_SNAPSHOT) == MOD_WIN);
    CHECK(resolve_recorded_hotkey_mods(0, 'A') == MOD_ALT);
    CHECK(resolve_recorded_hotkey_mods(MOD_CONTROL, 'A') == MOD_CONTROL);

    CHECK(is_modifier_vk(VK_SHIFT));
    CHECK(is_modifier_vk(VK_LSHIFT));
    CHECK(is_modifier_vk(VK_RCONTROL));
    CHECK(is_modifier_vk(VK_RMENU));
    CHECK(is_modifier_vk(VK_LWIN));
    CHECK(!is_modifier_vk(VK_SNAPSHOT));

    CHECK(format_hotkey(0, VK_SNAPSHOT) == L"PrintScreen");
    CHECK(format_hotkey(MOD_CONTROL | MOD_SHIFT, VK_SNAPSHOT) == L"Ctrl + Shift + PrintScreen");
    CHECK(format_hotkey(MOD_ALT, VK_SNAPSHOT, true) == L"Alt+PrintScreen");
    CHECK(format_hotkey(MOD_WIN, VK_SNAPSHOT, true) == L"Win+PrintScreen");

    // Distinct PrintScreen combinations do not collide with each other
    bindings[0] = {.enabled = true, .mods = 0, .vk = VK_SNAPSHOT};
    bindings[1] = {.enabled = true, .mods = MOD_SHIFT, .vk = VK_SNAPSHOT};
    CHECK(!find_internal_hotkey_conflict(bindings, 0).has_value());
    CHECK(!find_internal_hotkey_conflict(bindings, 1).has_value());
    CHECK(check_candidate_hotkey_conflict(bindings, 2, MOD_SHIFT, VK_SNAPSHOT) == HotkeyAction::RegionScreenshot);
    CHECK(any_printscreen_hotkey(bindings));

    // Windows PrintScreen registry evaluation & fallback policy
    CHECK(is_windows_printscreen_disabled_value(0u));
    CHECK(!is_windows_printscreen_disabled_value(1u));
    CHECK(!is_windows_printscreen_disabled_value(std::nullopt));
    CHECK(is_windows_reserved_printscreen(0, VK_SNAPSHOT));
    CHECK(is_windows_reserved_printscreen(MOD_WIN, VK_SNAPSHOT));
    CHECK(!is_windows_reserved_printscreen(MOD_CONTROL, VK_SNAPSHOT));
    CHECK(!is_windows_reserved_printscreen(0, VK_F9));

    const HotkeyBinding prtscn_hb{.enabled = true, .mods = 0, .vk = VK_SNAPSHOT};
    const HotkeyBinding win_prtscn_hb{.enabled = true, .mods = MOD_WIN, .vk = VK_SNAPSHOT};
    const HotkeyBinding f9_hb{.enabled = true, .mods = 0, .vk = VK_F9};
    CHECK(should_use_printscreen_hook_fallback(prtscn_hb, true));
    CHECK(should_use_printscreen_hook_fallback(win_prtscn_hb, true));
    CHECK(!should_use_printscreen_hook_fallback(prtscn_hb, false));
    CHECK(!should_use_printscreen_hook_fallback(f9_hb, true));
    CHECK(is_hotkey_active(HotkeyState::Registered));
    CHECK(is_hotkey_active(HotkeyState::RegisteredHook));
    CHECK(!is_hotkey_active(HotkeyState::Unavailable));
    CHECK(!is_hotkey_active(HotkeyState::Disabled));
}

static void test_history_store() {
    using namespace capusy;
    const fs::path tmp = fs::temp_directory_path() / L"capusy_test_history.db";
    std::error_code ec;
    fs::remove(tmp, ec);
    fs::remove(tmp.wstring() + L"-wal", ec);
    fs::remove(tmp.wstring() + L"-shm", ec);

    HistoryStore store;
    std::string err;
    CHECK(store.open(tmp, &err));
    CHECK(store.opened());

    CaptureEntry e1{
        .path = "C:\\Captures\\2026-11\\shot1.png",
        .kind = CaptureKind::Image,
        .mode = CaptureMode::Full,
        .created_at = 1000,
        .width = 3840,
        .height = 1080,
        .size_bytes = 204800,
        .duration_ms = 0,
        .window_title = "main.cpp - Visual Studio Code",
        .process_name = "Code.exe",
        .format = "PNG",
    };
    CaptureEntry e2{
        .path = "C:\\Captures\\2026-11\\clip1.mp4",
        .kind = CaptureKind::Video,
        .mode = CaptureMode::Recording,
        .created_at = 2000,
        .width = 1280,
        .height = 720,
        .size_bytes = 1048576,
        .duration_ms = 5400,
        .window_title = "YouTube - Chrome",
        .process_name = "chrome.exe",
        .format = "MP4",
    };
    CHECK(store.insert(e1, &err));
    CHECK(e1.id > 0);
    CHECK(store.insert(e2, &err));
    CHECK(e2.id > 0);

    const auto all = store.list_recent(100);
    CHECK(all.has_value() && all->size() == 2);
    CHECK((*all)[0].path == "C:\\Captures\\2026-11\\clip1.mp4"); // newest first
    CHECK((*all)[0].window_title == "YouTube - Chrome");
    CHECK((*all)[0].process_name == "chrome.exe");
    CHECK((*all)[0].format == "MP4");
    CHECK((*all)[1].path == "C:\\Captures\\2026-11\\shot1.png");
    CHECK((*all)[1].window_title == "main.cpp - Visual Studio Code");
    CHECK((*all)[1].process_name == "Code.exe");
    CHECK((*all)[1].format == "PNG");

    const auto imgs = store.list_recent(100, CaptureKind::Image);
    CHECK(imgs.has_value() && imgs->size() == 1);
    const auto vids = store.list_recent(100, CaptureKind::Video);
    CHECK(vids.has_value() && vids->size() == 1 && (*vids)[0].duration_ms == 5400);

    const auto st = store.stats();
    CHECK(st.has_value() && st->total_count == 2 && st->image_count == 1 && st->video_count == 1);

    CHECK(store.remove(e1.id));
    const auto after = store.list_recent(100);
    CHECK(after.has_value() && after->size() == 1);

    // Verify batch removal in a transaction
    CaptureEntry e3{
        .path = "C:\\Captures\\2026-11\\shot2.png",
        .kind = CaptureKind::Image,
        .mode = CaptureMode::Region,
        .created_at = 3000,
    };
    CaptureEntry e4{
        .path = "C:\\Captures\\2026-11\\shot3.png",
        .kind = CaptureKind::Image,
        .mode = CaptureMode::Region,
        .created_at = 4000,
    };
    CHECK(store.insert(e3, &err));
    CHECK(store.insert(e4, &err));
    const std::array<int64_t, 2> batch_ids = {e2.id, e4.id};
    CHECK(store.remove_many(batch_ids, &err));
    const auto after_batch = store.list_recent(100);
    CHECK(after_batch.has_value() && after_batch->size() == 1 && (*after_batch)[0].id == e3.id);

    store.close();
    fs::remove(tmp, ec);
    fs::remove(tmp.wstring() + L"-wal", ec);
    fs::remove(tmp.wstring() + L"-shm", ec);

    // Verify legacy schema migration (existing DB without window_title / process_name / format)
    sqlite3* legacy = nullptr;
    const auto u8 = tmp.u8string();
    const std::string utf8{reinterpret_cast<const char*>(u8.data()), u8.size()};
    CHECK(sqlite3_open(utf8.c_str(), &legacy) == SQLITE_OK);
    CHECK(sqlite3_exec(legacy,
                       "CREATE TABLE captures ("
                       "id INTEGER PRIMARY KEY AUTOINCREMENT, path TEXT NOT NULL UNIQUE, "
                       "kind INTEGER NOT NULL DEFAULT 0, mode INTEGER NOT NULL DEFAULT 0, "
                       "created_at INTEGER NOT NULL, width INTEGER NOT NULL DEFAULT 0, "
                       "height INTEGER NOT NULL DEFAULT 0, size_bytes INTEGER NOT NULL DEFAULT 0, "
                       "duration_ms INTEGER NOT NULL DEFAULT 0);"
                       "INSERT INTO captures(path, created_at) VALUES('C:\\old.png', 500);",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(legacy);

    CHECK(store.open(tmp, &err));
    const auto migrated = store.list_recent(10);
    CHECK(migrated.has_value() && migrated->size() == 1 && (*migrated)[0].path == "C:\\old.png" && (*migrated)[0].window_title.empty());
    CHECK(store.insert(e1, &err));
    store.release_memory();
    const auto after_release = store.list_recent(10);
    CHECK(after_release.has_value() && after_release->size() == 2);
    store.close();
    store.release_memory(); // no-op when closed
    fs::remove(tmp, ec);
    fs::remove(tmp.wstring() + L"-wal", ec);
    fs::remove(tmp.wstring() + L"-shm", ec);
}

static void test_capture_paths_and_formats() {
    using namespace capusy;
    CHECK(format_year_month(2026, 3) == L"2026-03");
    CHECK(format_year_month(2026, 11) == L"2026-11");

    const CaptureDateTime dt{.year = 2026, .month = 4, .day = 7, .hour = 9, .minute = 5, .second = 3, .millisecond = 42};
    const fs::path split = make_capture_path_for_time(fs::path{L"C:\\Caps"}, L".png", dt, 1, true);
    CHECK(split == fs::path{L"C:\\Caps"} / L"2026-04" / L"capusy_2026-04-07_09-05-03_042_1.png");

    const fs::path flat = make_capture_path_for_time(fs::path{L"C:\\Caps"}, L".jpg", dt, 2, false);
    CHECK(flat == fs::path{L"C:\\Caps"} / L"capusy_2026-04-07_09-05-03_042_2.jpg");

    // Window executable name prefix with fallback to "capusy"
    CHECK(sanitize_capture_prefix(L"Code.exe").view() == L"Code");
    CHECK(sanitize_capture_prefix(L"chrome.EXE").view() == L"chrome");
    CHECK(sanitize_capture_prefix(L"Discord").view() == L"Discord");
    CHECK(sanitize_capture_prefix(L"C:\\Program Files\\App\\My App.exe").view() == L"My App");
    CHECK(sanitize_capture_prefix(L"foo:bar*baz.exe").view() == L"foo_bar_baz");
    CHECK(sanitize_capture_prefix(L"").view() == L"capusy");
    CHECK(sanitize_capture_prefix(L"   ").view() == L"capusy");
    CHECK(sanitize_capture_prefix(L".exe").view() == L"capusy");
    CHECK(sanitize_capture_prefix(L"***").view() == L"capusy");
    CHECK(sanitize_capture_prefix(L"...").view() == L"capusy");

    const fs::path with_exe = make_capture_path_for_time(fs::path{L"C:\\Caps"}, L".png", dt, 3, true, L"Code.exe");
    CHECK(with_exe == fs::path{L"C:\\Caps"} / L"2026-04" / L"Code_2026-04-07_09-05-03_042_3.png");

    const fs::path fallback_empty = make_capture_path_for_time(fs::path{L"C:\\Caps"}, L".png", dt, 4, false, L"");
    CHECK(fallback_empty == fs::path{L"C:\\Caps"} / L"capusy_2026-04-07_09-05-03_042_4.png");

    const std::wstring long_exe(100, L'A');
    const fs::path long_path = make_capture_path_for_time(fs::path{L"C:\\Caps"}, L".png", dt, 5, false, long_exe);
    CHECK(long_path.filename().wstring() == std::wstring(63, L'A') + L"_2026-04-07_09-05-03_042_5.png");

    // Recording process-name matching and post-recording prefix application
    CHECK(same_process_name("Code.exe", "Code.exe"));
    CHECK(same_process_name("Code.exe", "code.EXE"));
    CHECK(!same_process_name("Code.exe", "chrome.exe"));
    CHECK(!same_process_name("", ""));
    CHECK(!same_process_name("Code.exe", ""));

    const fs::path rec_path = fs::path{L"C:\\Caps"} / L"2026-04" / L"capusy_2026-04-07_09-05-03_042_6.mp4";
    CHECK(apply_capture_prefix(rec_path, L"Code.exe") ==
          fs::path{L"C:\\Caps"} / L"2026-04" / L"Code_2026-04-07_09-05-03_042_6.mp4");
    CHECK(apply_capture_prefix(rec_path, L"") == rec_path);
    CHECK(apply_capture_prefix(rec_path, L"capusy.exe") == rec_path);
    const fs::path custom_path = fs::path{L"C:\\Caps"} / L"other_2026-04-07_09-05-03_042_6.mp4";
    CHECK(apply_capture_prefix(custom_path, L"Code.exe") == custom_path);

    CHECK(resolve_active_capture_dir_for_time(fs::path{L"C:\\Caps"}, dt, true) == fs::path{L"C:\\Caps"} / L"2026-04");
    CHECK(resolve_active_capture_dir_for_time(fs::path{L"C:\\Caps"}, dt, false) == fs::path{L"C:\\Caps"});

    CHECK(parse_image_format("png") == ImageFormat::Png);
    CHECK(parse_image_format("jpg") == ImageFormat::Jpeg);
    CHECK(parse_image_format("JPEG") == ImageFormat::Jpeg);
    CHECK(parse_image_format("bmp") == ImageFormat::Bmp);
    CHECK(parse_image_format("tiff") == ImageFormat::Tiff);
    CHECK(parse_image_format("unknown") == ImageFormat::Png);
    CHECK(image_format_ext(ImageFormat::Jpeg) == L".jpg");
    CHECK(image_format_supports_quality(ImageFormat::Jpeg));
    CHECK(!image_format_supports_quality(ImageFormat::Png));
}

static void test_history_selection() {
    using namespace capusy;
    std::vector<CaptureEntry> items;
    for (int64_t id = 10; id <= 50; id += 10) {
        CaptureEntry e;
        e.id = id;
        items.push_back(std::move(e));
    }

    HistorySelection sel;
    sel.reconcile(items, true);
    CHECK(sel.count() == 1 && sel.focus == 0 && sel.anchor == 0 && sel.contains(10));

    // Shift+click selects contiguous range and keeps anchor fixed
    CHECK(!sel.click(items, 3, false, true));
    CHECK(sel.count() == 4 && sel.focus == 3 && sel.anchor == 0);
    CHECK(sel.contains(10) && sel.contains(20) && sel.contains(30) && sel.contains(40) && !sel.contains(50));

    // Second Shift+click shrinks range back toward the same anchor
    CHECK(!sel.click(items, 1, false, true));
    CHECK(sel.count() == 2 && sel.focus == 1 && sel.anchor == 0);
    CHECK(sel.contains(10) && sel.contains(20) && !sel.contains(30));

    // Ctrl+click toggles individual item without clearing existing selection
    CHECK(!sel.click(items, 4, true, false));
    CHECK(sel.count() == 3 && sel.focus == 4 && sel.anchor == 4);
    CHECK(sel.contains(10) && sel.contains(20) && sel.contains(50));

    // Ctrl+click on already-selected focused item removes it and moves focus to closest remaining selected
    CHECK(!sel.click(items, 4, true, false));
    CHECK(sel.count() == 2 && sel.focus == 1 && !sel.contains(50));

    // Plain click on already-selected item in multi-select returns deferred=true (for drag-out)
    CHECK(sel.click(items, 0, false, false));
    CHECK(sel.count() == 2);

    // Ctrl+Shift+click adds range to existing selection without clearing
    CHECK(!sel.click(items, 3, true, false)); // select 40, anchor=3
    CHECK(!sel.click(items, 4, true, true));  // add range 3..4 (40, 50) while keeping 10, 20
    CHECK(sel.count() == 4 && sel.contains(10) && sel.contains(20) && sel.contains(40) && sel.contains(50));

    // Plain click on unselected item collapses immediately
    CHECK(!sel.click(items, 2, false, false));
    CHECK(sel.count() == 1 && sel.focus == 2 && sel.anchor == 2 && sel.contains(30));

    // Keyboard Shift+Down / Shift+Up extends and shrinks range around anchor
    CHECK(sel.move(items, 1, true));
    CHECK(sel.move(items, 1, true));
    CHECK(sel.count() == 3 && sel.focus == 4 && sel.anchor == 2 && sel.contains(30) && sel.contains(40) && sel.contains(50));
    CHECK(sel.move(items, -1, true));
    CHECK(sel.count() == 2 && sel.focus == 3 && sel.anchor == 2 && !sel.contains(50));

    // Reconcile preserves still-visible multi-selection & tracks anchor across index shifts
    std::vector<CaptureEntry> shifted;
    CaptureEntry newest;
    newest.id = 99;
    shifted.push_back(newest);
    shifted.push_back(items[2]); // id 30 (old anchor)
    shifted.push_back(items[3]); // id 40 (old focus)
    sel.reconcile(shifted, true, 40);
    CHECK(sel.count() == 2 && sel.focus == 2 && sel.anchor == 1 && sel.contains(30) && sel.contains(40));

    // Select all
    sel.select_all(shifted);
    CHECK(sel.count() == 3 && sel.selected_indices(shifted).size() == 3);

    // Large selection bucket table shrinks back down on clear(), select_single(), and non-keeping reconcile()
    std::vector<CaptureEntry> large_items;
    large_items.reserve(2000u);
    for (int64_t i = 1; i <= 2000; ++i) {
        CaptureEntry e;
        e.id = i;
        large_items.push_back(std::move(e));
    }
    sel.select_all(large_items);
    const size_t grown_buckets = sel.ids.bucket_count();
    CHECK(sel.count() == 2000u && grown_buckets >= 1024u);

    sel.clear();
    CHECK(sel.empty() && sel.ids.bucket_count() < grown_buckets && sel.ids.bucket_count() <= 64u);

    sel.select_all(large_items);
    CHECK(sel.ids.bucket_count() >= 1024u);
    sel.select_single(large_items, 0);
    CHECK(sel.count() == 1u && sel.contains(1) && sel.ids.bucket_count() <= 64u);

    sel.select_all(large_items);
    CHECK(sel.ids.bucket_count() >= 1024u);
    sel.reconcile(large_items, false);
    CHECK(sel.count() == 1u && sel.ids.bucket_count() <= 64u);
}

static void test_history_search() {
    using namespace capusy;
    const std::wstring hay = L"capusy_2026-11-26_23-40-10_001_1.jpg main.cpp - visual studio code code.exe jpeg 26 nov 2026 • 23:40 2026-11-26 23:40:10";
    CHECK(matches_history_query_lower(hay, L""));
    CHECK(matches_history_query_lower(hay, L"   "));
    CHECK(matches_history_query_lower(hay, L"visual studio"));
    CHECK(matches_history_query_lower(hay, L"code 2026-11"));
    CHECK(matches_history_query_lower(hay, L"23:40 jpeg"));
    CHECK(matches_history_query_lower(hay, L"nov 2026"));
    CHECK(!matches_history_query_lower(hay, L"code firefox"));
}

static void test_update_logic() {
    using namespace capusy;
    CHECK(is_newer_version("v0.2.0", "0.1.0"));
    CHECK(is_newer_version("1.0.0", "1.0.0-rc1"));
    CHECK(!is_newer_version("0.1.0", "0.1.0"));
    CHECK(!is_newer_version("0.0.9", "0.1.0"));
    CHECK(normalize_version_string(" v0.3.1 ") == "0.3.1");

    CHECK(should_auto_check_updates(true, 0, 1000));
    CHECK(!should_auto_check_updates(false, 0, 1000));
    CHECK(!should_auto_check_updates(true, 1000, 1000 + UPDATE_CHECK_INTERVAL_S - 1));
    CHECK(should_auto_check_updates(true, 1000, 1000 + UPDATE_CHECK_INTERVAL_S));

    CHECK(parse_tar_supports_7z("bsdtar 3.7.7 - libarchive 3.7.7 zlib/1.3.1 liblzma/5.4.5"));
    CHECK(!parse_tar_supports_7z("bsdtar 3.5.2 - libarchive 3.5.2 zlib/1.2.11"));

    const std::string good_sha = "sha256:ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef0123456789";
    CHECK(extract_sha256_digest(good_sha).size() == 64);
    CHECK(extract_sha256_digest("sha256:short").empty());

    const std::array<GithubAsset, 2> assets = {{
        {.name = "capusy.zip", .browser_download_url = "https://example.test/capusy.zip", .size = 100},
        {.name = "capusy.7z", .browser_download_url = "https://example.test/capusy.7z", .size = 80},
    }};
    const auto a7 = pick_release_asset(assets, true);
    CHECK(a7.has_value() && a7->name == "capusy.7z");
    const auto az = pick_release_asset(assets, false);
    CHECK(az.has_value() && az->name == "capusy.zip");
}

static void test_ui_primitives() {
    using namespace capusy::ui;
    AnimFloat a;
    a.snap(0.0f);
    a.set(1.0f, true);
    CHECK(a.active());
    for (int i = 0; i < 60; ++i) (void)a.step(0.016f, 22.0f);
    CHECK(!a.active());
    CHECK(a.value == 1.0f);

    const std::array<FlowItem, 3> items = {{{100, 30, false}, {100, 30, false}, {100, 30, true}}};
    std::array<FlowPlacement, 3> out{};
    const float h = flow_layout_into(items, 10.0f, 8.0f, 220.0f, out);
    CHECK(out[0].line == 0 && out[1].line == 0 && out[2].line == 1);
    CHECK(out[2].width == 220.0f);
    CHECK(h == 68.0f);

    FlipDirtyTracker tracker;
    const auto p0 = tracker.plan(false, {}, 800, 600);
    CHECK(p0.full);
    tracker.commit(false, p0);
    const auto p1 = tracker.plan(false, {}, 800, 600);
    CHECK(p1.full);
    tracker.commit(false, p1);
    const auto p2 = tracker.plan(false, {}, 800, 600);
    CHECK(p2.skip);
}

static void test_audio_capture_helpers() {
    using namespace capusy;

    // Sample decoding (PCM16, Float32, PCM24, PCM8)
    const int16_t s16 = 16384;
    CHECK(std::abs(decode_audio_sample(reinterpret_cast<const uint8_t*>(&s16), AudioSampleFormat::Pcm16) - 0.5f) < 0.001f);
    const float sf32 = -0.75f;
    CHECK(std::abs(decode_audio_sample(reinterpret_cast<const uint8_t*>(&sf32), AudioSampleFormat::Float32) + 0.75f) < 0.0001f);
    const uint8_t s8 = 128;
    CHECK(std::abs(decode_audio_sample(&s8, AudioSampleFormat::Pcm8)) < 0.001f);

    // Mono & 5.1 downmix to stereo
    const std::array<float, 1> mono = {0.4f};
    const StereoFrame dm1 = downmix_to_stereo(mono);
    CHECK(std::abs(dm1.l - 0.4f) < 0.0001f && std::abs(dm1.r - 0.4f) < 0.0001f);

    const std::array<float, 6> ch51 = {1.0f, 0.0f, 0.5f, 0.0f, 0.0f, 0.0f};
    const StereoFrame dm51 = downmix_to_stereo(ch51);
    CHECK(dm51.l > dm51.r && dm51.r > 0.1f);

    // Resampler pass-through at 48 kHz
    StereoResampler r48;
    r48.reset(48000, 48000);
    CHECK(r48.is_passthrough());
    StereoFloatFifo fifo48{256};
    const std::array<StereoFrame, 4> in4 = {{{0.1f, -0.1f}, {0.2f, -0.2f}, {0.3f, -0.3f}, {0.4f, -0.4f}}};
    r48.push_stereo(in4, fifo48);
    CHECK(fifo48.frames_available() == 4);
    std::array<float, 8> out4{};
    CHECK(fifo48.pop_frames(out4.data(), 4) == 4);
    CHECK(std::abs(out4[0] - 0.1f) < 0.0001f && std::abs(out4[7] + 0.4f) < 0.0001f);
    CHECK(fifo48.frames_available() == 0);

    // Direct interleaved float32 bulk push + non-finite sanitization
    const std::array<float, 6> raw_f32 = {
        0.25f, -0.5f,
        std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
        -0.75f, 0.5f,
    };
    fifo48.push_interleaved_stereo_f32(reinterpret_cast<const uint8_t*>(raw_f32.data()), 3);
    CHECK(fifo48.frames_available() == 3);
    std::array<float, 6> out6{};
    CHECK(fifo48.pop_frames(out6.data(), 3) == 3);
    CHECK(std::abs(out6[0] - 0.25f) < 0.0001f && std::abs(out6[1] + 0.5f) < 0.0001f);
    CHECK(out6[2] == 0.0f && out6[3] == 0.0f);
    CHECK(std::abs(out6[4] + 0.75f) < 0.0001f && std::abs(out6[5] - 0.5f) < 0.0001f);

    // FIFO maybe_compact shrinks cleanly via resize(rem) past 16384-float threshold
    StereoFloatFifo fifo_compact{12000};
    for (int i = 0; i < 10000; ++i) {
        fifo_compact.push_frame(static_cast<float>(i), -static_cast<float>(i));
    }
    std::vector<float> popped(9000u * 2u, 0.0f);
    CHECK(fifo_compact.pop_frames(popped.data(), 9000) == 9000);
    CHECK(fifo_compact.frames_available() == 1000);
    std::array<float, 4> tail2{};
    CHECK(fifo_compact.pop_frames(tail2.data(), 2) == 2);
    CHECK(std::abs(tail2[0] - 9000.0f) < 0.001f && std::abs(tail2[1] + 9000.0f) < 0.001f);
    CHECK(std::abs(tail2[2] - 9001.0f) < 0.001f && std::abs(tail2[3] + 9001.0f) < 0.001f);

    // Resampler 44.1 kHz -> 48 kHz preserves duration within 1 frame
    StereoResampler r44;
    r44.reset(44100, 48000);
    CHECK(!r44.is_passthrough());
    StereoFloatFifo fifo44{2048};
    std::vector<StereoFrame> chunk44(441, {.l = 0.5f, .r = -0.5f}); // 10 ms at 44.1 kHz
    for (int i = 0; i < 10; ++i) r44.push_stereo(chunk44, fifo44);   // 100 ms total -> ~4800 frames at 48 kHz
    CHECK(fifo44.frames_available() >= 4795 && fifo44.frames_available() <= 4805);

    // FIFO trim_excess keeps latency bounded
    fifo44.trim_excess(2000, 1000);
    CHECK(fifo44.frames_available() == 1000);

    // Mixing + soft-limiting prevents int16 overflow wrap
    const std::array<float, 4> a = {0.8f, -0.8f, 0.25f, 0.0f};
    const std::array<float, 4> b = {0.8f, -0.8f, 0.25f, -0.5f};
    std::array<int16_t, 4> mixed{};
    mix_stereo_to_pcm16(a, b, mixed);
    CHECK(mixed[0] > 28000 && mixed[0] <= 32767);
    CHECK(mixed[1] < -28000 && mixed[1] >= -32767);
    CHECK(std::abs(mixed[2] - 16384) <= 2);
    CHECK(std::abs(mixed[3] + 16384) <= 2);

    // Mono mix downmixes stereo L/R and applies soft-limiting
    const std::array<float, 4> ma = {0.5f, -0.5f, 0.9f, 0.9f};
    const std::array<float, 4> mb = {0.0f, 0.0f, 0.9f, 0.9f};
    std::array<int16_t, 2> mono_out{};
    mix_stereo_to_mono_pcm16(ma, mb, mono_out);
    CHECK(std::abs(mono_out[0]) <= 1);
    CHECK(mono_out[1] > 28000 && mono_out[1] <= 32767);

    // Device label resolution
    const std::vector<AudioDeviceInfo> devs = {
        {.id = "id-spk", .name = L"Speakers (Realtek)", .is_default = true},
        {.id = "id-hp", .name = L"Headphones (USB)", .is_default = false},
    };
    CHECK(resolve_audio_device_label("", devs, L"Default Output") == L"Default Output (Speakers (Realtek))");
    CHECK(resolve_audio_device_label("id-hp", devs, L"Default Output") == L"Headphones (USB)");
    CHECK(resolve_audio_device_label("missing-id", devs, L"Default Output") == L"Default Output (Speakers (Realtek))");
    CHECK(resolve_audio_device_label("", {}, L"Default Output") == L"No device found");
}

static void test_recording_logic() {
    using namespace capusy;

    CHECK(parse_record_format("mp4") == RecordFormat::Mp4);
    CHECK(parse_record_format("WMV") == RecordFormat::Wmv);
    CHECK(parse_record_format("gif") == RecordFormat::Gif);
    CHECK(parse_record_format("unknown") == RecordFormat::Mp4);
    CHECK(record_format_ext(RecordFormat::Mp4) == L".mp4");
    CHECK(record_format_ext(RecordFormat::Wmv) == L".wmv");
    CHECK(record_format_ext(RecordFormat::Gif) == L".gif");
    CHECK(record_format_supports_audio(RecordFormat::Mp4));
    CHECK(record_format_supports_audio(RecordFormat::Wmv));
    CHECK(!record_format_supports_audio(RecordFormat::Gif));

    CHECK(parse_video_codec("h264") == VideoCodec::H264);
    CHECK(parse_video_codec("hevc") == VideoCodec::Hevc);
    CHECK(parse_video_codec("H.265") == VideoCodec::Hevc);
    CHECK(parse_video_codec("av1") == VideoCodec::Av1);
    CHECK(parse_video_codec("AV01") == VideoCodec::Av1);
    CHECK(parse_video_codec("invalid") == VideoCodec::H264);
    CHECK(video_codec_key(VideoCodec::Av1) == "av1");
    CHECK(video_codec_label(VideoCodec::Av1) == L"AV1");
    CHECK(video_codec_short_label(VideoCodec::Av1) == L"AV1");

    CHECK(parse_h264_profile("baseline") == H264Profile::Baseline);
    CHECK(parse_h264_profile("main") == H264Profile::Main);
    CHECK(parse_h264_profile("high") == H264Profile::High);
    CHECK(parse_h264_profile("other") == H264Profile::High);

    CHECK(parse_rate_control("vbr") == RateControlMode::Vbr);
    CHECK(parse_rate_control("quality") == RateControlMode::Quality);
    CHECK(parse_rate_control("cbr") == RateControlMode::Cbr);
    CHECK(parse_rate_control("unknown") == RateControlMode::Vbr);

    CHECK(clamp_record_fps(1) == RECORD_FPS_MIN);
    CHECK(clamp_record_fps(24) == 24u);
    CHECK(clamp_record_fps(144) == 144u);
    CHECK(clamp_record_fps(500) == RECORD_FPS_MAX);
    CHECK(effective_record_fps(60, RecordFormat::Mp4) == 60u);
    CHECK(effective_record_fps(120, RecordFormat::Mp4) == 120u);
    CHECK(effective_record_fps(60, RecordFormat::Gif) == RECORD_GIF_FPS_MAX);
    CHECK(effective_record_fps(15, RecordFormat::Gif) == 15u);

    CHECK(parse_custom_fps_input(L"48", RecordFormat::Mp4) == 48u);
    CHECK(parse_custom_fps_input(L" 144 ", RecordFormat::Mp4) == 144u);
    CHECK(parse_custom_fps_input(L"999", RecordFormat::Mp4) == RECORD_FPS_MAX);
    CHECK(parse_custom_fps_input(L"1", RecordFormat::Mp4) == RECORD_FPS_MIN);
    CHECK(parse_custom_fps_input(L"60", RecordFormat::Gif) == RECORD_GIF_FPS_MAX);
    CHECK(!parse_custom_fps_input(L"", RecordFormat::Mp4).has_value());
    CHECK(!parse_custom_fps_input(L"60fps", RecordFormat::Mp4).has_value());

    CHECK(clamp_record_bitrate_mbps(0) == 1u);
    CHECK(clamp_record_bitrate_mbps(15) == 15u);
    CHECK(clamp_record_bitrate_mbps(99) == 50u);
    CHECK(clamp_record_quality(0) == 10u);
    CHECK(clamp_record_quality(85) == 85u);
    CHECK(clamp_record_quality(120) == 100u);
    CHECK(clamp_record_scale_pct(10) == 25u);
    CHECK(clamp_record_scale_pct(75) == 75u);
    CHECK(clamp_record_scale_pct(200) == 100u);
    CHECK(clamp_record_keyframe_s(0) == RECORD_KEYFRAME_AUTO);
    CHECK(clamp_record_keyframe_s(1) == 1u);
    CHECK(clamp_record_keyframe_s(5) == 5u);
    CHECK(clamp_record_keyframe_s(30) == 10u);

    CHECK(normalize_audio_bitrate_kbps(64) == 96u);
    CHECK(normalize_audio_bitrate_kbps(128) == 128u);
    CHECK(normalize_audio_bitrate_kbps(160) == 160u);
    CHECK(normalize_audio_bitrate_kbps(320) == 192u);
    CHECK(normalize_audio_sample_rate(44100) == 44100u);
    CHECK(normalize_audio_sample_rate(48000) == 48000u);
    CHECK(normalize_audio_channels(1) == 1u);
    CHECK(normalize_audio_channels(2) == 2u);
    CHECK(normalize_audio_channels(6) == 2u);
    CHECK(normalize_gif_colors(32) == 64u);
    CHECK(normalize_gif_colors(128) == 128u);
    CHECK(normalize_gif_colors(256) == 256u);

    // Scaling preserves even alignment & minimum 16x16
    const auto [w1, h1] = compute_scaled_video_dimensions(1920, 1080, 50, true);
    CHECK(w1 == 960u && h1 == 540u);
    const auto [w2, h2] = compute_scaled_video_dimensions(1921, 1081, 100, true);
    CHECK(w2 == 1920u && h2 == 1080u);
    const auto [w3, h3] = compute_scaled_video_dimensions(20, 20, 25, true);
    CHECK(w3 == 16u && h3 == 16u);
    const auto [w4, h4] = compute_scaled_video_dimensions(301, 201, 100, false);
    CHECK(w4 == 301u && h4 == 201u);

    // GIF frame delay centiseconds
    CHECK(gif_frame_delay_cs(10) == 10u);
    CHECK(gif_frame_delay_cs(20) == 5u);
    CHECK(gif_frame_delay_cs(30) == 3u);
    CHECK(gif_elapsed_delay_cs(-10) == 0u);
    CHECK(gif_elapsed_delay_cs(0) == 0u);
    CHECK(gif_elapsed_delay_cs(33) == 3u);
    CHECK(gif_elapsed_delay_cs(35) == 4u);
    CHECK(gif_elapsed_delay_cs(5000) == GIF_MAX_FRAME_DELAY_CS);

    // Exact rational frame timestamps and drift-free slot resolution
    CHECK(frame_index_to_100ns(0, 60) == 0);
    CHECK(frame_index_to_100ns(60, 60) == 10'000'000);
    CHECK(frame_index_to_100ns(144, 144) == 10'000'000);
    CHECK(frame_index_to_100ns(240, 240) == 10'000'000);
    CHECK(frame_index_to_ns(120, 120) == 1'000'000'000);
    CHECK(resolve_next_frame_slot(5, 83'333'333, 60) == 5u);
    CHECK(resolve_next_frame_slot(5, 100'000'000, 60) == 5u);  // <= 1 frame late keeps exact CFR slot
    CHECK(resolve_next_frame_slot(5, 101'000'000, 60) == 6u);  // > 1 frame late advances cleanly without 2-frame sawtooth
    CHECK(resolve_next_frame_slot(5, 130'000'000, 60) == 7u);  // multi-frame stall catches up for A/V sync

    // Jitter-safe WGC MinUpdateInterval throttling (only when integer skip factor k >= 2 above 2x Nyquist)
    CHECK(wgc_min_update_interval_100ns(0, 240) == 0);
    CHECK(wgc_min_update_interval_100ns(60, 0) == 0);   // unknown Hz stays unthrottled
    CHECK(wgc_min_update_interval_100ns(30, 60) == 0);  // 2x exact: never risk DWM drops
    CHECK(wgc_min_update_interval_100ns(30, 75) == 0);  // avoids dropping 75 Hz -> 37.5 Hz
    CHECK(wgc_min_update_interval_100ns(60, 120) == 0); // 2x exact: never risk DWM drops
    CHECK(wgc_min_update_interval_100ns(60, 144) == 0); // avoids dropping 144 Hz -> 72 Hz
    CHECK(wgc_min_update_interval_100ns(60, 165) == 0); // avoids dropping 165 Hz -> 82.5 Hz
    CHECK(wgc_min_update_interval_100ns(120, 240) == 0);
    CHECK(wgc_min_update_interval_100ns(144, 360) == 0);
    CHECK(wgc_min_update_interval_100ns(240, 480) == 0);
    // Clean integer skip factors with +/- 0.5 monitor-vblank jitter margin
    CHECK(wgc_min_update_interval_100ns(30, 120) == 125'000ll); // k=2 -> 12.50 ms midpoint (delivers 60 Hz)
    CHECK(wgc_min_update_interval_100ns(30, 144) == 104'166ll); // k=2 -> 10.42 ms midpoint (delivers 72 Hz)
    CHECK(wgc_min_update_interval_100ns(60, 240) == 62'500ll);  // k=2 -> 6.25 ms midpoint (delivers 120 Hz)
    CHECK(wgc_min_update_interval_100ns(30, 240) == 145'833ll); // k=4 -> 14.58 ms midpoint (delivers 60 Hz)
    CHECK(wgc_min_update_interval_100ns(60, 360) == 69'444ll);  // k=3 -> 6.94 ms midpoint (delivers 120 Hz)

    // Effective WGC delivery period after throttling
    CHECK(wgc_delivery_period_ns(60, 60) == 16'666'666ll);
    CHECK(wgc_delivery_period_ns(60, 144) == 6'944'444ll);
    CHECK(wgc_delivery_period_ns(60, 240) == 8'333'333ll); // 240 Hz throttled k=2 -> 120 Hz delivery

    // WgcPhaseGuard: initial mid-vblank centering, boundary escape, bounded toggle, and static/non-integer immunity
    {
        WgcPhaseGuard pg60;
        pg60.configure(60, 60);
        CHECK(pg60.initial_phase_delay_ns() == 8'333'333ll);
        CHECK(pg60.wake_offset_ns() == 0ll);

        // Centered ticks (age ~8.3 ms) never flip
        for (int i = 0; i < 20; ++i) {
            const int64_t arrive = static_cast<int64_t>(i + 1) * 16'666'667ll;
            CHECK(!pg60.observe(arrive + 8'333'333ll, arrive, true));
        }
        CHECK(pg60.wake_offset_ns() == 0ll);

        // Static screen (age >> 1 delivery period) never flips
        for (int i = 0; i < 10; ++i) {
            CHECK(!pg60.observe(1'000'000'000ll + (static_cast<int64_t>(i) * 16'666'667ll), 100'000'000ll, false));
        }
        CHECK(pg60.wake_offset_ns() == 0ll);

        // Active boundary jitter (alternating early hit at +0.2 ms and late miss at +16.8 ms) escapes on tick 4
        const int64_t base = 2'000'000'000ll;
        CHECK(!pg60.observe(base + 200'000ll, base, true));
        CHECK(!pg60.observe(base + 16'800'000ll, base, false));
        CHECK(!pg60.observe(base + 33'533'334ll, base + 33'333'334ll, true));
        CHECK(pg60.observe(base + 50'200'000ll, base + 33'333'334ll, false));
        CHECK(pg60.wake_offset_ns() == 8'333'333ll);

        // Cooldown suppresses immediate re-flip, then a second boundary encounter toggles back to 0 (bounded)
        for (int i = 0; i < 16; ++i) {
            const int64_t a = base + (static_cast<int64_t>(i + 4) * 16'666'667ll);
            CHECK(!pg60.observe(a + 100'000ll, a, true));
        }
        CHECK(pg60.wake_offset_ns() == 8'333'333ll);
        for (int i = 0; i < 3; ++i) {
            const int64_t a = base + (static_cast<int64_t>(i + 25) * 16'666'667ll);
            CHECK(!pg60.observe(a + 100'000ll, a, true));
        }
        CHECK(pg60.observe(base + (28ll * 16'666'667ll) + 100'000ll, base + (28ll * 16'666'667ll), true));
        CHECK(pg60.wake_offset_ns() == 0ll);

        // High-Hz integer divisor (120 Hz @ 60 FPS -> half monitor period = 4.17 ms, NOT 8.33 ms)
        WgcPhaseGuard pg120;
        pg120.configure(60, 120);
        CHECK(pg120.initial_phase_delay_ns() == 4'166'666ll);

        // Non-integer 144 Hz @ 60 FPS cycles phase every 5 frames and never triggers spurious flips
        WgcPhaseGuard pg144;
        pg144.configure(60, 144);
        constexpr int64_t p144 = 6'944'444ll;
        constexpr int64_t p60 = 16'666'667ll;
        for (int i = 1; i <= 120; ++i) {
            const int64_t wake = static_cast<int64_t>(i) * p60;
            const int64_t last_vblank = (wake / p144) * p144;
            CHECK(!pg144.observe(wake, last_vblank, true));
        }
        CHECK(pg144.wake_offset_ns() == 0ll);
    }

    // Dirty rect union, scaling projection, and GIF sub-rect crop selection
    std::optional<RectI> dirty_acc;
    union_rect_i(dirty_acc, RectI{.left = 50, .top = 50, .right = 50, .bottom = 100}); // empty ignored
    CHECK(!dirty_acc.has_value());
    union_rect_i(dirty_acc, RectI{.left = 20, .top = 30, .right = 80, .bottom = 90});
    union_rect_i(dirty_acc, RectI{.left = 60, .top = 10, .right = 120, .bottom = 50});
    CHECK(dirty_acc.has_value());
    CHECK(dirty_acc->left == 20 && dirty_acc->top == 10 && dirty_acc->right == 120 && dirty_acc->bottom == 90);

    const auto mapped_1to1 = map_dirty_rect_to_output(*dirty_acc, 1000, 500, 1000, 500);
    CHECK(mapped_1to1.has_value());
    CHECK(mapped_1to1->left == 20 && mapped_1to1->top == 10 && mapped_1to1->right == 120 && mapped_1to1->bottom == 90);

    const auto mapped_half = map_dirty_rect_to_output(*dirty_acc, 1000, 500, 500, 250);
    CHECK(mapped_half.has_value());
    // 20..120 -> 10..60 padded by 2 -> 8..62; 10..90 -> 5..45 padded by 2 -> 3..47
    CHECK(mapped_half->left == 8 && mapped_half->top == 3 && mapped_half->right == 62 && mapped_half->bottom == 47);

    // First frame and full_dirty always force full canvas
    const RectI c_first = select_gif_frame_crop_rect(true, false, mapped_1to1, 1000, 500);
    CHECK(c_first.left == 0 && c_first.top == 0 && c_first.right == 1000 && c_first.bottom == 500);
    const RectI c_full = select_gif_frame_crop_rect(false, true, mapped_1to1, 1000, 500);
    CHECK(c_full.left == 0 && c_full.top == 0 && c_full.right == 1000 && c_full.bottom == 500);
    // Small dirty rect is cropped for subsequent frames
    const RectI c_small = select_gif_frame_crop_rect(false, false, mapped_1to1, 1000, 500);
    CHECK(c_small.left == 20 && c_small.top == 10 && c_small.right == 120 && c_small.bottom == 90);
    // Large dirty rect (>= 85% area) falls back to full canvas
    const RectI c_large = select_gif_frame_crop_rect(false, false, RectI{.left = 0, .top = 0, .right = 950, .bottom = 480}, 1000, 500);
    CHECK(c_large.left == 0 && c_large.top == 0 && c_large.right == 1000 && c_large.bottom == 500);

    // GIF detection helper
    CHECK(is_gif_capture("GIF", "C:\\clip.mp4"));
    CHECK(is_gif_capture("", "C:\\clip.gif"));
    CHECK(!is_gif_capture("MP4", "C:\\clip.mp4"));

    // Spec summary formatting
    CHECK(format_recording_spec_summary(RecordFormat::Mp4, VideoCodec::H264, RateControlMode::Vbr, 30, 12, 80, 100, 256) == L"MP4 • H.264 • 30 FPS • 12M");
    CHECK(format_recording_spec_summary(RecordFormat::Mp4, VideoCodec::Hevc, RateControlMode::Quality, 60, 12, 85, 75, 256) == L"MP4 • HEVC • 60 FPS • Q85 • 75%");
    CHECK(format_recording_spec_summary(RecordFormat::Mp4, VideoCodec::Av1, RateControlMode::Vbr, 120, 16, 80, 100, 256) == L"MP4 • AV1 • 120 FPS • 16M");
    CHECK(format_recording_spec_summary(RecordFormat::Wmv, VideoCodec::H264, RateControlMode::Cbr, 24, 8, 80, 100, 256) == L"WMV • 24 FPS • 8M");
    CHECK(format_recording_spec_summary(RecordFormat::Gif, VideoCodec::H264, RateControlMode::Vbr, 60, 12, 80, 50, 128) == L"GIF • 30 FPS • 128c • 50%");

    // Full-screen / tray-only recording detection
    const RectI work{.left = 0, .top = 0, .right = 1920, .bottom = 1040};
    const RectI full_mon{.left = 0, .top = 0, .right = 1920, .bottom = 1080};
    const RectI mid_region{.left = 200, .top = 150, .right = 1200, .bottom = 750};
    const RectI bottom_region{.left = 200, .top = 300, .right = 1200, .bottom = 1030};
    const RectI top_region{.left = 200, .top = 10, .right = 1200, .bottom = 800};
    const RectI tall_region{.left = 100, .top = 20, .right = 1800, .bottom = 1010};
    CHECK(should_use_tray_recording_mode(full_mon, work, 40));
    CHECK(should_use_tray_recording_mode(work, work, 40));
    CHECK(!should_use_tray_recording_mode(mid_region, work, 40));
    CHECK(!should_use_tray_recording_mode(bottom_region, work, 40)); // fits above
    CHECK(!should_use_tray_recording_mode(top_region, work, 40));    // fits below
    CHECK(should_use_tray_recording_mode(tall_region, work, 40));    // neither fits

    // Effective MF quality mapping (full 0..100 range for large captures + small-region boost)
    const uint32_t q10_1080p = compute_effective_mf_quality(10, 1920, 1080);
    const uint32_t q50_1080p = compute_effective_mf_quality(50, 1920, 1080);
    const uint32_t q80_1080p = compute_effective_mf_quality(80, 1920, 1080);
    const uint32_t q100_1080p = compute_effective_mf_quality(100, 1920, 1080);
    CHECK(q10_1080p == 0u);
    CHECK(q50_1080p > q10_1080p && q80_1080p > q50_1080p);
    CHECK(q80_1080p >= 76u && q80_1080p <= 80u);
    CHECK(q100_1080p == 100u);

    const uint32_t q10_tiny = compute_effective_mf_quality(10, 200, 150);
    const uint32_t q100_tiny = compute_effective_mf_quality(100, 200, 150);
    CHECK(q10_tiny >= 40u && q10_tiny <= 44u);
    CHECK(q100_tiny == 100u);

    // GPU-independent target QP and real-time calibration solver
    CHECK(compute_target_encode_qp(10, 2560, 1440) == 44u);
    CHECK(compute_target_encode_qp(80, 2560, 1440) == 22u);
    CHECK(compute_target_encode_qp(100, 2560, 1440) == 16u);
    CHECK(compute_target_encode_qp(10, 200, 150) == 32u);
    CHECK(compute_target_encode_qp(100, 200, 150) == 16u);

    // AMD-like QP range (44..16)
    CHECK(solve_mf_quality_for_target_qp(44, 44, 16) == 0u);
    CHECK(solve_mf_quality_for_target_qp(30, 44, 16) == 50u);
    CHECK(solve_mf_quality_for_target_qp(16, 44, 16) == 100u);
    // Wider NVENC/QSV-like QP range (51..10): avoids crushing Q=10 down to QP 51
    const auto nv_q_for_44 = solve_mf_quality_for_target_qp(44, 51, 10);
    CHECK(nv_q_for_44.has_value() && *nv_q_for_44 >= 16u && *nv_q_for_44 <= 18u);
    // Rejects invalid / flat / non-H.264-scale QP ranges (e.g. AV1 qindex)
    CHECK(!solve_mf_quality_for_target_qp(30, 30, 30).has_value());
    CHECK(!solve_mf_quality_for_target_qp(30, 20, 40).has_value());
    CHECK(!solve_mf_quality_for_target_qp(30, 200, 40).has_value());

    // Resolution-, FPS-, and codec-aware quality bitrate hint
    const uint32_t br_1080p30_q10 = estimate_quality_hint_bitrate_bps(10, 1920, 1080, 30, VideoCodec::H264, RecordFormat::Mp4);
    const uint32_t br_1080p30_q50 = estimate_quality_hint_bitrate_bps(50, 1920, 1080, 30, VideoCodec::H264, RecordFormat::Mp4);
    const uint32_t br_1080p30_q80 = estimate_quality_hint_bitrate_bps(80, 1920, 1080, 30, VideoCodec::H264, RecordFormat::Mp4);
    const uint32_t br_1080p30_q100 = estimate_quality_hint_bitrate_bps(100, 1920, 1080, 30, VideoCodec::H264, RecordFormat::Mp4);
    CHECK(br_1080p30_q10 >= 750'000u && br_1080p30_q10 <= 850'000u);
    CHECK(br_1080p30_q50 > br_1080p30_q10);
    CHECK(br_1080p30_q80 >= 10'500'000u && br_1080p30_q80 <= 12'000'000u);
    CHECK(br_1080p30_q100 >= 23'000'000u && br_1080p30_q100 <= 25'000'000u);

    const uint32_t br_4k30_q50 = estimate_quality_hint_bitrate_bps(50, 3840, 2160, 30, VideoCodec::H264, RecordFormat::Mp4);
    const uint32_t br_720p30_q50 = estimate_quality_hint_bitrate_bps(50, 1280, 720, 30, VideoCodec::H264, RecordFormat::Mp4);
    const uint32_t br_tiny30_q10 = estimate_quality_hint_bitrate_bps(10, 160, 120, 30, VideoCodec::H264, RecordFormat::Mp4);
    CHECK(br_4k30_q50 > br_1080p30_q50 && br_1080p30_q50 > br_720p30_q50);
    CHECK(br_tiny30_q10 == 150'000u); // respects 150 kbps floor for tiny regions

    const uint32_t br_1080p60_q50 = estimate_quality_hint_bitrate_bps(50, 1920, 1080, 60, VideoCodec::H264, RecordFormat::Mp4);
    CHECK(br_1080p60_q50 > br_1080p30_q50);
    CHECK(br_1080p60_q50 < br_1080p30_q50 * 2u); // sub-linear FPS scaling

    const uint32_t br_hevc = estimate_quality_hint_bitrate_bps(50, 1920, 1080, 30, VideoCodec::Hevc, RecordFormat::Mp4);
    const uint32_t br_av1 = estimate_quality_hint_bitrate_bps(50, 1920, 1080, 30, VideoCodec::Av1, RecordFormat::Mp4);
    const uint32_t br_wmv = estimate_quality_hint_bitrate_bps(50, 1920, 1080, 30, VideoCodec::H264, RecordFormat::Wmv);
    CHECK(br_av1 < br_hevc && br_hevc < br_1080p30_q50 && br_1080p30_q50 < br_wmv);
}

static void test_color_logic() {
    using namespace capusy;

    const Rgb8 coral{.r = 255, .g = 92, .b = 92};
    CHECK(rgb_to_u32(coral) == 0xFF5C5Cu);
    CHECK(u32_to_rgb(0xFF5C5Cu) == coral);
    CHECK(format_hex_rgb(coral) == L"#FF5C5C");
    CHECK(format_rgb_label(coral) == L"RGB(255, 92, 92)");
    const Rgb8 dark_blue{0, 15, 160};
    const Rgb8 white{255, 255, 255};
    const Rgb8 yellow{255, 212, 59};
    const Rgb8 dark_ink{20, 18, 24};
    CHECK(format_hex_rgb(dark_blue) == L"#000FA0");
    CHECK(format_rgb_label(dark_blue) == L"RGB(0, 15, 160)");

    CHECK(is_light_rgb(white));
    CHECK(is_light_rgb(yellow));
    CHECK(!is_light_rgb(dark_ink));

    // HSV <-> RGB round-trips across primaries & neutral tones
    const std::array<Rgb8, 8> samples = {{
        {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0},
        {0, 255, 255}, {255, 0, 255}, {255, 255, 255}, {0, 0, 0},
    }};
    for (const Rgb8 s : samples) {
        const Hsv h = rgb_to_hsv(s);
        const Rgb8 back = hsv_to_rgb(h.h, h.s, h.v);
        CHECK(back == s);
    }
    const Rgb8 mid{.r = 77, .g = 171, .b = 247};
    const Hsv mh = rgb_to_hsv(mid);
    const Rgb8 mback = hsv_to_rgb(mh.h, mh.s, mh.v);
    CHECK(std::abs(static_cast<int>(mback.r) - static_cast<int>(mid.r)) <= 1);
    CHECK(std::abs(static_cast<int>(mback.g) - static_cast<int>(mid.g)) <= 1);
    CHECK(std::abs(static_cast<int>(mback.b) - static_cast<int>(mid.b)) <= 1);

    // BGRA pixel sampling + bounds checks
    const std::array<uint8_t, 16> bgra = {
        0x10, 0x20, 0x30, 0xFF,  0x40, 0x50, 0x60, 0xFF,
        0x70, 0x80, 0x90, 0xFF,  0xAA, 0xBB, 0xCC, 0xFF,
    };
    const Rgb8 exp00{0x30, 0x20, 0x10};
    const Rgb8 exp11{0xCC, 0xBB, 0xAA};
    CHECK(sample_bgra_pixel(bgra, 2, 2, 0, 0) == exp00);
    CHECK(sample_bgra_pixel(bgra, 2, 2, 1, 1) == exp11);
    CHECK(!sample_bgra_pixel(bgra, 2, 2, -1, 0).has_value());
    CHECK(!sample_bgra_pixel(bgra, 2, 2, 2, 0).has_value());
    CHECK(!sample_bgra_pixel(bgra, 2, 2, 0, 2).has_value());
}

static void test_sharex_import() {
    using namespace capusy;

    // 1. ISO-8601 / .NET round-trip DateTime parsing
    // 2019-04-06T19:24:02+01:00 == 2019-04-06T18:24:02Z == 1554575042
    CHECK(parse_sharex_datetime_unix("2019-04-06T19:24:02.3725698+01:00") == 1554575042ll);
    CHECK(parse_sharex_datetime_unix("2019-04-06T18:24:02Z") == 1554575042ll);
    CHECK(parse_sharex_datetime_unix("2019-04-06T13:24:02-05:00") == 1554575042ll);
    CHECK(parse_sharex_datetime_unix("2019-04-06T23:54:02+05:30") == 1554575042ll);
    CHECK(parse_sharex_datetime_unix("2024-02-29T00:00:00Z") == 1709164800ll); // leap day
    CHECK(parse_sharex_datetime_unix("2026-11-26T23:30:24.2328513+00:00") == 1795735824ll);
    CHECK(!parse_sharex_datetime_unix("2023-02-29T00:00:00Z").has_value()); // non-leap year
    CHECK(!parse_sharex_datetime_unix("not-a-date").has_value());
    CHECK(!parse_sharex_datetime_unix("").has_value());

    // 2. Media classification (ShareX records MP4 videos with Type="File")
    const auto png = classify_sharex_media("C:\\ShareX\\shot.PNG", "Image");
    CHECK(png.has_value() && png->kind == CaptureKind::Image && png->format.view() == "PNG");
    const auto jpg = classify_sharex_media("C:\\ShareX\\photo.jpg", "Image");
    CHECK(jpg.has_value() && jpg->kind == CaptureKind::Image && jpg->format.view() == "JPEG");
    const auto gif = classify_sharex_media("C:\\ShareX\\anim.gif", "Image");
    CHECK(gif.has_value() && gif->kind == CaptureKind::Image && gif->format.view() == "GIF");
    const auto mp4 = classify_sharex_media("C:\\ShareX\\clip.mp4", "File");
    CHECK(mp4.has_value() && mp4->kind == CaptureKind::Video && mp4->mode == CaptureMode::Recording && mp4->format.view() == "MP4");
    const auto webm = classify_sharex_media("C:\\ShareX\\rec.webm", "File");
    CHECK(webm.has_value() && webm->kind == CaptureKind::Video && webm->format.view() == "WEBM");
    CHECK(!classify_sharex_media("C:\\ShareX\\notes.txt", "Text").has_value());
    CHECK(!classify_sharex_media("C:\\ShareX\\archive.zip", "File").has_value());
    CHECK(!classify_sharex_media("", "URL").has_value());

    // 3. Legacy JSON normalization (UTF-8 BOM, unwrapped objects, trailing comma, already-wrapped array)
    CHECK(normalize_sharex_json_array("\xEF\xBB\xBF{\"FileName\":\"a.png\"},\r\n{\"FileName\":\"b.png\"},\r\n") ==
          "[{\"FileName\":\"a.png\"},\r\n{\"FileName\":\"b.png\"}]");
    CHECK(normalize_sharex_json_array("  [{\"FileName\":\"a.png\"}]  ") == "[{\"FileName\":\"a.png\"}]");
    CHECK(normalize_sharex_json_array("   ") == "[]");

    // In-place normalization must match and never reallocate when +2 bytes are reserved
    {
        std::string s = "\xEF\xBB\xBF{\"FileName\":\"a.png\"},\r\n{\"FileName\":\"b.png\"},\r\n";
        normalize_sharex_json_array_in_place(s);
        CHECK(s == "[{\"FileName\":\"a.png\"},\r\n{\"FileName\":\"b.png\"}]");
    }
    {
        // Large unwrapped buffer starting at byte 0 with +2 reserved capacity must normalize without reallocating
        constexpr std::string_view payload = "{\"FileName\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaa.png\"}";
        std::string s;
        s.reserve(payload.size() + 2u);
        s.assign(payload);
        const char* orig_ptr = s.data();
        normalize_sharex_json_array_in_place(s);
        CHECK(s == "[{\"FileName\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaa.png\"}]");
        CHECK(s.data() == orig_ptr);
    }
    {
        std::string s = " {\"FileName\":\"single_leading_space.png\"}";
        s.reserve(s.size() + 2u);
        const char* orig_ptr = s.data();
        normalize_sharex_json_array_in_place(s);
        CHECK(s == "[{\"FileName\":\"single_leading_space.png\"}]");
        CHECK(s.data() == orig_ptr);
    }
    {
        std::string s = "  [{\"FileName\":\"already_wrapped_array.png\"}]  ";
        const char* orig_ptr = s.data();
        normalize_sharex_json_array_in_place(s);
        CHECK(s == "[{\"FileName\":\"already_wrapped_array.png\"}]");
        CHECK(s.data() == orig_ptr);
    }
    {
        std::string s = "\xEF\xBB\xBF  ,,,  ";
        normalize_sharex_json_array_in_place(s);
        CHECK(s == "[]");
    }

    // 4. End-to-end SQLite History.db + legacy JSON import tests
    const fs::path base = fs::temp_directory_path() / L"capusy_test_sharex";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);

    const fs::path target_db = base / L"capusy_history.db";
    const fs::path sx_db_path = base / L"History.db";
    const fs::path sx_json_path = base / L"History-2024-10-W42.json";
    const fs::path bad_json_path = base / L"ApplicationConfig.json";
    const fs::path bad_db_path = base / L"NotShareX.db";
    const fs::path existing_img = base / L"existing_shot.png";

    {
        std::ofstream f(existing_img, std::ios::binary);
        f << "PNGDATA12345"; // 12 bytes
    }

    // Build a realistic ShareX History.db
    sqlite3* sx = nullptr;
    const auto sx_u8 = sx_db_path.u8string();
    const std::string sx_utf8{reinterpret_cast<const char*>(sx_u8.data()), sx_u8.size()};
    CHECK(sqlite3_open(sx_utf8.c_str(), &sx) == SQLITE_OK);
    const auto existing_u8 = existing_img.u8string();
    const std::string existing_utf8{reinterpret_cast<const char*>(existing_u8.data()), existing_u8.size()};
    const std::string setup_sql =
        "CREATE TABLE History ("
        "Id INTEGER PRIMARY KEY AUTOINCREMENT, FileName TEXT, FilePath TEXT, DateTime TEXT, "
        "Type TEXT, Host TEXT, URL TEXT, ThumbnailURL TEXT, DeletionURL TEXT, ShortenedURL TEXT, Tags TEXT);"
        "INSERT INTO History(FileName, FilePath, DateTime, Type, Host, Tags) VALUES("
        "'existing_shot.png', '" + existing_utf8 + "', '2024-09-27T19:44:18.0840469+01:00', 'Image', '', "
        "'{\"WindowTitle\":\"Roblox\",\"ProcessName\":\"RobloxPlayerBeta\",\"Favorite\":null,\"Tag\":\"game\"}');"
        "INSERT INTO History(FileName, FilePath, DateTime, Type, Host, Tags) VALUES("
        "'clip.mp4', 'C:\\ShareX\\2021-06\\clip.mp4', '2021-06-03T10:47:59.4971679+01:00', 'File', '', NULL);"
        "INSERT INTO History(FileName, FilePath, DateTime, Type, Host, Tags) VALUES("
        "'paste.txt', 'C:\\ShareX\\paste.txt', '2024-01-01T00:00:00Z', 'Text', '', '{}');"
        "INSERT INTO History(FileName, FilePath, DateTime, Type, Host, Tags) VALUES("
        "'', '', '2024-01-02T00:00:00Z', 'URL', 'tinyurl', NULL);";
    CHECK(sqlite3_exec(sx, setup_sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(sx);

    CHECK(detect_sharex_history_format(sx_db_path) == ShareXHistoryFormat::Sqlite);

    HistoryStore store;
    std::string err;
    CHECK(store.open(target_db, &err));

    // Pre-insert a capusy-native entry for clip.mp4 to verify existing metadata is preserved on import
    CaptureEntry pre{
        .path = "C:\\ShareX\\2021-06\\clip.mp4",
        .kind = CaptureKind::Video,
        .mode = CaptureMode::Recording,
        .created_at = 9999,
        .width = 1920,
        .height = 1080,
        .size_bytes = 42000,
        .duration_ms = 7500,
        .window_title = "Existing Native Title",
        .process_name = "obs64.exe",
        .format = "MP4",
    };
    CHECK(store.insert(pre, &err));

    ShareXImportResult r1{};
    CHECK(import_sharex_history(sx_db_path, store, {.only_existing_files = false}, r1, &err));
    CHECK(r1.format == ShareXHistoryFormat::Sqlite);
    CHECK(r1.total_seen == 4);
    CHECK(r1.imported == 1 && r1.imported_images == 1 && r1.imported_videos == 0);
    CHECK(r1.duplicates_skipped == 1);
    CHECK(r1.non_media_skipped == 2);
    CHECK(r1.missing_skipped == 0);

    const auto rows1 = store.list_recent(20);
    CHECK(rows1.has_value() && rows1->size() == 2);
    CHECK((*rows1)[0].path == existing_utf8);
    CHECK((*rows1)[0].window_title == "Roblox");
    CHECK((*rows1)[0].process_name == "RobloxPlayerBeta");
    CHECK((*rows1)[0].format == "PNG");
    CHECK((*rows1)[0].created_at == 1727462658ll);
    // Pre-existing native entry must remain untouched
    CHECK((*rows1)[1].path == "C:\\ShareX\\2021-06\\clip.mp4");
    CHECK((*rows1)[1].width == 1920 && (*rows1)[1].window_title == "Existing Native Title");

    // Legacy ShareX JSON format (unwrapped comma-separated objects, UTF-8 BOM, Unicode emoji, trailing comma)
    {
        std::ofstream jf(sx_json_path, std::ios::binary);
        jf << "\xEF\xBB\xBF"
           << "{\r\n"
           << "  \"FileName\": \"existing_shot.png\",\r\n"
           << "  \"FilePath\": \"C:\\\\ShareX\\\\2024-09\\\\missing_shot.jpg\",\r\n"
           << "  \"DateTime\": \"2024-09-28T03:40:44.641986+01:00\",\r\n"
           << "  \"Type\": \"Image\",\r\n"
           << "  \"Host\": \"\",\r\n"
           << "  \"Tags\": {\r\n"
           << "    \"WindowTitle\": \"🦄 (ponycule) - Discord\",\r\n"
           << "    \"ProcessName\": \"Discord\"\r\n"
           << "  }\r\n"
           << "},\r\n"
           << "{\r\n"
           << "  \"FileName\": \"rec.mp4\",\r\n"
           << "  \"FilePath\": \"C:\\\\ShareX\\\\2024-10\\\\rec.mp4\",\r\n"
           << "  \"DateTime\": \"2024-10-14T00:37:42.3896453+01:00\",\r\n"
           << "  \"Type\": \"File\",\r\n"
           << "  \"Host\": \"\"\r\n"
           << "},\r\n";
    }
    CHECK(detect_sharex_history_format(sx_json_path) == ShareXHistoryFormat::Json);

    ShareXImportResult r2{};
    CHECK(import_sharex_history(sx_json_path, store, {.only_existing_files = false}, r2, &err));
    CHECK(r2.format == ShareXHistoryFormat::Json);
    CHECK(r2.imported == 2 && r2.imported_images == 1 && r2.imported_videos == 1);
    CHECK(r2.duplicates_skipped == 0);

    const auto rows2 = store.list_recent(20);
    CHECK(rows2.has_value() && rows2->size() == 4);
    CHECK((*rows2)[0].path == "C:\\ShareX\\2024-10\\rec.mp4" && (*rows2)[0].kind == CaptureKind::Video && (*rows2)[0].format == "MP4");
    CHECK((*rows2)[1].path == "C:\\ShareX\\2024-09\\missing_shot.jpg" && (*rows2)[1].format == "JPEG" && (*rows2)[1].process_name == "Discord");
    CHECK((*rows2)[1].window_title == "🦄 (ponycule) - Discord");

    // Verify `only_existing_files = true` skips missing files and records size_bytes
    store.close();
    fs::remove(target_db, ec);
    fs::remove(target_db.wstring() + L"-wal", ec);
    fs::remove(target_db.wstring() + L"-shm", ec);
    CHECK(store.open(target_db, &err));

    ShareXImportResult r3{};
    CHECK(import_sharex_history(sx_db_path, store, {.only_existing_files = true}, r3, &err));
    CHECK(r3.imported == 1 && r3.missing_skipped == 1 && r3.non_media_skipped == 2);
    const auto rows3 = store.list_recent(10);
    CHECK(rows3.has_value() && rows3->size() == 1 && (*rows3)[0].size_bytes == 12u);

    // Non-history JSON config file must fail gracefully
    {
        std::ofstream bf(bad_json_path, std::ios::binary);
        bf << "{\"DefaultTaskSettings\": {\"CaptureSettings\": {}}}";
    }
    ShareXImportResult r_bad_json{};
    err.clear();
    CHECK(!import_sharex_history(bad_json_path, store, {}, r_bad_json, &err));
    CHECK(!err.empty());

    // Streaming ShareX JSON: standard JSON array format, nested braces/quotes inside strings,
    // ASCII whitespace trimming, empty array, malformed JSON, cancellation, and > 64 KiB refill boundary.
    {
        const fs::path arr_json = base / L"array_history.json";
        {
            std::ofstream jf(arr_json, std::ios::binary);
            jf << "  [ {\r\n"
               << "    \"FileName\": \"brace.png\",\r\n"
               << "    \"FilePath\": \"  C:\\\\ShareX\\\\2025-01\\\\brace.png  \",\r\n"
               << "    \"DateTime\": \"2025-01-15T12:00:00Z\",\r\n"
               << "    \"Type\": \"Image\",\r\n"
               << "    \"Tags\": {\r\n"
               << "      \"WindowTitle\": \"  fn() { return \\\"ok\\\\\\\"; }  \",\r\n"
               << "      \"ProcessName\": \"  Editor.exe  \"\r\n"
               << "    }\r\n"
               << "  } ]  ";
        }
        ShareXImportResult ra{};
        CHECK(import_sharex_history(arr_json, store, {.only_existing_files = false}, ra, &err));
        CHECK(ra.format == ShareXHistoryFormat::Json);
        CHECK(ra.imported == 1 && ra.imported_images == 1);
        const auto rows_a = store.list_recent(10);
        CHECK(rows_a.has_value() && !rows_a->empty());
        CHECK((*rows_a)[0].path == "C:\\ShareX\\2025-01\\brace.png");
        CHECK((*rows_a)[0].window_title == "fn() { return \"ok\\\"; }");
        CHECK((*rows_a)[0].process_name == "Editor.exe");

        // Empty JSON array -> valid empty import
        const fs::path empty_arr_json = base / L"empty_arr.json";
        {
            std::ofstream jf(empty_arr_json, std::ios::binary);
            jf << "\xEF\xBB\xBF  [  ] ";
        }
        ShareXImportResult re{};
        CHECK(import_sharex_history(empty_arr_json, store, {.only_existing_files = false}, re, &err));
        CHECK(re.imported == 0 && re.total_seen == 0);

        // Truncated JSON array -> must fail gracefully
        const fs::path trunc_json = base / L"trunc.json";
        {
            std::ofstream jf(trunc_json, std::ios::binary);
            jf << "[{\"FilePath\":\"C:\\\\a.png\",\"Type\":\"Image\"}";
        }
        ShareXImportResult rt{};
        err.clear();
        CHECK(!import_sharex_history(trunc_json, store, {.only_existing_files = false}, rt, &err));
        CHECK(!err.empty());

        // Large streaming file (> 128 KiB, > 64 KiB reader refill boundary)
        const fs::path big_json = base / L"big_stream.json";
        constexpr int BIG_COUNT = 800;
        {
            std::ofstream jf(big_json, std::ios::binary);
            jf << "\xEF\xBB\xBF";
            for (int i = 0; i < BIG_COUNT; ++i) {
                jf << "{\"FileName\":\"shot_" << i << ".png\","
                   << "\"FilePath\":\"C:\\\\ShareX\\\\stream\\\\shot_" << i << ".png\","
                   << "\"DateTime\":\"2025-02-01T00:00:00Z\","
                   << "\"Type\":\"Image\","
                   << "\"Tags\":{\"WindowTitle\":\"Title {#" << i << "} \\\"test\\\"\",\"ProcessName\":\"App.exe\"}},\r\n";
            }
        }
        ShareXImportResult rbig{};
        uint64_t progress_calls = 0;
        uint64_t last_done = 0;
        CHECK(import_sharex_history(
            big_json, store, {.only_existing_files = false}, rbig, &err,
            [&](uint64_t done, uint64_t total) {
                CHECK(total == 0u);
                ++progress_calls;
                last_done = done;
            }));
        CHECK(rbig.imported == static_cast<uint64_t>(BIG_COUNT));
        CHECK(progress_calls >= 3u && last_done == static_cast<uint64_t>(BIG_COUNT));

        // Cancellation via stop_source stops streaming cleanly
        std::stop_source ss;
        ss.request_stop();
        ShareXImportResult rcancel{};
        CHECK(import_sharex_history(big_json, store, {.only_existing_files = false}, rcancel, &err, {}, ss.get_token()));
        CHECK(rcancel.cancelled && rcancel.imported == 0u);
    }

    // Non-ShareX SQLite database must fail gracefully
    {
        sqlite3* bdb = nullptr;
        const auto bu8 = bad_db_path.u8string();
        const std::string butf8{reinterpret_cast<const char*>(bu8.data()), bu8.size()};
        CHECK(sqlite3_open(butf8.c_str(), &bdb) == SQLITE_OK);
        CHECK(sqlite3_exec(bdb, "CREATE TABLE Other(id INTEGER);", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(bdb);
    }
    ShareXImportResult r_bad_db{};
    err.clear();
    CHECK(!import_sharex_history(bad_db_path, store, {}, r_bad_db, &err));
    CHECK(!err.empty());

    // Summary formatting
    const std::wstring summary = format_sharex_import_summary(r1, L"History.db");
    CHECK(summary.find(L"Imported 1 capture (1 image, 0 videos) from History.db") != std::wstring::npos);
    CHECK(summary.find(L"1 already in history") != std::wstring::npos);
    CHECK(summary.find(L"2 non-media") != std::wstring::npos);

    store.close();
    fs::remove_all(base, ec);
}

static void test_history_paging_and_search() {
    using namespace capusy;
    const fs::path tmp = fs::temp_directory_path() / L"capusy_test_paging.db";
    std::error_code ec;
    fs::remove(tmp, ec);
    fs::remove(tmp.wstring() + L"-wal", ec);
    fs::remove(tmp.wstring() + L"-shm", ec);

    HistoryStore store;
    std::string err;
    CHECK(store.open(tmp, &err));

    // Insert 600 entries (tests chunking past the 500-parameter SQLite IN() batch boundary)
    std::vector<CaptureEntry> batch;
    batch.reserve(600);
    for (int i = 0; i < 600; ++i) {
        const bool is_vid = (i % 5 == 0);
        CaptureEntry e;
        e.path = "C:\\Captures\\2024-09\\item_" + std::to_string(i) + (is_vid ? ".mp4" : ".png");
        e.kind = is_vid ? CaptureKind::Video : CaptureKind::Image;
        e.mode = is_vid ? CaptureMode::Recording : ((i % 2 == 0) ? CaptureMode::Full : CaptureMode::Region);
        // Deliberate timestamp ties on pairs (i / 2) to verify id DESC tie-breaking
        e.created_at = 1727460000ll + static_cast<int64_t>(i / 2);
        e.size_bytes = static_cast<uint64_t>(1000 + i);
        e.window_title = (i == 42) ? "🦄 Ponycule - Discord" : ("Window " + std::to_string(i));
        e.process_name = (i % 3 == 0) ? "firefox" : "Code.exe";
        e.format = is_vid ? "MP4" : "PNG";
        batch.push_back(std::move(e));
    }
    BatchInsertResult br{};
    CHECK(store.insert_many_ignore(batch, &br, &err));
    CHECK(br.inserted == 600 && br.inserted_videos == 120 && br.inserted_images == 480);

    // Count queries
    CHECK(store.count() == 600u);
    CHECK(store.count(CaptureKind::Image) == 480u);
    CHECK(store.count(CaptureKind::Video) == 120u);

    // Paging: newest first (item_599 is index 0, item_0 is index 599)
    const auto p0 = store.list_page(10, 0);
    CHECK(p0.has_value() && p0->size() == 10);
    CHECK((*p0)[0].path == "C:\\Captures\\2024-09\\item_599.png");
    CHECK((*p0)[9].path == "C:\\Captures\\2024-09\\item_590.mp4");

    const auto p_last = store.list_page(10, 595);
    CHECK(p_last.has_value() && p_last->size() == 5);
    CHECK((*p_last)[4].path == "C:\\Captures\\2024-09\\item_0.mp4");

    const auto vids_p1 = store.list_page(5, 5, CaptureKind::Video);
    CHECK(vids_p1.has_value() && vids_p1->size() == 5);
    // Videos are 595, 590, 585, 580, 575 (page 0), then 570, 565, 560, 555, 550 (page 1)
    CHECK((*vids_p1)[0].path == "C:\\Captures\\2024-09\\item_570.mp4");

    // find_row_index with timestamp ties & kind filters
    CHECK(store.find_row_index((*p0)[0].id) == 0);
    CHECK(store.find_row_index((*p0)[1].id) == 1);
    CHECK(store.find_row_index((*p_last)[4].id) == 599);
    CHECK(store.find_row_index((*vids_p1)[0].id, CaptureKind::Video) == 5);
    CHECK(!store.find_row_index((*vids_p1)[0].id, CaptureKind::Image).has_value());

    // list_ids_range + get_by_ids (> 500 chunk boundary) + summarize_ids
    const auto all_ids = store.list_ids_range(600, 0);
    CHECK(all_ids.has_value() && all_ids->size() == 600);
    const auto sum = store.summarize_ids(*all_ids);
    CHECK(sum.has_value() && sum->count == 600u && sum->image_count == 480u && sum->video_count == 120u);
    // Sum of (1000 + i) for i = 0..599 == 600*1000 + 599*600/2 == 779700
    CHECK(sum->total_bytes == 779700u);

    const std::array<int64_t, 3> custom_order = {(*all_ids)[599], (*all_ids)[0], (*all_ids)[123]};
    const auto by_ids = store.get_by_ids(custom_order);
    CHECK(by_ids.has_value() && by_ids->size() == 3);
    CHECK((*by_ids)[0].id == (*all_ids)[599] && (*by_ids)[1].id == (*all_ids)[0] && (*by_ids)[2].id == (*all_ids)[123]);

    const auto by_ids_ord = store.get_by_ids_ordered(custom_order);
    CHECK(by_ids_ord.has_value() && by_ids_ord->size() == 3);
    CHECK((*by_ids_ord)[0].id == (*all_ids)[0] && (*by_ids_ord)[1].id == (*all_ids)[123] && (*by_ids_ord)[2].id == (*all_ids)[599]);

    // SQLite multi-token AND search (ASCII + Unicode + mode + date)
    const auto s_emoji = store.search_ids("🦄 discord firefox");
    CHECK(s_emoji.has_value() && s_emoji->size() == 1);
    const auto s_emoji_rows = store.get_by_ids(*s_emoji);
    CHECK(s_emoji_rows.has_value() && s_emoji_rows->size() == 1 && (*s_emoji_rows)[0].path == "C:\\Captures\\2024-09\\item_42.png");

    const auto s_mode = store.search_ids("recording mp4 firefox");
    // i divisible by 5 (video/recording) AND divisible by 3 (firefox) => multiples of 15 in 0..599 => 40 items
    CHECK(s_mode.has_value() && s_mode->size() == 40);

    const auto s_date = store.search_ids("2024-09 item_599");
    CHECK(s_date.has_value() && s_date->size() == 1);

    const auto s_kind = store.search_ids("firefox", CaptureKind::Video);
    CHECK(s_kind.has_value() && s_kind->size() == 40);

    // filter_existing_ids
    CHECK(store.remove((*all_ids)[0]));
    const auto kept = store.filter_existing_ids(*all_ids, CaptureKind::Image);
    CHECK(kept.has_value() && kept->size() == 479u && !kept->contains((*all_ids)[0]));

    store.close();
    fs::remove(tmp, ec);
    fs::remove(tmp.wstring() + L"-wal", ec);
    fs::remove(tmp.wstring() + L"-shm", ec);
}

static void test_hover_tooltip_warm_reshow() {
    using namespace usylibpp::ui;
    struct TestRect {
        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
    };
    HoverTooltipBase<TestRect> tip;
    const TestRect r_a{.left = 10.0f, .top = 0.0f, .right = 60.0f, .bottom = 28.0f};
    const TestRect r_b{.left = 70.0f, .top = 0.0f, .right = 120.0f, .bottom = 28.0f};
    const TestRect r_c{.left = 130.0f, .top = 0.0f, .right = 180.0f, .bottom = 28.0f};

    // Cold hover waits for delay even if moving rapidly between items before tooltip appears
    CHECK(tip.on_hover_changed_state(&r_a, true, true, 100) == TooltipHoverAction::StartTimer);
    CHECK(tip.on_hover_changed_state(&r_b, true, true, 200) == TooltipHoverAction::StartTimer);
    CHECK(!tip.shown);

    // Once timer fires, tooltip is shown & warm
    CHECK(tip.on_timer_state(true, L"B", L"", true, 580));
    CHECK(tip.shown && tip.title == L"B" && tip.revision == 1u);
    while (tip.step(0.016f)) {}
    CHECK(tip.alpha.value == 1.0f);

    // Direct move to another tooltip item shows immediately with no alpha reset
    CHECK(tip.on_hover_changed_state(&r_c, true, true, 1800) == TooltipHoverAction::ShowNow);
    CHECK(tip.show_now(true, L"C", L"Detail", true, 1800));
    CHECK(tip.shown && tip.title == L"C" && tip.subtitle == L"Detail" && tip.revision == 2u);
    CHECK(tip.alpha.value == 1.0f);

    // Crossing an empty gap within WARM_WINDOW_MS still shows immediately
    CHECK(tip.on_hover_changed_state(nullptr, false, true, 2000) == TooltipHoverAction::None);
    CHECK(!tip.shown && tip.is_warm(2100));
    CHECK(tip.on_hover_changed_state(&r_a, true, true, 2100) == TooltipHoverAction::ShowNow);
    CHECK(tip.show_now(true, L"A", L"", true, 2100));
    CHECK(tip.shown && tip.title == L"A" && tip.anchor.left == r_a.left);

    // Waiting past WARM_WINDOW_MS returns to cold delay
    CHECK(tip.on_hover_changed_state(nullptr, false, true, 3000) == TooltipHoverAction::None);
    CHECK(tip.on_hover_changed_state(&r_b, true, true, 3000 + HoverTooltipBase<TestRect>::WARM_WINDOW_MS + 1) ==
          TooltipHoverAction::StartTimer);

    // Explicit clear_state resets warm window immediately
    CHECK(tip.on_timer_state(true, L"B", L"", true, 4000));
    tip.clear_state(false);
    CHECK(!tip.is_warm(4001));
    CHECK(tip.on_hover_changed_state(&r_c, true, true, 4001) == TooltipHoverAction::StartTimer);
}

static void test_cli_parsing() {
    using namespace capusy;
    {
        const auto opts = parse_cli_args({});
        CHECK(!opts.show_help && !opts.show_version && opts.error.empty());
        CHECK(opts.action == CliAction::None);
    }
    for (const std::wstring_view flag : {std::wstring_view{L"-h"}, std::wstring_view{L"--help"}, std::wstring_view{L"/?"}}) {
        const std::array<std::wstring_view, 1> args{flag};
        const auto opts = parse_cli_args(args);
        CHECK(opts.show_help && opts.error.empty());
    }
    for (const std::wstring_view flag : {std::wstring_view{L"-v"}, std::wstring_view{L"--version"}}) {
        const std::array<std::wstring_view, 1> args{flag};
        const auto opts = parse_cli_args(args);
        CHECK(opts.show_version && opts.error.empty());
    }
    {
        const std::array<std::wstring_view, 1> a1{L"--full"};
        CHECK(parse_cli_args(a1).action == CliAction::FullScreenshot);
        const std::array<std::wstring_view, 1> a2{L"--region"};
        CHECK(parse_cli_args(a2).action == CliAction::RegionScreenshot);
        const std::array<std::wstring_view, 1> a3{L"--record-full"};
        CHECK(parse_cli_args(a3).action == CliAction::FullRecord);
        const std::array<std::wstring_view, 1> a4{L"--record"};
        CHECK(parse_cli_args(a4).action == CliAction::RegionRecord);
        const std::array<std::wstring_view, 1> a5{L"--stop-recording"};
        CHECK(parse_cli_args(a5).action == CliAction::StopRecording);
        CHECK(cli_action_requires_existing_instance(CliAction::StopRecording));
        const std::array<std::wstring_view, 1> a6{L"--cancel-recording"};
        CHECK(parse_cli_args(a6).action == CliAction::CancelRecording);
        CHECK(cli_action_requires_existing_instance(CliAction::CancelRecording));
        const std::array<std::wstring_view, 1> a7{L"--color-picker"};
        CHECK(parse_cli_args(a7).action == CliAction::ColorPicker);
        const std::array<std::wstring_view, 1> a8{L"--history"};
        CHECK(parse_cli_args(a8).action == CliAction::OpenHistory);
        const std::array<std::wstring_view, 1> a9{L"--open-folder"};
        CHECK(parse_cli_args(a9).action == CliAction::OpenFolder);
        const std::array<std::wstring_view, 1> a10{L"--quit"};
        CHECK(parse_cli_args(a10).action == CliAction::Quit);
        CHECK(cli_action_requires_existing_instance(CliAction::Quit));
        CHECK(!cli_action_requires_existing_instance(CliAction::RegionScreenshot));
    }
    {
        const std::array<std::wstring_view, 1> a1{L"--settings"};
        const auto o1 = parse_cli_args(a1);
        CHECK(o1.action == CliAction::OpenSettings && o1.settings_tab == 0 && o1.error.empty());

        const std::array<std::wstring_view, 2> a2{L"--settings", L"Recording"};
        const auto o2 = parse_cli_args(a2);
        CHECK(o2.action == CliAction::OpenSettings && o2.settings_tab == 2 && o2.error.empty());

        const std::array<std::wstring_view, 2> a3{L"--settings-tab", L"hotkeys"};
        const auto o3 = parse_cli_args(a3);
        CHECK(o3.action == CliAction::OpenSettings && o3.settings_tab == 1 && o3.error.empty());

        const std::array<std::wstring_view, 1> a4{L"--open-about"};
        const auto o4 = parse_cli_args(a4);
        CHECK(o4.action == CliAction::OpenSettings && o4.settings_tab == 3 && o4.error.empty());

        const std::array<std::wstring_view, 2> bad_tab{L"--settings", L"bogus"};
        CHECK(!parse_cli_args(bad_tab).error.empty());

        const std::array<std::wstring_view, 1> missing_tab{L"--settings-tab"};
        CHECK(!parse_cli_args(missing_tab).error.empty());
    }
    {
        const std::array<std::wstring_view, 3> a{L"--cleanup-update", L"C:\\upd", L"--open-about"};
        const auto o = parse_cli_args(a);
        CHECK(o.error.empty() && o.cleanup_update_dir == L"C:\\upd" && o.action == CliAction::OpenSettings && o.settings_tab == 3);
    }
    {
        const std::array<std::wstring_view, 1> bad{L"--unknown-flag"};
        CHECK(!parse_cli_args(bad).error.empty());
    }
    const std::wstring help = format_cli_help(L"0.1.7");
    CHECK(help.contains(L"capusy v0.1.7"));
    CHECK(help.contains(L"--region"));
    CHECK(help.contains(L"--record-full"));
    CHECK(format_cli_version(L"0.1.7") == L"capusy v0.1.7\n");
}

static void test_capture_pipeline_state() {
    using namespace capusy;
    // 1. Concurrent encode -> disk handoff with PNG retained in memory
    {
        CapturePipelineState st;
        st.path = L"C:\\captures\\shot.png";
        st.has_png_format = true;
        CHECK(!st.is_encoded());
        CHECK(!st.is_saved());
        CHECK(st.wait_encoded(0u).empty());
        CHECK(!st.wait_saved(0u));

        std::jthread worker([&] {
            st.publish_encoded({0x89, 0x50, 0x4E, 0x47}, true);
            st.publish_saved(true);
        });
        const auto bytes = st.wait_encoded(2000u);
        CHECK(bytes.size() == 4u && bytes[0] == 0x89 && bytes[1] == 0x50);
        CHECK(st.wait_saved(2000u));
        CHECK(st.is_encoded() && st.is_saved() && st.is_saved_ok());
        // PNG bytes remain available after disk save for immediate clipboard pastes
        const auto retained = st.acquire_encoded(0u);
        CHECK(retained && retained->size() == 4u && (*retained)[0] == 0x89);
        CHECK(st.wait_encoded(0u).size() == 4u);
        // Idle trim drops the in-memory PNG bytes once backed by disk, while existing handles stay valid
        CHECK(st.trim_encoded_if_saved());
        CHECK(!st.acquire_encoded(0u));
        CHECK(st.wait_encoded(0u).empty());
        CHECK(retained->size() == 4u && (*retained)[0] == 0x89);
    }
    // 2. Non-PNG format releases encoded buffer once saved to disk
    {
        CapturePipelineState st;
        st.path = L"C:\\captures\\shot.jpg";
        st.has_png_format = false;
        st.publish_encoded({0xFF, 0xD8, 0xFF}, true);
        CHECK(st.wait_encoded(0u).size() == 3u);
        CHECK(!st.is_saved_ok());
        CHECK(!st.trim_encoded_if_saved());
        st.publish_saved(true);
        CHECK(st.wait_saved(0u));
        CHECK(st.is_saved_ok());
        CHECK(st.wait_encoded(0u).empty());
    }
    // 3. Save failure preserves PNG bytes (cannot lazily re-read from disk)
    {
        CapturePipelineState st;
        st.path = L"C:\\captures\\failed.png";
        st.has_png_format = true;
        st.publish_encoded({0x89, 0x50, 0x4E, 0x47}, true);
        st.publish_saved(false);
        CHECK(st.is_saved() && !st.is_saved_ok());
        CHECK(!st.trim_encoded_if_saved());
        const auto kept = st.acquire_encoded(0u);
        CHECK(kept && kept->size() == 4u);
    }
    // 4. Encode failure automatically unblocks disk wait as failed
    {
        CapturePipelineState st;
        st.has_png_format = true;
        st.publish_encoded({}, false);
        CHECK(st.is_encoded() && st.is_saved() && !st.is_saved_ok());
        CHECK(!st.trim_encoded_if_saved());
        CHECK(st.wait_encoded(0u).empty());
        CHECK(!st.wait_saved(0u));
    }
    // 5. Direct-to-disk streaming (non-PNG) marks both encoded and saved with no RAM buffer
    {
        CapturePipelineState st;
        st.path = L"C:\\captures\\shot.bmp";
        st.has_png_format = false;
        st.publish_saved_directly(true);
        CHECK(st.is_encoded() && st.is_saved() && st.is_saved_ok());
        CHECK(st.wait_saved(0u));
        CHECK(!st.acquire_encoded(0u));
        CHECK(st.wait_encoded(0u).empty());
        CHECK(st.trim_encoded_if_saved());
    }
    {
        CapturePipelineState st;
        st.path = L"C:\\captures\\fail.tiff";
        st.has_png_format = false;
        st.publish_saved_directly(false);
        CHECK(st.is_encoded() && st.is_saved() && !st.is_saved_ok());
        CHECK(!st.wait_saved(0u));
        CHECK(!st.trim_encoded_if_saved());
    }
}

static void test_byte_buffer_and_pool() {
    using usylibpp::ByteBuffer;
    using usylibpp::ByteBufferPool;

    // 1. Basic allocation, copy, move, resize, span conversion
    {
        ByteBuffer b(16u);
        CHECK(b.size() == 16u && b.capacity() == 16u && !b.empty());
        for (size_t i = 0; i < b.size(); ++i) b[i] = static_cast<uint8_t>(i + 1u);

        const std::span<const uint8_t> sp{b};
        CHECK(sp.size() == 16u && sp[0] == 1u && sp[15] == 16u);

        ByteBuffer copy{b};
        CHECK(copy.size() == 16u && copy[0] == 1u && copy[15] == 16u);

        // resize preserves existing prefix without shrinking capacity
        copy.resize(32u);
        CHECK(copy.size() == 32u && copy.capacity() >= 32u);
        CHECK(copy[0] == 1u && copy[15] == 16u);

        copy.resize(8u);
        CHECK(copy.size() == 8u && copy.capacity() >= 32u && copy[7] == 8u);
        copy.shrink_to_fit();
        CHECK(copy.size() == 8u && copy.capacity() == 8u && copy[7] == 8u);

        ByteBuffer moved{std::move(copy)};
        CHECK(copy.empty() && copy.data() == nullptr);
        CHECK(moved.size() == 8u && moved[7] == 8u);
    }

    // 2. Pool reuse, best-fit matching, trim, and safe destruction after pool expires
    {
        auto pool = ByteBufferPool::create(1024u, 2u, 16384u);
        CHECK(pool->cached_count() == 0u && pool->cached_bytes() == 0u);

        const uint8_t* first_ptr = nullptr;
        {
            ByteBuffer b = pool->acquire(4096u);
            CHECK(b.size() == 4096u && b.capacity() == 4096u);
            first_ptr = b.data();
        }
        CHECK(pool->cached_count() == 1u && pool->cached_bytes() == 4096u);

        // Re-acquiring <= 4096 within best-fit ratio reuses the exact allocation
        {
            ByteBuffer b2 = pool->acquire(3072u);
            CHECK(b2.size() == 3072u && b2.capacity() == 4096u);
            CHECK(b2.data() == first_ptr);
            CHECK(pool->cached_count() == 0u);
        }
        CHECK(pool->cached_count() == 1u && pool->cached_bytes() == 4096u);

        // Small allocation below min_pooled_bytes does not steal or attach to the pool
        {
            ByteBuffer small_b = pool->acquire(256u);
            CHECK(small_b.size() == 256u);
            CHECK(!small_b.is_pooled());
            CHECK(pool->cached_count() == 1u);
            // Growing a sub-threshold buffer above min_pooled_bytes must NOT pollute the pool on growth/destruction
            small_b.reserve(2048u);
            small_b.reserve(4096u);
            CHECK(!small_b.is_pooled());
        }
        CHECK(pool->cached_count() == 1u && pool->cached_bytes() == 4096u);

        pool->trim();
        CHECK(pool->cached_count() == 0u && pool->cached_bytes() == 0u);

        // Detaching a pooled buffer before reserve() prevents intermediate growth buffers from polluting the pool
        {
            ByteBuffer detached = pool->acquire(2048u);
            CHECK(detached.is_pooled());
            detached.detach_pool();
            CHECK(!detached.is_pooled());
            detached.reserve(4096u);
            detached.reserve(8192u);
        }
        CHECK(pool->cached_count() == 0u && pool->cached_bytes() == 0u);

        // Buffer outliving the pool frees cleanly without UB
        ByteBuffer survivor;
        {
            auto ephemeral = ByteBufferPool::create(1024u, 2u, 16384u);
            survivor = ephemeral->acquire(2048u);
            survivor[0] = 0xABu;
        }
        CHECK(survivor.size() == 2048u && survivor[0] == 0xABu);
    }

    // 3. reserve() preserves prefix, avoids shrinking size, and recycles prior pooled storage on growth
    {
        auto pool = ByteBufferPool::create(1024u, 2u, 32768u);
        ByteBuffer b = pool->acquire(2048u);
        b.clear();
        CHECK(b.empty() && b.capacity() == 2048u);
        b.resize(4u);
        b[0] = 10u; b[1] = 20u; b[2] = 30u; b[3] = 40u;
        b.reserve(4096u);
        CHECK(b.size() == 4u && b.capacity() == 4096u);
        CHECK(b[0] == 10u && b[1] == 20u && b[2] == 30u && b[3] == 40u);
        // Old 2048-byte storage was recycled into the pool when reserve() grew it
        CHECK(pool->cached_count() == 1u && pool->cached_bytes() == 2048u);
        // shrink_to_fit() recycles the 4096-byte storage back to pool and keeps exact 4 bytes
        b.shrink_to_fit();
        CHECK(b.size() == 4u && b.capacity() == 4u && b[3] == 40u);
        CHECK(pool->cached_count() == 2u && pool->cached_bytes() == 6144u);
    }

    // 4. usylibpp::files::read_as_bytes with resize_and_overwrite (empty + non-empty)
    {
        const fs::path tmp_dir = fs::temp_directory_path() / L"capusy_test_read_bytes";
        std::error_code ec;
        fs::create_directories(tmp_dir, ec);
        const fs::path empty_f = tmp_dir / L"empty.bin";
        const fs::path data_f = tmp_dir / L"data.bin";
        CHECK(usylibpp::files::write(empty_f, std::string_view{}));
        const std::string payload{"\x89PNG\r\n\x1a\nhello\0world", 19};
        CHECK(usylibpp::files::write(data_f, std::string_view{payload}));
        const auto got_empty = usylibpp::files::read_as_bytes(empty_f);
        CHECK(got_empty && got_empty->empty());
        const auto got_data = usylibpp::files::read_as_bytes(data_f);
        CHECK(got_data && *got_data == payload);
        fs::remove_all(tmp_dir, ec);
    }
}

static void test_dead_space_and_bgr_conversion() {
    using namespace capusy;

    // 1. Single monitor covering 100% -> 0 dead rects
    {
        const std::array<CaptureRect, 1> mon{{{0, 0, 1920, 1080}}};
        CHECK(compute_dead_space_rects(1920, 1080, mon).empty());
    }

    // 2. Two equal-height side-by-side monitors -> 0 dead rects
    {
        const std::array<CaptureRect, 2> mons{{{0, 0, 1920, 1080}, {1920, 0, 3840, 1080}}};
        CHECK(compute_dead_space_rects(3840, 1080, mons).empty());
    }

    // 3. Mixed-res L-shape (4K left + 1080p top-aligned right) -> single exact dead rect below 1080p monitor
    {
        const std::array<CaptureRect, 2> mons{{{0, 0, 3840, 2160}, {3840, 0, 5760, 1080}}};
        const auto dead = compute_dead_space_rects(5760, 2160, mons);
        CHECK(dead.size() == 1u);
        CHECK(dead[0] == (CaptureRect{3840, 1080, 5760, 2160}));
    }

    // 4. Pixel-exact verification: active monitor pixels stay untouched, dead-space pixels become 0xFF000000
    {
        constexpr int W = 10;
        constexpr int H = 6;
        std::vector<uint32_t> img(static_cast<size_t>(W) * H, 0x11223344u);
        // Active monitors: left 4x6, right 6x3 starting at y=1 (leaves top 6x1 and bottom 6x2 dead)
        const std::array<CaptureRect, 2> mons{{{0, 0, 4, 6}, {4, 1, 10, 4}}};
        fill_dead_space_opaque_black(reinterpret_cast<uint8_t*>(img.data()), W, H, mons);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const bool active = (x < 4) || (x >= 4 && y >= 1 && y < 4);
                const uint32_t expected = active ? 0x11223344u : 0xFF000000u;
                CHECK(img[(static_cast<size_t>(y) * W) + static_cast<size_t>(x)] == expected);
            }
        }
    }

    // 5. Empty covered list fills entire bounding box
    {
        const auto dead = compute_dead_space_rects(100, 50, {});
        CHECK(dead.size() == 1u && dead[0] == (CaptureRect{0, 0, 100, 50}));
    }

    // 6. BGRA -> 24bpp BGR row conversion across SSSE3 (16px) + unrolled (4px) + tail pixels + DWORD padding zeroing
    for (uint32_t w : {0u, 1u, 2u, 3u, 4u, 5u, 7u, 9u, 15u, 16u, 17u, 31u, 32u, 33u, 63u, 64u, 65u}) {
        std::vector<uint8_t> src(static_cast<size_t>(w) * 4u);
        for (uint32_t x = 0; x < w; ++x) {
            src[(x * 4u) + 0u] = static_cast<uint8_t>((x * 13u) + 1u);
            src[(x * 4u) + 1u] = static_cast<uint8_t>((x * 29u) + 2u);
            src[(x * 4u) + 2u] = static_cast<uint8_t>((x * 47u) + 3u);
            src[(x * 4u) + 3u] = 0xFFu;
        }
        const uint32_t stride = ((w * 3u) + 3u) & ~3u;
        // Include 16-byte trailing guard sentinel to verify zero out-of-bounds writes
        std::vector<uint8_t> dst(static_cast<size_t>(stride) + 16u, 0xCCu);
        convert_bgra_row_to_bgr24(src.data(), dst.data(), w, stride);
        for (uint32_t x = 0; x < w; ++x) {
            CHECK(dst[(x * 3u) + 0u] == src[(x * 4u) + 0u]);
            CHECK(dst[(x * 3u) + 1u] == src[(x * 4u) + 1u]);
            CHECK(dst[(x * 3u) + 2u] == src[(x * 4u) + 2u]);
        }
        for (uint32_t p = w * 3u; p < stride; ++p) {
            CHECK(dst[p] == 0u);
        }
        for (size_t g = stride; g < dst.size(); ++g) {
            CHECK(dst[g] == 0xCCu);
        }
    }

    // 7. SSE2 + scalar BGRA opaque-alpha row copy across varied widths and unaligned offsets
    for (uint32_t w : {0u, 1u, 2u, 3u, 4u, 5u, 7u, 15u, 16u, 17u, 31u, 32u, 33u, 63u, 64u, 65u}) {
        std::vector<uint8_t> src((static_cast<size_t>(w) * 4u) + 4u, 0x00u);
        for (uint32_t x = 0; x < w; ++x) {
            src[(x * 4u) + 0u] = static_cast<uint8_t>((x * 17u) + 5u);
            src[(x * 4u) + 1u] = static_cast<uint8_t>((x * 31u) + 9u);
            src[(x * 4u) + 2u] = static_cast<uint8_t>((x * 53u) + 13u);
            src[(x * 4u) + 3u] = static_cast<uint8_t>((x * 71u) & 0xFFu);
        }
        std::vector<uint8_t> dst((static_cast<size_t>(w) * 4u) + 16u, 0xAAu);
        copy_bgra_opaque_row(src.data(), dst.data(), w);
        for (uint32_t x = 0; x < w; ++x) {
            CHECK(dst[(x * 4u) + 0u] == src[(x * 4u) + 0u]);
            CHECK(dst[(x * 4u) + 1u] == src[(x * 4u) + 1u]);
            CHECK(dst[(x * 4u) + 2u] == src[(x * 4u) + 2u]);
            CHECK(dst[(x * 4u) + 3u] == 0xFFu);
        }
        for (size_t g = static_cast<size_t>(w) * 4u; g < dst.size(); ++g) {
            CHECK(dst[g] == 0xAAu);
        }
    }

    // 8. Pending capture downsample source selection & fixed-point nearest-neighbor downsampler
    {
        const std::array<RasterDimensions, 3> all_tiers = {{
            {.w = 3840, .h = 2160}, // full 4K
            {.w = 2048, .h = 1152}, // preview
            {.w = 512, .h = 288},   // toast
        }};
        // Sidebar thumb (160x90) picks smallest sufficient tier (512x288 toast)
        CHECK(select_best_downsample_source_index(all_tiers, 160, 90) == 2u);
        // Toast target (512x288) when toast isn't populated yet picks 2048x1152 preview over 4K
        const std::array<RasterDimensions, 3> no_toast = {{
            {.w = 3840, .h = 2160},
            {.w = 2048, .h = 1152},
            {.w = 0, .h = 0},
        }};
        CHECK(select_best_downsample_source_index(no_toast, 512, 288) == 1u);
        // Preview target (2048x1152) when only 4K and 512x288 exist picks 4K
        const std::array<RasterDimensions, 3> no_preview = {{
            {.w = 3840, .h = 2160},
            {.w = 0, .h = 0},
            {.w = 512, .h = 288},
        }};
        CHECK(select_best_downsample_source_index(no_preview, 2048, 1152) == 0u);

        // Pixel-exact fixed-point nearest-neighbor downsampling across varied dimensions + sentinel guard
        struct SizePair { uint32_t sw, sh, dw, dh; };
        const std::array<SizePair, 5> cases = {{
            {1, 1, 1, 1},
            {4, 4, 4, 4},
            {17, 13, 5, 4},
            {384, 216, 160, 90},
            {384, 216, 204, 115},
        }};
        for (const auto& c : cases) {
            std::vector<uint32_t> src(static_cast<size_t>(c.sw) * c.sh);
            for (uint32_t y = 0; y < c.sh; ++y) {
                for (uint32_t x = 0; x < c.sw; ++x) {
                    src[(static_cast<size_t>(y) * c.sw) + x] = 0xFF000000u | (y << 12u) | x;
                }
            }
            std::vector<uint32_t> dst((static_cast<size_t>(c.dw) * c.dh) + 8u, 0xDEADBEEFu);
            downsample_bgra_nearest(
                reinterpret_cast<const uint8_t*>(src.data()), c.sw, c.sh,
                reinterpret_cast<uint8_t*>(dst.data()), c.dw, c.dh);
            const uint64_t step_x = (static_cast<uint64_t>(c.sw) << 32u) / c.dw;
            for (uint32_t yy = 0; yy < c.dh; ++yy) {
                const auto sy = static_cast<uint32_t>((static_cast<uint64_t>(yy) * c.sh) / c.dh);
                for (uint32_t xx = 0; xx < c.dw; ++xx) {
                    const auto sx = static_cast<uint32_t>((step_x * xx) >> 32u);
                    CHECK(sx < c.sw && sy < c.sh);
                    CHECK(dst[(static_cast<size_t>(yy) * c.dw) + xx] ==
                          src[(static_cast<size_t>(sy) * c.sw) + sx]);
                }
            }
            for (size_t g = static_cast<size_t>(c.dw) * c.dh; g < dst.size(); ++g) {
                CHECK(dst[g] == 0xDEADBEEFu);
            }
        }
    }
}

int main() {
    test_startup_logic();
    test_hotkey_collisions();
    test_history_store();
    test_history_selection();
    test_capture_paths_and_formats();
    test_capture_pipeline_state();
    test_byte_buffer_and_pool();
    test_dead_space_and_bgr_conversion();
    test_history_search();
    test_update_logic();
    test_ui_primitives();
    test_hover_tooltip_warm_reshow();
    test_audio_capture_helpers();
    test_recording_logic();
    test_color_logic();
    test_sharex_import();
    test_history_paging_and_search();
    test_cli_parsing();
    {
        using namespace capusy::ui;
        const std::array<WindowRect, 1> single{WindowRect{0, 0, 1920, 1040}};
        const GrabbableSpec spec = scaled_grabbable_spec(96u);
        // On-screen window stays untouched
        const WindowRect ok{100, 100, 900, 700};
        CHECK(ensure_rect_on_screen(ok, single, single[0], spec) == ok);
        // Title bar pushed off top edge -> pulled back into work area
        const WindowRect top_off{100, -35, 900, 565};
        CHECK(ensure_rect_on_screen(top_off, single, single[0], spec) == (WindowRect{100, 0, 900, 600}));
        // Disconnected monitor -> pulled into primary work area
        const WindowRect gone_mon{2400, 100, 3200, 700};
        CHECK(ensure_rect_on_screen(gone_mon, single, single[0], spec) == (WindowRect{1120, 100, 1920, 700}));
        // Oversized window -> shrunk to fit work area
        const WindowRect huge{0, 0, 2500, 1500};
        CHECK(clamp_rect_to_work_area(huge, single[0]) == single[0]);
    }
    return capusy::test::failures == 0 ? 0 : 1;
}
