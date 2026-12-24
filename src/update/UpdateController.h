#pragma once

#include "core/Log.h"
#include "platform/SingleInstance.h"
#include "update/UpdateMetadata.h"
#include "update/UpdateRunner.h"

#include <windows.h>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace vispick::update {

enum class UpdateState {
    Idle = 0,
    Checking,
    Available,
    Fetching,
    WaitingIdle,
    HandingOff,
    Failed,
};

struct FetchLaunchParams {
    SemVer currentVersion{};
    std::filesystem::path executablePath;
    std::filesystem::path stateFilePath;
    bool downloadAllowed = false;
    bool manualTrigger = false;
};

struct FetchProcessHandle {
    HANDLE process = nullptr;
    HANDLE pipeToChild = nullptr;
    HANDLE pipeFromChild = nullptr;
    std::array<std::uint8_t, 16> nonce{};
};

struct HandoffArmParams {
    SingleInstance* singleInstance = nullptr;
    SemVer oldVersion{};
    SemVer targetVersion{};
    bool performanceLogging = false;
    std::filesystem::path executablePath;
    std::filesystem::path configPath;
    std::filesystem::path explicitConfigPath;
    std::filesystem::path stateFilePath;
    std::wstring stagedName;
    std::array<std::uint8_t, 32> newExeSha256{};
    FileIdentity stagedIdentity{};
};

struct ArmedHandoffHandle {
    HANDLE process = nullptr;
    HANDLE pipeToApply = nullptr;
    HANDLE pipeFromApply = nullptr;
    std::array<std::uint8_t, 16> sessionNonce{};
    std::filesystem::path applyCopyPath;
    std::filesystem::path txnPath;
};

struct UpdateRuntime {
    std::function<bool(const FetchLaunchParams&, FetchProcessHandle&)> launchFetch;
    std::function<bool(FetchProcessHandle&, FetchResultPayload&)> waitFetch;
    std::function<void(FetchProcessHandle&)> cancelFetch;
    std::function<void(FetchProcessHandle&)> closeFetchHandle;
    std::function<bool(const HandoffArmParams&, ArmedHandoffHandle&, std::wstring&)> armHandoff;
    std::function<bool(ArmedHandoffHandle&)> sendGo;
    std::function<void(ArmedHandoffHandle&)> sendAbortAndCleanup;
    std::function<void(const std::filesystem::path&, const std::wstring&)> deleteStagedFile;
    std::function<std::optional<UpdateStateData>(const std::filesystem::path&)> loadState;
    std::function<std::int64_t()> nowUtcSec;
    std::function<std::uint64_t()> tickCountMs;
    std::function<std::uint32_t()> randomSeed;
};

struct UpdateControllerCallbacks {
    std::function<void(std::uint64_t generation)> postFetchCompleted;
    std::function<void(UINT delayMs)> setScheduleTimer;
    std::function<void()> killScheduleTimer;
    std::function<void(LogLevel, std::wstring_view)> log;
    std::function<void(std::wstring_view message, bool warning, bool terminal)> notifyManual;
    std::function<bool()> canApplyNow;
    std::function<void(bool manualTrigger)> onStagedReady;
    std::function<bool()> isEnglish;
};

struct UpdateControllerConfig {
    SemVer currentVersion{};
    std::filesystem::path executablePath;
    std::filesystem::path stateFilePath;
    bool autoUpdateEnabled = true;
    std::int64_t startupDelayMinSec = kStartupCheckDelaySec;
    std::int64_t startupDelayJitterMaxSec = 30;
    std::int64_t checkIntervalSec = kCheckIntervalSec;
    std::int64_t checkIntervalJitterMaxSec = 15 * 60;
    UINT timerSliceMs = 30u * 60u * 1000u;
};

class UpdateController final {
public:
    UpdateController(UpdateControllerConfig config, UpdateRuntime runtime, UpdateControllerCallbacks callbacks);
    ~UpdateController();
    UpdateController(const UpdateController&) = delete;
    UpdateController& operator=(const UpdateController&) = delete;

    [[nodiscard]] static constexpr bool IsSupported() noexcept {
#if defined(_M_X64)
        return true;
#else
        return false;
#endif
    }

    void Start();
    void SetAutoUpdateEnabled(bool enabled);
    void OnScheduleTimer();
    void RequestManualCheck(bool autoUpdateEnabled);
    void OnFetchCompleted();
    void Cancel();

    [[nodiscard]] bool ArmHandoff(SingleInstance& singleInstance, const std::filesystem::path& configPath,
                                  const std::filesystem::path& explicitConfigPath, bool performanceLogging);
    [[nodiscard]] bool CommitHandoffGo() noexcept;
    void AbortHandoff() noexcept;

    [[nodiscard]] UpdateState State() const noexcept;
    [[nodiscard]] std::uint64_t Generation() const noexcept;
    [[nodiscard]] bool WaitingForIdle() const noexcept;
    [[nodiscard]] bool LastStagedWasManual() const noexcept;
    [[nodiscard]] std::optional<SemVer> TargetVersion() const noexcept;
    [[nodiscard]] std::wstring CheckUpdateMenuLabel(bool english) const;

private:
#if defined(_M_X64)
    struct CompletedFetch {
        std::uint64_t generation = 0;
        bool transportOk = false;
        bool manualTrigger = false;
        bool downloadAllowed = false;
        FetchResultPayload payload{};
    };

    void LaunchFetchAsync(bool downloadAllowed, bool manualTrigger);
    void JoinFetchWaiter() noexcept;
    void ScheduleNextTimer(std::int64_t delaySec);
    void DiscardStagedArtifact() noexcept;
    [[nodiscard]] std::wstring Text(const wchar_t* chinese, const wchar_t* english) const;
    void LogInfo(std::wstring_view message) const;
    void LogWarning(std::wstring_view message) const;
    void NotifyManual(std::wstring_view message, bool warning, bool terminal = true) const;

    UpdateControllerConfig config_;
    UpdateRuntime runtime_;
    UpdateControllerCallbacks callbacks_;
    UpdateState state_ = UpdateState::Idle;
    std::uint64_t generation_ = 0;
    UpdateStateData stateData_{};
    bool started_ = false;
    bool cancelled_ = false;
    bool lastStagedManual_ = false;
    bool interruptedFetchPending_ = false;
    std::int64_t startupDelaySec_ = kStartupCheckDelaySec;
    std::int64_t effectiveIntervalSec_ = kCheckIntervalSec;
    std::uint64_t startTickMs_ = 0;
    std::uint64_t lastTickMs_ = 0;
    std::int64_t lastWallUtcSec_ = 0;
    std::optional<std::uint64_t> lastWakeTickMs_;

    std::optional<SemVer> availableVersion_;
    std::optional<SemVer> stagedVersion_;
    std::wstring stagedFileName_;
    std::array<std::uint8_t, 32> stagedSha256_{};
    FileIdentity stagedIdentity_{};

    mutable std::mutex fetchMutex_;
    FetchProcessHandle activeFetch_{};
    bool fetchHandleActive_ = false;
    std::optional<CompletedFetch> completedFetch_;
    std::thread fetchWaiter_;

    ArmedHandoffHandle armedHandoff_{};
    bool handoffArmed_ = false;
#endif
};

} // namespace vispick::update
