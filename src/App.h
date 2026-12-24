#pragma once

#include "core/AppCommand.h"
#include "core/Config.h"
#include "core/Log.h"
#include "platform/Window.h"
#include "overlay/Overlay.h"
#include <deque>
#include <filesystem>
#include <memory>
#include <thread>

namespace vispick {

class ConfigWatcher;
class HotkeyRegistration;
class SingleInstance;
class Tray;
class Autostart;
class ImageSaver;
class PinManager;
class Recorder;
class GifPreview;

namespace update {
class UpdateController;
struct UpdateHandoffSession;
} // namespace update

class App final : public Window {
public:
    App();
    ~App() override;
    int Run(const LaunchOptions& options, SingleInstance& instance,
            update::UpdateHandoffSession* handoffSession = nullptr);
    void Dispatch(AppCommand command, const std::filesystem::path& file = {});

protected:
    LRESULT OnMessage(UINT message, WPARAM parameter, LPARAM data) override;

private:
    struct ConfigFileStamp {
        DWORD lowWriteTime = 0;
        DWORD highWriteTime = 0;
        DWORD lowSize = 0;
        DWORD highSize = 0;
        [[nodiscard]] bool operator==(const ConfigFileStamp&) const noexcept = default;
    };

    void ReloadConfiguration(bool announce, bool retry = false, bool retryHotkeys = false);
    [[nodiscard]] std::optional<ConfigFileStamp> ReadConfigStamp() const noexcept;
    void ApplyConfiguration(bool retryHotkeys);
    void RebindHotkeys(bool announceFailure = false);
    void Report(std::wstring_view message, bool warning = false);
    void NotifyManualUpdate(std::wstring_view message, bool warning, bool terminal = true);
    void NotifyStartup(bool repeatedLaunch = false);
    void Queue(LaunchOptions options);
    void ProcessCommands();
    void BeginSelection(CaptureMode mode);
    void ProcessSelection();
    bool SaveBitmap(Bitmap image, HWND dialogOwner = nullptr);
    void PinAtCursor(Bitmap image);
    void RecordingFinished();
    void RequestExit();
    void EndSession();
    void FinishExitIfReady();
    void InitializeUpdateController();
    [[nodiscard]] bool CanApplyUpdate(bool allowHandingOff = false) const noexcept;
    void ScheduleIdleUpdateCheck() noexcept;
    void TryBeginUpdateHandoff();
    void StartPostUpdateCleanup(HANDLE applyProcess, const std::array<std::uint8_t, 16>& sessionNonce,
                                std::wstring applyCopyName);
    void StopPostUpdateCleanup() noexcept;
    [[nodiscard]] bool English() const noexcept;
    [[nodiscard]] std::wstring Text(const wchar_t* chinese, const wchar_t* english) const;
    static void WindowFailed(const WindowException& error) noexcept;

    Config config_;
    SingleInstance* instance_ = nullptr;
    std::wstring instanceWindowTitle_;
    std::filesystem::path executable_;
    std::filesystem::path configPath_;
    std::filesystem::path explicitConfigPath_;
    std::optional<Config::Hotkeys> appliedHotkeys_;
    std::optional<ConfigFileStamp> selfWrittenConfig_;
    Log log_;
    HICON icon_ = nullptr;
    std::unique_ptr<Tray> tray_;
    std::unique_ptr<Autostart> autostart_;
    std::unique_ptr<HotkeyRegistration> hotkeys_;
    std::unique_ptr<ConfigWatcher> watcher_;
    std::unique_ptr<Overlay> overlay_;
    std::unique_ptr<ImageSaver> imageSaver_;
    std::unique_ptr<PinManager> pins_;
    std::unique_ptr<Recorder> recorder_;
    std::unique_ptr<GifPreview> preview_;
    std::unique_ptr<update::UpdateController> updateController_;
    HANDLE postUpdateCleanupCancel_ = nullptr;
    std::thread postUpdateCleanupThread_;
    std::deque<LaunchOptions> commands_;
    std::deque<OverlayResult> selections_;
    std::filesystem::path lastSaveFolder_;
    std::wstring configurationProblems_;
    std::wstring hotkeyProblems_;
    std::wstring startupProblem_;
    bool performanceLogging_ = false;
    bool startupNotificationPending_ = true;
    bool suppressStartupNotification_ = false;
    bool sessionAutoUpdateSuppressed_ = false;
    bool configLoaded_ = false;
    bool stopping_ = false;
    bool handingOff_ = false;
    bool configDebouncePending_ = false;
    bool configRetryPending_ = false;
    bool idleApplyTimerArmed_ = false;
    unsigned modalDepth_ = 0;
    bool exitAfterRecording_ = false;
    bool pinsPending_ = false;
    UINT taskbarCreated_ = 0;
};

} // namespace vispick
