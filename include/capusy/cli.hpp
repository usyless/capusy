#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace capusy {

/// High-level action requested via command-line arguments.
/// Passed as WPARAM across single-instance IPC (`msg_cli_action()`).
enum class CliAction : uint8_t {
    None = 0,
    FullScreenshot,
    RegionScreenshot,
    FullRecord,
    RegionRecord,
    StopRecording,
    CancelRecording,
    ColorPicker,
    OpenHistory,
    OpenSettings,
    OpenFolder,
    Quit,
};

struct CliOptions {
    bool show_help = false;
    bool show_version = false;
    CliAction action = CliAction::None;
    int settings_tab = 0; // 0=general, 1=hotkeys, 2=recording, 3=about
    std::wstring cleanup_update_dir;
    std::wstring error;
};

[[nodiscard]] constexpr bool cli_action_requires_existing_instance(CliAction a) noexcept {
    return a == CliAction::StopRecording || a == CliAction::CancelRecording || a == CliAction::Quit;
}

[[nodiscard]] inline bool ascii_ieq(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] inline std::optional<int> parse_settings_tab_arg(std::wstring_view s) noexcept {
    if (s == L"0" || ascii_ieq(s, L"general")) return 0;
    if (s == L"1" || ascii_ieq(s, L"hotkeys")) return 1;
    if (s == L"2" || ascii_ieq(s, L"recording")) return 2;
    if (s == L"3" || ascii_ieq(s, L"about")) return 3;
    return std::nullopt;
}

/// Parses command-line arguments (excluding argv[0]).
[[nodiscard]] inline CliOptions parse_cli_args(std::span<const std::wstring_view> args) {
    CliOptions out;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring_view a = args[i];
        if (a == L"-h" || a == L"--help" || a == L"/?") {
            out.show_help = true;
            return out;
        }
        if (a == L"-v" || a == L"--version") {
            out.show_version = true;
            return out;
        }
        if (a == L"--full" || a == L"--full-screenshot" || a == L"--screenshot") {
            out.action = CliAction::FullScreenshot;
        } else if (a == L"--region" || a == L"--region-screenshot") {
            out.action = CliAction::RegionScreenshot;
        } else if (a == L"--record-full" || a == L"--full-record") {
            out.action = CliAction::FullRecord;
        } else if (a == L"--record" || a == L"--record-region" || a == L"--region-record") {
            out.action = CliAction::RegionRecord;
        } else if (a == L"--stop-recording" || a == L"--stop-record") {
            out.action = CliAction::StopRecording;
        } else if (a == L"--cancel-recording" || a == L"--cancel-record") {
            out.action = CliAction::CancelRecording;
        } else if (a == L"--color-picker" || a == L"--color") {
            out.action = CliAction::ColorPicker;
        } else if (a == L"--history") {
            out.action = CliAction::OpenHistory;
        } else if (a == L"--open-folder" || a == L"--folder") {
            out.action = CliAction::OpenFolder;
        } else if (a == L"--open-about") {
            out.action = CliAction::OpenSettings;
            out.settings_tab = 3;
        } else if (a == L"--settings") {
            out.action = CliAction::OpenSettings;
            out.settings_tab = 0;
            if (i + 1 < args.size() && !args[i + 1].starts_with(L'-') && args[i + 1] != L"/?") {
                const auto tab = parse_settings_tab_arg(args[i + 1]);
                if (!tab) {
                    out.error = L"Invalid settings tab: ";
                    out.error += args[i + 1];
                    out.error += L" (expected general, hotkeys, recording, about, or 0-3).";
                    return out;
                }
                out.settings_tab = *tab;
                ++i;
            }
        } else if (a == L"--settings-tab") {
            if (i + 1 >= args.size()) {
                out.error = L"Missing value for --settings-tab (expected general, hotkeys, recording, about, or 0-3).";
                return out;
            }
            const auto tab = parse_settings_tab_arg(args[++i]);
            if (!tab) {
                out.error = L"Invalid settings tab: ";
                out.error += args[i];
                out.error += L" (expected general, hotkeys, recording, about, or 0-3).";
                return out;
            }
            out.action = CliAction::OpenSettings;
            out.settings_tab = *tab;
        } else if (a == L"--quit") {
            out.action = CliAction::Quit;
        } else if (a == L"--cleanup-update") {
            if (i + 1 >= args.size()) {
                out.error = L"Missing directory argument for --cleanup-update.";
                return out;
            }
            out.cleanup_update_dir = std::wstring{args[++i]};
        } else {
            out.error = L"Unknown option: ";
            out.error += a;
            return out;
        }
    }
    return out;
}

[[nodiscard]] inline std::wstring format_cli_version(std::wstring_view version) {
    std::wstring s;
    s.reserve(16 + version.size());
    s += L"capusy v";
    s += version;
    s += L'\n';
    return s;
}

[[nodiscard]] inline std::wstring format_cli_help(std::wstring_view version) {
    std::wstring s;
    s.reserve(1400);
    s += L"capusy v";
    s += version;
    s += L" — Lightweight screenshot & screen recording tool\n\n"
         L"Usage: capusy [options]\n\n"
         L"Capture modes:\n"
         L"  --full, --full-screenshot      Capture a full-screen screenshot\n"
         L"  --region, --region-screenshot  Start interactive region screenshot\n"
         L"  --record-full                  Start/toggle full-screen recording\n"
         L"  --record, --record-region      Start/toggle region recording\n"
         L"  --stop-recording               Stop an active recording and save it\n"
         L"  --cancel-recording             Cancel an active recording and discard it\n"
         L"  --color-picker, --color        Start the screen color picker\n\n"
         L"Windows & actions:\n"
         L"  --history                      Open the capture history window\n"
         L"  --settings [tab]               Open Settings (general, hotkeys, recording, about, or 0-3)\n"
         L"  --settings-tab <tab>           Open Settings directly to the given tab\n"
         L"  --open-about                   Open Settings -> About\n"
         L"  --open-folder, --folder        Open the current captures folder in Explorer\n"
         L"  --quit                         Quit the running capusy instance\n\n"
         L"General:\n"
         L"  -h, --help, /?                 Show this help message and exit\n"
         L"  -v, --version                  Show version information and exit\n\n"
         L"When capusy is already running, actions are forwarded to the running instance.\n"
         L"Running capusy with no arguments starts it in the system tray (or opens History if already running).\n";
    return s;
}

} // namespace capusy
