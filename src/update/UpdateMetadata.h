#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace vispick::update {

inline constexpr std::string_view kRepoOwner = "1031193940";
inline constexpr std::string_view kRepoName = "VisPicker";
inline constexpr std::size_t kMaxReleaseJsonBytes = 2u * 1024u * 1024u;
inline constexpr std::size_t kMaxReleaseBodyBytes = 512u * 1024u;
inline constexpr std::size_t kMaxJsonDepth = 16u;
inline constexpr std::size_t kMaxReleaseAssets = 64u;
inline constexpr std::uint64_t kMaxDownloadExeBytes = 8u * 1024u * 1024u;
inline constexpr std::uint64_t kMaxSha256AssetBytes = 1024u;
inline constexpr std::size_t kMaxCdnRedirects = 3u;
inline constexpr std::size_t kMaxUrlLength = 4096u;
inline constexpr std::int64_t kStartupCheckDelaySec = 60;
inline constexpr std::int64_t kCheckIntervalSec = 6 * 3600;
inline constexpr std::int64_t kResumeCheckDelaySec = 30;
inline constexpr std::int64_t kSleepJumpThresholdSec = 300;
inline constexpr std::int64_t kMaxBackoffSec = 24 * 3600;

struct SemVer {
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint16_t patch = 0;

    [[nodiscard]] constexpr auto operator<=>(const SemVer&) const noexcept = default;
    [[nodiscard]] constexpr bool operator==(const SemVer&) const noexcept = default;

    [[nodiscard]] std::string Format() const;
    [[nodiscard]] std::wstring FormatWide() const;
    [[nodiscard]] std::string FormatTag() const;
};

[[nodiscard]] std::optional<SemVer> ParseVersion(std::string_view text) noexcept;
[[nodiscard]] std::optional<SemVer> ParseReleaseTag(std::string_view tag) noexcept;

enum class UrlStage {
    ApiMetadata,
    AssetEntry,
    CdnRedirect,
};

struct ParsedUrl {
    std::string host;
    std::string pathAndQuery;
    std::uint16_t port = 443;
    bool isHttps = true;

    [[nodiscard]] bool operator==(const ParsedUrl&) const = default;
};

struct UrlPolicyOptions {
    bool allowLoopbackHttp = false;
};

[[nodiscard]] std::string BuildApiMetadataUrl();
[[nodiscard]] std::string BuildExpectedExeFilename(SemVer version);
[[nodiscard]] std::string BuildExpectedSha256Filename(SemVer version);
[[nodiscard]] std::string BuildExpectedDownloadUrl(SemVer version);
[[nodiscard]] std::string BuildExpectedCompanionSha256Url(SemVer version);

[[nodiscard]] std::optional<ParsedUrl> ParseApiMetadataUrl(std::string_view url, const UrlPolicyOptions& options = {});
[[nodiscard]] std::optional<ParsedUrl> ParseAssetEntryUrl(std::string_view url, SemVer version,
                                                          const UrlPolicyOptions& options = {});
[[nodiscard]] std::optional<ParsedUrl> ParseCompanionSha256Url(std::string_view url, SemVer version,
                                                               const UrlPolicyOptions& options = {});
[[nodiscard]] std::optional<ParsedUrl> ParseCdnRedirectUrl(std::string_view url, const UrlPolicyOptions& options = {});
[[nodiscard]] std::optional<ParsedUrl> ValidateRedirect(UrlStage currentStage, std::size_t redirectsCompleted,
                                                        std::string_view locationUrl,
                                                        const UrlPolicyOptions& options = {});

enum class ReleaseParseError {
    None = 0,
    PayloadTooLarge,
    InvalidJson,
    NestingTooDeep,
    DuplicateKey,
    TooManyAssets,
    BodyTooLarge,
    InvalidFieldType,
    MissingRequiredField,
    DraftOrPrerelease,
    InvalidVersionTag,
    InvalidBodyEncoding,
    MissingAttachmentSection,
    DuplicateAttachmentSection,
    InvalidAttachmentSection,
    MissingExeAsset,
    DuplicateExeAsset,
    InvalidExeAsset,
    SizeMismatch,
    SizeOutOfRange,
    InvalidDownloadUrl,
    InvalidDigestFormat,
    DigestMismatch,
    InvalidCompanionAsset,
};

struct ReleaseAssetInfo {
    std::uint64_t id = 0;
    std::string name;
    std::uint64_t size = 0;
    std::string apiUrl;
    std::string browserDownloadUrl;
    std::string digestSha256;
};

struct ReleaseMetadata {
    SemVer version;
    std::string tagName;
    std::string expectedSha256;
    std::uint64_t expectedSize = 0;
    bool digestVerified = false;
    ReleaseAssetInfo exeAsset;
    std::optional<ReleaseAssetInfo> companionSha256Asset;
};

struct ReleaseParseResult {
    ReleaseParseError error = ReleaseParseError::None;
    std::string message;
    std::optional<ReleaseMetadata> release;

    [[nodiscard]] bool Ok() const noexcept { return error == ReleaseParseError::None && release.has_value(); }
};

[[nodiscard]] ReleaseParseResult ParseLatestReleaseJson(std::string_view jsonBytes,
                                                        const UrlPolicyOptions& urlOptions = {});
[[nodiscard]] std::optional<std::string> ParseSha256Asset(std::string_view text, std::string_view expectedFilename);
[[nodiscard]] bool VerifySha256Asset(std::string_view text, std::string_view expectedFilename,
                                     std::string_view expectedSha256Lower);

struct UpdateStateData {
    std::string etag;
    std::string cachedLatestVersion;
    std::int64_t lastCheckUtcSec = 0;
    std::int64_t rateLimitResetUtcSec = 0;
    std::int64_t backoffUntilUtcSec = 0;
    std::string blockedVersion;
    std::string blockedSha256;
    std::uint32_t failCount = 0;

    [[nodiscard]] bool operator==(const UpdateStateData&) const = default;
};

[[nodiscard]] bool IsValidEtag(std::string_view etag) noexcept;
[[nodiscard]] std::string SerializeUpdateState(const UpdateStateData& state);
[[nodiscard]] std::optional<UpdateStateData> ParseUpdateState(std::string_view text);

enum class ScheduleReason {
    Due = 0,
    InvalidClock,
    StartupDelay,
    RateLimited,
    Backoff,
    ResumeDelay,
    IntervalNotElapsed,
};

struct ScheduleContext {
    std::int64_t nowUtcSec = 0;
    std::int64_t uptimeSec = 0;
    std::optional<std::int64_t> secondsSinceWake;
    bool manualTrigger = false;
};

struct ScheduleDecision {
    bool shouldCheck = false;
    std::int64_t nextCheckDelaySec = 0;
    ScheduleReason reason = ScheduleReason::Due;
};

[[nodiscard]] bool ShouldSendEtag(const UpdateStateData& state, SemVer currentVersion) noexcept;
[[nodiscard]] bool IsUpdateBlocked(const UpdateStateData& state, SemVer candidateVersion,
                                   std::string_view candidateSha256Lower = {}) noexcept;
[[nodiscard]] std::int64_t ComputeBackoffSeconds(std::uint32_t failCount) noexcept;
[[nodiscard]] std::int64_t ComputeRateLimitResetUtcSec(int httpStatus, std::int64_t nowUtcSec,
                                                       std::optional<std::int64_t> retryAfterSec,
                                                       std::optional<std::int64_t> rateLimitResetHeaderUtcSec,
                                                       std::uint32_t failCount) noexcept;
[[nodiscard]] bool DetectSystemWakeJump(std::int64_t wallDeltaSec, std::int64_t activeDeltaSec,
                                        std::int64_t thresholdSec = kSleepJumpThresholdSec) noexcept;
[[nodiscard]] ScheduleDecision EvaluateCheckSchedule(const UpdateStateData& state,
                                                     const ScheduleContext& context) noexcept;

void RecordCheckSuccess(UpdateStateData& state, std::int64_t nowUtcSec, std::string_view etag, SemVer latestVersion);
void RecordCheckNotModified(UpdateStateData& state, std::int64_t nowUtcSec, std::string_view etag = {});
void RecordCheckFailure(UpdateStateData& state, std::int64_t nowUtcSec, int httpStatus,
                        std::optional<std::int64_t> retryAfterSec = std::nullopt,
                        std::optional<std::int64_t> rateLimitResetHeaderUtcSec = std::nullopt);
void RecordBlockedUpdate(UpdateStateData& state, SemVer version, std::string_view sha256Lower);

} // namespace vispick::update
