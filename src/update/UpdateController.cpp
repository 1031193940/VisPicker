#include "update/UpdateController.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace vispick::update {

#if defined(_M_X64)

namespace {

[[nodiscard]] UINT ClampTimerMs(std::int64_t delaySec, UINT maxSliceMs) noexcept {
    const std::int64_t clampedSec = std::max<std::int64_t>(1, delaySec);
    const std::uint64_t rawMs = static_cast<std::uint64_t>(clampedSec) * 1000ULL;
    const std::uint64_t capMs = std::max<UINT>(1000u, maxSliceMs);
    return static_cast<UINT>(std::min<std::uint64_t>(rawMs, capMs));
}

template <typename CompletedOpt>
void DiscardUnconsumedCompletedStaged(std::mutex& mutex, CompletedOpt& completedFetch, const UpdateRuntime& runtime,
                                      const std::filesystem::path& executablePath) noexcept {
    std::wstring stagedName;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (completedFetch.has_value()) {
            if (completedFetch->transportOk && completedFetch->payload.status == FetchStatus::Staged) {
                stagedName = completedFetch->payload.stagedFileName;
            }
            completedFetch.reset();
        }
    }
    if (!stagedName.empty() && runtime.deleteStagedFile) {
        try {
            runtime.deleteStagedFile(executablePath, stagedName);
        } catch (...) {}
    }
}

} // namespace

UpdateController::UpdateController(UpdateControllerConfig config, UpdateRuntime runtime,
                                   UpdateControllerCallbacks callbacks)
    : config_(std::move(config)), runtime_(std::move(runtime)), callbacks_(std::move(callbacks)) {
    const std::uint32_t seed = runtime_.randomSeed ? runtime_.randomSeed() : 0u;
    const std::int64_t startupSpan = std::max<std::int64_t>(0, config_.startupDelayJitterMaxSec);
    startupDelaySec_ =
        config_.startupDelayMinSec + (startupSpan > 0 ? static_cast<std::int64_t>(seed % (startupSpan + 1)) : 0);
    const std::int64_t intervalJitter = std::max<std::int64_t>(0, config_.checkIntervalJitterMaxSec);
    if (intervalJitter > 0) {
        const std::uint32_t seed2 = seed * 1664525u + 1013904223u;
        const std::int64_t offset = static_cast<std::int64_t>(seed2 % (intervalJitter * 2 + 1)) - intervalJitter;
        effectiveIntervalSec_ = std::max<std::int64_t>(60, config_.checkIntervalSec + offset);
    } else {
        effectiveIntervalSec_ = std::max<std::int64_t>(1, config_.checkIntervalSec);
    }
}

UpdateController::~UpdateController() {
    Cancel();
}

void UpdateController::Start() {
    if (started_ || cancelled_) { return; }
    started_ = true;
    startTickMs_ = runtime_.tickCountMs ? runtime_.tickCountMs() : 0u;
    lastTickMs_ = startTickMs_;
    lastWallUtcSec_ = runtime_.nowUtcSec ? runtime_.nowUtcSec() : 0;
    if (runtime_.loadState) {
        if (auto loaded = runtime_.loadState(config_.stateFilePath)) { stateData_ = std::move(*loaded); }
    }
    if (config_.autoUpdateEnabled) { ScheduleNextTimer(startupDelaySec_); }
}

void UpdateController::SetAutoUpdateEnabled(const bool enabled) {
    const bool changed = (config_.autoUpdateEnabled != enabled);
    config_.autoUpdateEnabled = enabled;
    if (!started_ || cancelled_) { return; }
    if (!enabled) {
        if (callbacks_.killScheduleTimer) { callbacks_.killScheduleTimer(); }
        if (state_ == UpdateState::WaitingIdle) {
            const auto ver = stagedVersion_;
            DiscardStagedArtifact();
            ++generation_;
            availableVersion_ = ver;
            state_ = ver.has_value() ? UpdateState::Available : UpdateState::Idle;
        } else if (state_ == UpdateState::Fetching) {
            // Cancel background download if user explicitly disabled auto-update.
            ++generation_;
            {
                std::lock_guard<std::mutex> lock(fetchMutex_);
                if (fetchHandleActive_ && runtime_.cancelFetch) { runtime_.cancelFetch(activeFetch_); }
            }
            JoinFetchWaiter();
            DiscardUnconsumedCompletedStaged(fetchMutex_, completedFetch_, runtime_, config_.executablePath);
            interruptedFetchPending_ = true;
            state_ = UpdateState::Idle;
        }
        return;
    }
    if (changed && (state_ == UpdateState::Available || (interruptedFetchPending_ && state_ == UpdateState::Idle))) {
        interruptedFetchPending_ = false;
        if (runtime_.loadState) {
            if (auto loaded = runtime_.loadState(config_.stateFilePath)) { stateData_ = std::move(*loaded); }
        }
        const std::int64_t nowUtc = runtime_.nowUtcSec ? runtime_.nowUtcSec() : 0;
        if (stateData_.rateLimitResetUtcSec > nowUtc) {
            ScheduleNextTimer(stateData_.rateLimitResetUtcSec - nowUtc);
        } else {
            LaunchFetchAsync(true, false);
        }
        return;
    }
    if (changed && state_ != UpdateState::Checking && state_ != UpdateState::Fetching &&
        state_ != UpdateState::WaitingIdle && state_ != UpdateState::HandingOff) {
        ScheduleNextTimer(1);
    }
}

void UpdateController::OnScheduleTimer() {
    if (!started_ || cancelled_) { return; }
    if (!config_.autoUpdateEnabled) {
        if (callbacks_.killScheduleTimer) { callbacks_.killScheduleTimer(); }
        return;
    }
    if (state_ == UpdateState::Checking || state_ == UpdateState::Fetching || state_ == UpdateState::WaitingIdle ||
        state_ == UpdateState::HandingOff) {
        return;
    }

    const std::int64_t nowUtc = runtime_.nowUtcSec ? runtime_.nowUtcSec() : 0;
    const std::uint64_t nowTickMs = runtime_.tickCountMs ? runtime_.tickCountMs() : 0u;

    const std::int64_t wallDeltaSec = nowUtc - lastWallUtcSec_;
    const std::int64_t activeDeltaSec =
        (nowTickMs >= lastTickMs_) ? static_cast<std::int64_t>((nowTickMs - lastTickMs_) / 1000ULL) : 0;
    if (DetectSystemWakeJump(wallDeltaSec, activeDeltaSec)) {
        lastWakeTickMs_ = nowTickMs;
        LogInfo(L"update_wake_jump_detected");
    }
    lastWallUtcSec_ = nowUtc;
    lastTickMs_ = nowTickMs;

    if (runtime_.loadState) {
        if (auto loaded = runtime_.loadState(config_.stateFilePath)) { stateData_ = std::move(*loaded); }
    }

    const std::int64_t uptimeSec =
        (nowTickMs >= startTickMs_) ? static_cast<std::int64_t>((nowTickMs - startTickMs_) / 1000ULL) : 0;
    ScheduleContext ctx;
    ctx.nowUtcSec = nowUtc;
    ctx.uptimeSec = (startupDelaySec_ < kStartupCheckDelaySec)
                        ? (uptimeSec + (kStartupCheckDelaySec - startupDelaySec_))
                        : uptimeSec;
    if (lastWakeTickMs_.has_value() && nowTickMs >= *lastWakeTickMs_) {
        ctx.secondsSinceWake = static_cast<std::int64_t>((nowTickMs - *lastWakeTickMs_) / 1000ULL);
    }
    ctx.manualTrigger = false;

    UpdateStateData evalState = stateData_;
    if (effectiveIntervalSec_ < kCheckIntervalSec && evalState.lastCheckUtcSec > 0) {
        const std::int64_t shift = kCheckIntervalSec - effectiveIntervalSec_;
        evalState.lastCheckUtcSec = std::max<std::int64_t>(1, evalState.lastCheckUtcSec - shift);
    }

    const ScheduleDecision decision = EvaluateCheckSchedule(evalState, ctx);
    if (!decision.shouldCheck) {
        ScheduleNextTimer(decision.nextCheckDelaySec);
        return;
    }
    if (uptimeSec < startupDelaySec_) {
        ScheduleNextTimer(startupDelaySec_ - uptimeSec);
        return;
    }
    if (stateData_.lastCheckUtcSec > 0 && stateData_.lastCheckUtcSec <= nowUtc) {
        const std::int64_t elapsed = nowUtc - stateData_.lastCheckUtcSec;
        if (elapsed < effectiveIntervalSec_) {
            ScheduleNextTimer(effectiveIntervalSec_ - elapsed);
            return;
        }
    }

    LaunchFetchAsync(true, false);
}

void UpdateController::RequestManualCheck(const bool autoUpdateEnabled) {
    config_.autoUpdateEnabled = autoUpdateEnabled;
    if (cancelled_ || state_ == UpdateState::HandingOff) { return; }

    if (state_ == UpdateState::Checking || state_ == UpdateState::Fetching) {
        NotifyManual(Text(L"正在检查更新，请稍候。", L"Already checking for updates."), false, false);
        return;
    }
    if (state_ == UpdateState::WaitingIdle) {
        if (!autoUpdateEnabled) {
            SetAutoUpdateEnabled(false);
        } else {
            lastStagedManual_ = true;
            const bool canApply = callbacks_.canApplyNow && callbacks_.canApplyNow();
            if (!canApply && stagedVersion_.has_value()) {
                NotifyManual(Text(L"已下载新版本 v", L"Downloaded VisPick v") + stagedVersion_->FormatWide() +
                                 Text(L"，将在空闲时自动更新。", L"; it will apply automatically when idle."),
                             false, false);
            }
            if (callbacks_.onStagedReady) { callbacks_.onStagedReady(true); }
            return;
        }
    }

    if (runtime_.loadState) {
        if (auto loaded = runtime_.loadState(config_.stateFilePath)) { stateData_ = std::move(*loaded); }
    }
    const std::int64_t nowUtc = runtime_.nowUtcSec ? runtime_.nowUtcSec() : 0;
    if (stateData_.rateLimitResetUtcSec > nowUtc) {
        const std::int64_t waitMin = std::max<std::int64_t>(1, (stateData_.rateLimitResetUtcSec - nowUtc + 59) / 60);
        NotifyManual(Text(L"更新检查触发频率限制，请在约 ", L"Update check is rate-limited. Try again in about ") +
                         std::to_wstring(waitMin) + Text(L" 分钟后重试。", L" minute(s)."),
                     true, true);
        return;
    }

    // User Decision #1: manual check with AutoUpdate=false checks ONLY (downloadAllowed=false).
    LaunchFetchAsync(autoUpdateEnabled, true);
}

void UpdateController::LaunchFetchAsync(const bool downloadAllowed, const bool manualTrigger) {
    interruptedFetchPending_ = false;
    JoinFetchWaiter();
    if (!runtime_.launchFetch || !runtime_.waitFetch) {
        state_ = UpdateState::Failed;
        if (manualTrigger) {
            NotifyManual(Text(L"更新组件未就绪，无法检查更新。", L"Update runtime is unavailable."), true, true);
        }
        return;
    }

    const std::uint64_t gen = ++generation_;
    FetchLaunchParams params;
    params.currentVersion = config_.currentVersion;
    params.executablePath = config_.executablePath;
    params.stateFilePath = config_.stateFilePath;
    params.downloadAllowed = downloadAllowed;
    params.manualTrigger = manualTrigger;

    FetchProcessHandle procHandle{};
    if (!runtime_.launchFetch(params, procHandle)) {
        state_ = UpdateState::Failed;
        LogWarning(L"update_fetch_launch_failed");
        if (manualTrigger) {
            NotifyManual(Text(L"无法启动更新检查进程。", L"Cannot start the update check process."), true, true);
        }
        if (config_.autoUpdateEnabled) { ScheduleNextTimer(ComputeBackoffSeconds(1)); }
        return;
    }

    state_ = downloadAllowed ? UpdateState::Fetching : UpdateState::Checking;
    {
        std::lock_guard<std::mutex> lock(fetchMutex_);
        activeFetch_ = procHandle;
        fetchHandleActive_ = true;
        completedFetch_.reset();
    }

    // Ephemeral waiter thread lives ONLY while the Fetch child process runs.
    fetchWaiter_ = std::thread([this, gen, manualTrigger, downloadAllowed]() {
        FetchProcessHandle localHandle{};
        {
            std::lock_guard<std::mutex> lock(fetchMutex_);
            localHandle = activeFetch_;
        }
        FetchResultPayload payload{};
        const bool ok = runtime_.waitFetch(localHandle, payload);
        {
            std::lock_guard<std::mutex> lock(fetchMutex_);
            if (fetchHandleActive_ && runtime_.closeFetchHandle) { runtime_.closeFetchHandle(activeFetch_); }
            fetchHandleActive_ = false;
            completedFetch_ = CompletedFetch{gen, ok, manualTrigger, downloadAllowed, std::move(payload)};
        }
        if (callbacks_.postFetchCompleted) { callbacks_.postFetchCompleted(gen); }
    });
}

void UpdateController::OnFetchCompleted() {
    std::optional<CompletedFetch> completed;
    {
        std::lock_guard<std::mutex> lock(fetchMutex_);
        if (!completedFetch_.has_value() || completedFetch_->generation != generation_) { return; }
        completed = std::move(completedFetch_);
        completedFetch_.reset();
    }
    JoinFetchWaiter();

    if (cancelled_) {
        if (completed->transportOk && completed->payload.status == FetchStatus::Staged &&
            !completed->payload.stagedFileName.empty() && runtime_.deleteStagedFile) {
            runtime_.deleteStagedFile(config_.executablePath, completed->payload.stagedFileName);
        }
        return;
    }

    const bool manual = completed->manualTrigger;
    const auto& res = completed->payload;
    if (completed->transportOk) {
        stateData_.rateLimitResetUtcSec = res.rateLimitResetUtcSec;
        stateData_.backoffUntilUtcSec = res.backoffUntilUtcSec;
        stateData_.lastCheckUtcSec = res.lastCheckUtcSec;
        stateData_.failCount = res.failCount;
    }

    if (!completed->transportOk) {
        state_ = UpdateState::Failed;
        LogWarning(L"update_fetch_pipe_failed");
        if (manual) {
            NotifyManual(Text(L"检查更新失败：更新进程异常退出。", L"Update check failed: helper exited unexpectedly."),
                         true, true);
        }
        if (config_.autoUpdateEnabled) {
            ScheduleNextTimer(ComputeBackoffSeconds(std::max<std::uint32_t>(1u, stateData_.failCount)));
        }
        return;
    }

    switch (res.status) {
    case FetchStatus::UpToDate:
        state_ = UpdateState::Idle;
        availableVersion_.reset();
        LogInfo(L"update_up_to_date");
        if (manual) {
            NotifyManual(Text(L"当前已是最新版本 (v", L"VisPick is up to date (v") +
                             config_.currentVersion.FormatWide() + L")。",
                         false, true);
        }
        if (config_.autoUpdateEnabled) { ScheduleNextTimer(effectiveIntervalSec_); }
        break;

    case FetchStatus::UpdateAvailableNoAuto:
        state_ = UpdateState::Available;
        availableVersion_ = res.latestVersion;
        LogInfo(L"update_available_no_auto version=" + res.latestVersion.FormatWide());
        if (config_.autoUpdateEnabled) {
            const std::int64_t prevRateLimit = stateData_.rateLimitResetUtcSec;
            if (runtime_.loadState) {
                if (auto loaded = runtime_.loadState(config_.stateFilePath)) { stateData_ = std::move(*loaded); }
            }
            stateData_.rateLimitResetUtcSec = std::max(stateData_.rateLimitResetUtcSec, prevRateLimit);
            const std::int64_t nowUtc = runtime_.nowUtcSec ? runtime_.nowUtcSec() : 0;
            if (stateData_.rateLimitResetUtcSec > nowUtc) {
                ScheduleNextTimer(stateData_.rateLimitResetUtcSec - nowUtc);
            } else {
                if (manual) {
                    NotifyManual(Text(L"发现新版本 v", L"New version v") + res.latestVersion.FormatWide() +
                                     Text(L"，即将开始自动更新。", L" is available. Starting automatic update."),
                                 false, false);
                }
                LaunchFetchAsync(true, manual);
            }
        } else if (manual) {
            NotifyManual(Text(L"发现新版本 v", L"New version v") + res.latestVersion.FormatWide() +
                             Text(L"，自动更新已关闭。", L" is available. Auto-update is turned off."),
                         false, true);
        }
        break;

    case FetchStatus::Staged:
        if (!config_.autoUpdateEnabled) {
            if (runtime_.deleteStagedFile) { runtime_.deleteStagedFile(config_.executablePath, res.stagedFileName); }
            state_ = UpdateState::Available;
            availableVersion_ = res.latestVersion;
            break;
        }
        DiscardStagedArtifact();
        stagedVersion_ = res.latestVersion;
        availableVersion_ = res.latestVersion;
        stagedFileName_ = res.stagedFileName;
        stagedSha256_ = res.expectedSha256;
        stagedIdentity_ = res.stagedIdentity;
        lastStagedManual_ = manual;
        state_ = UpdateState::WaitingIdle;
        LogInfo(L"update_staged version=" + res.latestVersion.FormatWide());
        if (manual) {
            const bool canApply = callbacks_.canApplyNow && callbacks_.canApplyNow();
            // Scheme A: if busy, inform user; if idle (immediate switch), avoid redundant toast.
            if (!canApply) {
                NotifyManual(Text(L"已下载新版本 v", L"Downloaded VisPick v") + res.latestVersion.FormatWide() +
                                 Text(L"，将在空闲时自动更新。", L"; it will apply automatically when idle."),
                             false, false);
            }
        }
        if (callbacks_.onStagedReady) { callbacks_.onStagedReady(manual); }
        break;

    case FetchStatus::Blocked:
        state_ = UpdateState::Idle;
        LogWarning(L"update_blocked version=" + res.latestVersion.FormatWide());
        if (manual) {
            NotifyManual(Text(L"新版本 v", L"Version v") + res.latestVersion.FormatWide() +
                             Text(L" 此前更新失败已被跳过。", L" previously failed to apply and is skipped."),
                         true, true);
        }
        if (config_.autoUpdateEnabled) { ScheduleNextTimer(effectiveIntervalSec_); }
        break;

    case FetchStatus::RateLimited:
        state_ = UpdateState::Failed;
        LogWarning(L"update_rate_limited status=" + std::to_wstring(res.httpStatus));
        if (manual) {
            NotifyManual(Text(L"检查更新触发 GitHub 频率限制，请稍后重试。",
                              L"Update check was rate-limited by GitHub. Please try again later."),
                         true, true);
        }
        if (config_.autoUpdateEnabled) {
            const std::int64_t nowUtc = runtime_.nowUtcSec ? runtime_.nowUtcSec() : 0;
            const std::int64_t waitSec =
                (res.rateLimitResetUtcSec > nowUtc) ? (res.rateLimitResetUtcSec - nowUtc) : ComputeBackoffSeconds(1);
            ScheduleNextTimer(waitSec);
        }
        break;

    case FetchStatus::TargetNotWritable:
        state_ = UpdateState::Failed;
        LogWarning(L"update_target_not_writable err=" + std::to_wstring(res.win32Error));
        if (manual) {
            NotifyManual(Text(L"程序目录不可写或程序文件为只读，无法自动更新。",
                              L"Cannot auto-update: executable or folder is read-only or not writable."),
                         true, true);
        }
        if (config_.autoUpdateEnabled) { ScheduleNextTimer(effectiveIntervalSec_); }
        break;

    case FetchStatus::Cancelled:
        state_ = UpdateState::Idle;
        LogInfo(L"update_fetch_cancelled");
        break;

    case FetchStatus::NetworkError:
    case FetchStatus::MetadataError:
    case FetchStatus::HashMismatch:
    case FetchStatus::PeVerifyFailed:
    case FetchStatus::InternalError:
    default:
        state_ = UpdateState::Failed;
        LogWarning(L"update_fetch_failed status=" + std::to_wstring(static_cast<std::uint32_t>(res.status)) +
                   L" http=" + std::to_wstring(res.httpStatus));
        if (manual) {
            const std::wstring msg =
                (res.status == FetchStatus::HashMismatch || res.status == FetchStatus::PeVerifyFailed)
                    ? Text(L"更新校验失败，已放弃本次更新。", L"Update verification failed; update discarded.")
                    : Text(L"检查或下载更新失败，请检查网络连接后重试。",
                           L"Failed to check or download update. Please check your network and try again.");
            NotifyManual(msg, true, true);
        }
        if (config_.autoUpdateEnabled) {
            ScheduleNextTimer(ComputeBackoffSeconds(std::max<std::uint32_t>(1u, res.failCount)));
        }
        break;
    }
}

void UpdateController::Cancel() {
    cancelled_ = true;
    interruptedFetchPending_ = false;
    ++generation_;
    if (callbacks_.killScheduleTimer) { callbacks_.killScheduleTimer(); }
    {
        std::lock_guard<std::mutex> lock(fetchMutex_);
        if (fetchHandleActive_ && runtime_.cancelFetch) { runtime_.cancelFetch(activeFetch_); }
    }
    JoinFetchWaiter();
    DiscardUnconsumedCompletedStaged(fetchMutex_, completedFetch_, runtime_, config_.executablePath);
    if (handoffArmed_) { AbortHandoff(); }
    DiscardStagedArtifact();
    state_ = UpdateState::Idle;
}

bool UpdateController::ArmHandoff(SingleInstance& singleInstance, const std::filesystem::path& configPath,
                                  const std::filesystem::path& explicitConfigPath, const bool performanceLogging) {
    if (cancelled_ || state_ != UpdateState::WaitingIdle || !stagedVersion_.has_value() || stagedFileName_.empty() ||
        !runtime_.armHandoff) {
        return false;
    }

    HandoffArmParams params;
    params.singleInstance = &singleInstance;
    params.oldVersion = config_.currentVersion;
    params.targetVersion = *stagedVersion_;
    params.performanceLogging = performanceLogging;
    params.executablePath = config_.executablePath;
    params.configPath = configPath;
    params.explicitConfigPath = explicitConfigPath;
    params.stateFilePath = config_.stateFilePath;
    params.stagedName = stagedFileName_;
    params.newExeSha256 = stagedSha256_;
    params.stagedIdentity = stagedIdentity_;

    ArmedHandoffHandle handle{};
    std::wstring error;
    if (!runtime_.armHandoff(params, handle, error)) {
        LogWarning(L"update_arm_handoff_failed " + error);
        const bool wasManual = lastStagedManual_;
        DiscardStagedArtifact();
        state_ = UpdateState::Failed;
        if (wasManual) {
            NotifyManual(Text(L"无法启动更新替换程序，已取消本次更新。",
                              L"Unable to launch the update helper; update cancelled."),
                         true, true);
        }
        if (config_.autoUpdateEnabled) { ScheduleNextTimer(ComputeBackoffSeconds(1)); }
        return false;
    }

    armedHandoff_ = std::move(handle);
    handoffArmed_ = true;
    state_ = UpdateState::HandingOff;
    return true;
}

bool UpdateController::CommitHandoffGo() noexcept {
    if (!handoffArmed_ || !runtime_.sendGo) { return false; }
    handoffArmed_ = false;
    bool sent = false;
    try {
        sent = runtime_.sendGo(armedHandoff_);
    } catch (...) { sent = false; }
    if (sent) {
        // Apply now owns stagedFileName_; do not delete it from Resident destructor.
        stagedFileName_.clear();
        return true;
    }
    try {
        LogWarning(L"update_commit_handoff_go_failed");
        DiscardStagedArtifact();
        state_ = UpdateState::Failed;
        if (config_.autoUpdateEnabled && !cancelled_) { ScheduleNextTimer(ComputeBackoffSeconds(1)); }
    } catch (...) { state_ = UpdateState::Failed; }
    return false;
}

void UpdateController::AbortHandoff() noexcept {
    if (!handoffArmed_) { return; }
    handoffArmed_ = false;
    if (runtime_.sendAbortAndCleanup) { runtime_.sendAbortAndCleanup(armedHandoff_); }
    if (!cancelled_ && !stagedFileName_.empty()) {
        state_ = UpdateState::WaitingIdle;
    } else {
        state_ = UpdateState::Idle;
    }
}

UpdateState UpdateController::State() const noexcept {
    return state_;
}

std::uint64_t UpdateController::Generation() const noexcept {
    return generation_;
}

bool UpdateController::WaitingForIdle() const noexcept {
    return state_ == UpdateState::WaitingIdle && stagedVersion_.has_value() && !stagedFileName_.empty();
}

bool UpdateController::LastStagedWasManual() const noexcept {
    return lastStagedManual_;
}

std::optional<SemVer> UpdateController::TargetVersion() const noexcept {
    if (stagedVersion_.has_value()) { return stagedVersion_; }
    return availableVersion_;
}

std::wstring UpdateController::CheckUpdateMenuLabel(const bool english) const {
    switch (state_) {
    case UpdateState::Checking:
    case UpdateState::Fetching:
        return english ? L"Checking for updates..." : L"正在检查更新…";
    case UpdateState::WaitingIdle:
        if (stagedVersion_.has_value()) {
            return english ? (L"Update " + stagedVersion_->FormatWide() + L" ready (waiting for idle)")
                           : (L"新版本 " + stagedVersion_->FormatWide() + L" 就绪（等待空闲更新）");
        }
        return {};
    case UpdateState::Available:
        if (availableVersion_.has_value()) {
            return english ? (L"Update available: " + availableVersion_->FormatWide())
                           : (L"发现新版本 " + availableVersion_->FormatWide());
        }
        return {};
    default:
        return {};
    }
}

void UpdateController::JoinFetchWaiter() noexcept {
    if (fetchWaiter_.joinable()) { fetchWaiter_.join(); }
}

void UpdateController::ScheduleNextTimer(const std::int64_t delaySec) {
    if (!callbacks_.setScheduleTimer || cancelled_ || !config_.autoUpdateEnabled) { return; }
    callbacks_.setScheduleTimer(ClampTimerMs(delaySec, config_.timerSliceMs));
}

void UpdateController::DiscardStagedArtifact() noexcept {
    if (!stagedFileName_.empty() && runtime_.deleteStagedFile) {
        runtime_.deleteStagedFile(config_.executablePath, stagedFileName_);
    }
    stagedFileName_.clear();
    stagedVersion_.reset();
    stagedSha256_.fill(0u);
    stagedIdentity_ = {};
    lastStagedManual_ = false;
}

std::wstring UpdateController::Text(const wchar_t* chinese, const wchar_t* english) const {
    const bool useEnglish = callbacks_.isEnglish && callbacks_.isEnglish();
    return useEnglish ? english : chinese;
}

void UpdateController::LogInfo(std::wstring_view message) const {
    if (callbacks_.log) { callbacks_.log(LogLevel::Info, message); }
}

void UpdateController::LogWarning(std::wstring_view message) const {
    if (callbacks_.log) { callbacks_.log(LogLevel::Warning, message); }
}

void UpdateController::NotifyManual(std::wstring_view message, bool warning, bool terminal) const {
    if (callbacks_.notifyManual) { callbacks_.notifyManual(message, warning, terminal); }
}

#else // !_M_X64 (x86 compile-time no-op stub: zero update execution & zero extra imports)

UpdateController::UpdateController(UpdateControllerConfig, UpdateRuntime, UpdateControllerCallbacks) {}
UpdateController::~UpdateController() = default;
void UpdateController::Start() {}
void UpdateController::SetAutoUpdateEnabled(bool) {}
void UpdateController::OnScheduleTimer() {}
void UpdateController::RequestManualCheck(bool) {}
void UpdateController::OnFetchCompleted() {}
void UpdateController::Cancel() {}
bool UpdateController::ArmHandoff(SingleInstance&, const std::filesystem::path&, const std::filesystem::path&, bool) {
    return false;
}
bool UpdateController::CommitHandoffGo() noexcept {
    return false;
}
void UpdateController::AbortHandoff() noexcept {}
UpdateState UpdateController::State() const noexcept {
    return UpdateState::Idle;
}
std::uint64_t UpdateController::Generation() const noexcept {
    return 0;
}
bool UpdateController::WaitingForIdle() const noexcept {
    return false;
}
bool UpdateController::LastStagedWasManual() const noexcept {
    return false;
}
std::optional<SemVer> UpdateController::TargetVersion() const noexcept {
    return std::nullopt;
}
std::wstring UpdateController::CheckUpdateMenuLabel(bool) const {
    return {};
}

#endif

} // namespace vispick::update
