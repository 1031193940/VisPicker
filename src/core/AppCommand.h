#pragma once

#include <filesystem>
#include <span>
#include <string>

namespace vispick {

enum class AppCommand {
    None,
    Screenshot,
    Gif,
    Pin,
    PinClipboard,
    PinFile,
    TogglePins,
    ShowPins,
    HidePins,
    ClosePins,
    ResetPinPassthrough,
    RestorePin,
    OpenConfig,
    Reload,
    ToggleAutostart,
    About,
    Exit,
    TogglePinsAcrossDesktops, // Tray-only commands; keep existing IPC command values stable.
    ToggleAutoUpdate,
    CheckForUpdates,
    OpenCurrentRelease
};

static_assert(static_cast<unsigned>(AppCommand::None) == 0);
static_assert(static_cast<unsigned>(AppCommand::PinFile) == 5);
static_assert(static_cast<unsigned>(AppCommand::Exit) == 16);
static_assert(static_cast<unsigned>(AppCommand::TogglePinsAcrossDesktops) == 17);
static_assert(static_cast<unsigned>(AppCommand::ToggleAutoUpdate) == 18);
static_assert(static_cast<unsigned>(AppCommand::CheckForUpdates) == 19);
static_assert(static_cast<unsigned>(AppCommand::OpenCurrentRelease) == 20);

struct LaunchOptions {
    AppCommand command = AppCommand::None;
    std::filesystem::path pinFile;
    std::filesystem::path configPath;
    bool help = false;
    bool version = false;
    bool performanceLogging = false;
};

LaunchOptions ParseLaunchOptions(std::span<const std::wstring> arguments);
std::wstring ApplicationHelp();

} // namespace vispick
