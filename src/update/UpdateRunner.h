#pragma once

#include "core/AppCommand.h"
#include "platform/SingleInstance.h"
#include "update/UpdateMetadata.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace vispick::update {

// ============================================================================
// Pure validation helpers (shared by runtime and cross-arch unit tests)
// ============================================================================

inline constexpr std::uint32_t kHandoffFrameMagic = 0x56505548u; // "VPUH"
inline constexpr std::uint16_t kHandoffFrameVersion = 1u;
inline constexpr std::uint32_t kMaxHandoffPayloadBytes = 256u * 1024u;

inline constexpr std::uint32_t kFetchFrameMagic = 0x56505546u; // "VPUF"
inline constexpr std::uint16_t kFetchFrameVersion = 1u;
inline constexpr std::uint32_t kMaxFetchPayloadBytes = 256u * 1024u;

inline constexpr std::uint32_t kTxnRecordMagic = 0x54585056u; // "VPTX"
inline constexpr std::uint16_t kTxnFormatVersion = 1u;
inline constexpr std::uint16_t kTxnRecordBytes = 2048u;
inline constexpr std::size_t kTxnHashedBytes = 2016u;
inline constexpr std::size_t kMaxQueuedTakeoverCommands = 64u;

[[nodiscard]] inline bool IsValidUtf16(std::wstring_view text) noexcept {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const wchar_t ch = text[i];
        if (ch == L'\0') { return false; }
        if (ch >= 0xD800u && ch <= 0xDBFFu) {
            if (++i == text.size() || text[i] < 0xDC00u || text[i] > 0xDFFFu) { return false; }
        } else if (ch >= 0xDC00u && ch <= 0xDFFFu) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool IsValidBareRelativeFilename(std::wstring_view name) noexcept {
    if (name.empty() || name.size() > 127u || !IsValidUtf16(name)) { return false; }
    if (name == L"." || name == L"..") { return false; }
    if (name.back() == L'.' || name.back() == L' ') { return false; }
    for (const wchar_t ch : name) {
        if (ch < 0x20u || ch == L'/' || ch == L'\\' || ch == L':' || ch == L'*' || ch == L'?' || ch == L'"' ||
            ch == L'<' || ch == L'>' || ch == L'|') {
            return false;
        }
    }
    // Reject Windows reserved device names (with or without extension).
    const std::size_t dot = name.find(L'.');
    std::wstring_view stem = (dot == std::wstring_view::npos) ? name : name.substr(0u, dot);
    while (!stem.empty() && stem.back() == L' ') { stem.remove_suffix(1u); }
    if (stem.size() >= 3u && stem.size() <= 6u) {
        std::wstring upper;
        upper.reserve(stem.size());
        for (const wchar_t ch : stem) {
            upper.push_back((ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - (L'a' - L'A')) : ch);
        }
        if (upper == L"CON" || upper == L"PRN" || upper == L"AUX" || upper == L"NUL" || upper == L"CLOCK$" ||
            upper == L"CONIN$" || upper == L"CONOUT$") {
            return false;
        }
        if (upper.size() == 4u && (upper.starts_with(L"COM") || upper.starts_with(L"LPT")) && upper[3] >= L'1' &&
            upper[3] <= L'9') {
            return false;
        }
    }
    return true;
}

inline constexpr std::size_t kMaxUpdateExecutableNameChars = 111u;

[[nodiscard]] inline bool IsSupportedUpdateExecutableName(std::wstring_view name) noexcept {
    return IsValidBareRelativeFilename(name) && name.size() <= kMaxUpdateExecutableNameChars;
}

[[nodiscard]] inline bool CaseInsensitiveFilenameEqual(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size() || a.size() > static_cast<std::size_t>(INT_MAX)) { return false; }
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) ==
           CSTR_EQUAL;
}

[[nodiscard]] inline std::wstring TxnFilenameForExecutable(std::wstring_view exeFilename) {
    return L"." + std::wstring(exeFilename) + L".update.txn";
}

[[nodiscard]] inline std::wstring TxnTempFilenameForExecutable(std::wstring_view exeFilename) {
    return L"." + std::wstring(exeFilename) + L".update.txn.tmp";
}

[[nodiscard]] inline std::wstring FormatHandleHex(HANDLE handle) {
    constexpr wchar_t kHex[] = L"0123456789abcdef";
    const auto value = reinterpret_cast<std::uintptr_t>(handle);
    std::wstring out;
    out.reserve(sizeof(std::uintptr_t) * 2u);
    bool started = false;
    for (int shift = static_cast<int>(sizeof(std::uintptr_t) * 8u) - 4; shift >= 0; shift -= 4) {
        const auto nibble = static_cast<unsigned>((value >> static_cast<unsigned>(shift)) & 0xFu);
        if (nibble != 0u || started || shift == 0) {
            started = true;
            out.push_back(kHex[nibble]);
        }
    }
    return out;
}

[[nodiscard]] inline std::optional<HANDLE> ParseHandleHex(std::wstring_view text) noexcept {
    if (text.empty() || text.size() > sizeof(std::uintptr_t) * 2u) { return std::nullopt; }
    std::uintptr_t value = 0;
    for (const wchar_t ch : text) {
        unsigned digit = 0;
        if (ch >= L'0' && ch <= L'9') {
            digit = static_cast<unsigned>(ch - L'0');
        } else if (ch >= L'a' && ch <= L'f') {
            digit = 10u + static_cast<unsigned>(ch - L'a');
        } else if (ch >= L'A' && ch <= L'F') {
            digit = 10u + static_cast<unsigned>(ch - L'A');
        } else {
            return std::nullopt;
        }
        value = (value << 4u) | digit;
    }
    const auto handle = reinterpret_cast<HANDLE>(value);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) { return std::nullopt; }
    return handle;
}

[[nodiscard]] inline std::int64_t FileTimeToUtcSeconds(FILETIME ft) noexcept {
    constexpr std::uint64_t kUnixEpochTicks = 116444736000000000ULL;
    const std::uint64_t ticks =
        (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32u) | static_cast<std::uint64_t>(ft.dwLowDateTime);
    if (ticks < kUnixEpochTicks) { return 0; }
    return static_cast<std::int64_t>((ticks - kUnixEpochTicks) / 10000000ULL);
}

[[nodiscard]] inline std::int64_t CurrentUtcSeconds() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return FileTimeToUtcSeconds(ft);
}

[[nodiscard]] inline bool IsNonZeroNonce(const std::array<std::uint8_t, 16>& nonce) noexcept {
    return std::any_of(nonce.begin(), nonce.end(), [](std::uint8_t b) { return b != 0u; });
}

// ============================================================================
// 32B Unified Pipe Frame Header (type 1..8)
// ============================================================================

enum class HandoffFrameType : std::uint16_t {
    OldToApplyInit = 1,
    ApplyToOldArmed = 2,
    OldToApplyGo = 3,
    OldToApplyAbort = 4,
    ApplyToNewInit = 5,
    NewToApplyReady = 6,
    ApplyToNewTakeover = 7,
    NewToApplyAck = 8,
};

struct HandoffFrameHeader {
    std::uint32_t magic = kHandoffFrameMagic;
    std::uint16_t version = kHandoffFrameVersion;
    std::uint16_t type = 0;
    std::uint32_t payloadBytes = 0;
    std::uint32_t sequence = 0;
    std::array<std::uint8_t, 16> nonce{};
};
static_assert(sizeof(HandoffFrameHeader) == 32u);
static_assert(std::is_trivially_copyable_v<HandoffFrameHeader>);

[[nodiscard]] inline bool IsValidHandoffFrameType(std::uint16_t type) noexcept {
    return type >= static_cast<std::uint16_t>(HandoffFrameType::OldToApplyInit) &&
           type <= static_cast<std::uint16_t>(HandoffFrameType::NewToApplyAck);
}

[[nodiscard]] inline bool ValidateHandoffFrameHeader(const HandoffFrameHeader& header,
                                                     std::optional<HandoffFrameType> expectedType = std::nullopt,
                                                     std::optional<std::uint32_t> expectedSequence = std::nullopt,
                                                     const std::array<std::uint8_t, 16>* expectedNonce = nullptr,
                                                     std::uint32_t maxPayloadBytes = kMaxHandoffPayloadBytes) noexcept {
    if (header.magic != kHandoffFrameMagic || header.version != kHandoffFrameVersion) { return false; }
    if (!IsValidHandoffFrameType(header.type)) { return false; }
    if (header.payloadBytes > maxPayloadBytes) { return false; }
    if (header.sequence == 0u || !IsNonZeroNonce(header.nonce)) { return false; }
    if (expectedType.has_value() && header.type != static_cast<std::uint16_t>(*expectedType)) { return false; }
    if (expectedSequence.has_value() && header.sequence != *expectedSequence) { return false; }
    if (expectedNonce != nullptr && header.nonce != *expectedNonce) { return false; }
    return true;
}

[[nodiscard]] inline std::vector<std::uint8_t> EncodeHandoffFrame(HandoffFrameType type, std::uint32_t sequence,
                                                                  const std::array<std::uint8_t, 16>& nonce,
                                                                  std::span<const std::uint8_t> payload) {
    if (payload.size() > kMaxHandoffPayloadBytes || sequence == 0u || !IsNonZeroNonce(nonce)) { return {}; }
    HandoffFrameHeader header{};
    header.magic = kHandoffFrameMagic;
    header.version = kHandoffFrameVersion;
    header.type = static_cast<std::uint16_t>(type);
    header.payloadBytes = static_cast<std::uint32_t>(payload.size());
    header.sequence = sequence;
    header.nonce = nonce;
    std::vector<std::uint8_t> out(sizeof(HandoffFrameHeader) + payload.size());
    std::memcpy(out.data(), &header, sizeof(header));
    if (!payload.empty()) { std::memcpy(out.data() + sizeof(header), payload.data(), payload.size()); }
    return out;
}

[[nodiscard]] inline bool DecodeHandoffFrame(std::span<const std::uint8_t> raw, HandoffFrameHeader& outHeader,
                                             std::vector<std::uint8_t>& outPayload,
                                             std::optional<HandoffFrameType> expectedType = std::nullopt,
                                             std::optional<std::uint32_t> expectedSequence = std::nullopt,
                                             const std::array<std::uint8_t, 16>* expectedNonce = nullptr,
                                             std::uint32_t maxPayloadBytes = kMaxHandoffPayloadBytes) {
    outHeader = {};
    outPayload.clear();
    if (raw.size() < sizeof(HandoffFrameHeader)) { return false; }
    std::memcpy(&outHeader, raw.data(), sizeof(HandoffFrameHeader));
    if (!ValidateHandoffFrameHeader(outHeader, expectedType, expectedSequence, expectedNonce, maxPayloadBytes)) {
        return false;
    }
    if (raw.size() != sizeof(HandoffFrameHeader) + static_cast<std::size_t>(outHeader.payloadBytes)) { return false; }
    outPayload.assign(raw.begin() + sizeof(HandoffFrameHeader), raw.end());
    return true;
}

enum class FetchFrameType : std::uint16_t {
    Request = 1,
    Result = 2,
};

struct FetchFrameHeader {
    std::uint32_t magic = kFetchFrameMagic;
    std::uint16_t version = kFetchFrameVersion;
    std::uint16_t type = 0;
    std::uint32_t payloadBytes = 0;
    std::uint32_t sequence = 0;
    std::array<std::uint8_t, 16> nonce{};
};
static_assert(sizeof(FetchFrameHeader) == 32u);
static_assert(std::is_trivially_copyable_v<FetchFrameHeader>);

[[nodiscard]] inline bool
ValidateFetchFrameHeader(const FetchFrameHeader& header, FetchFrameType expectedType, std::uint32_t expectedSequence,
                         const std::array<std::uint8_t, 16>* expectedNonce = nullptr) noexcept {
    if (header.magic != kFetchFrameMagic || header.version != kFetchFrameVersion) { return false; }
    if (header.type != static_cast<std::uint16_t>(expectedType)) { return false; }
    if (header.payloadBytes > kMaxFetchPayloadBytes || header.sequence != expectedSequence) { return false; }
    if (!IsNonZeroNonce(header.nonce)) { return false; }
    if (expectedNonce != nullptr && header.nonce != *expectedNonce) { return false; }
    return true;
}

// ============================================================================
// 2048B Fixed-Length Transaction Record (.txn)
// ============================================================================

enum class TxnPhase : std::uint32_t {
    Prepared = 1,
    Replaced = 2,
    Starting = 3,
    Committed = 4,
    RollingBack = 5,
    RolledBack = 6,
};

struct FileIdentity {
    std::uint32_t volumeSerial = 0;
    std::uint32_t fileIndexHigh = 0;
    std::uint32_t fileIndexLow = 0;
    std::uint32_t valid = 0;
    std::uint64_t fileSize = 0;
    std::uint64_t lastWriteTime = 0;

    [[nodiscard]] bool operator==(const FileIdentity&) const noexcept = default;
};
static_assert(sizeof(FileIdentity) == 32u);
static_assert(std::is_trivially_copyable_v<FileIdentity>);

[[nodiscard]] inline bool SameFileObject(const FileIdentity& a, const FileIdentity& b) noexcept {
    return a.valid != 0u && b.valid != 0u && a.volumeSerial == b.volumeSerial && a.fileIndexHigh == b.fileIndexHigh &&
           a.fileIndexLow == b.fileIndexLow;
}

struct UpdateTxnRecord {
    std::uint32_t magic = kTxnRecordMagic;
    std::uint16_t formatVersion = kTxnFormatVersion;
    std::uint16_t recordBytes = kTxnRecordBytes;
    std::uint32_t phase = 0;
    std::uint32_t sequence = 0;
    std::array<std::uint8_t, 16> sessionNonce{};
    std::int64_t createdUtcSec = 0;
    std::int64_t updatedUtcSec = 0;
    std::array<std::uint8_t, 32> oldExeSha256{};
    std::array<std::uint8_t, 32> newExeSha256{};
    std::array<std::uint8_t, 64> reservedSig{}; // Reserved all-zero for V2 signatures.
    std::array<char, 16> oldVersion{};
    std::array<char, 16> targetVersion{};
    FileIdentity targetId{};
    FileIdentity stagedId{};
    FileIdentity backupId{};
    FileIdentity applyCopyId{};
    std::array<wchar_t, 128> targetName{};
    std::array<wchar_t, 128> stagedName{};
    std::array<wchar_t, 128> backupName{};
    std::array<wchar_t, 128> applyCopyName{};
    std::uint32_t applyPid = 0;
    std::uint32_t newPid = 0;
    std::uint32_t lastWin32Error = 0;
    std::uint32_t rollbackAttempts = 0;
    std::array<std::uint8_t, 640> padding{};
    std::array<std::uint8_t, 32> recordSha256{};
};
static_assert(sizeof(UpdateTxnRecord) == kTxnRecordBytes);
static_assert(offsetof(UpdateTxnRecord, recordSha256) == kTxnHashedBytes);
static_assert(std::is_trivially_copyable_v<UpdateTxnRecord>);

using TxnSha256Fn = bool (*)(std::span<const std::uint8_t>, std::array<std::uint8_t, 32>&) noexcept;

[[nodiscard]] inline bool IsValidTxnPhase(std::uint32_t phase) noexcept {
    return phase >= static_cast<std::uint32_t>(TxnPhase::Prepared) &&
           phase <= static_cast<std::uint32_t>(TxnPhase::RolledBack);
}

[[nodiscard]] inline bool CanTransitionTxnPhase(TxnPhase from, TxnPhase to) noexcept {
    switch (from) {
    case TxnPhase::Prepared:
        return to == TxnPhase::Replaced || to == TxnPhase::RolledBack;
    case TxnPhase::Replaced:
        return to == TxnPhase::Starting || to == TxnPhase::RollingBack;
    case TxnPhase::Starting:
        return to == TxnPhase::Committed || to == TxnPhase::RollingBack;
    case TxnPhase::RollingBack:
        return to == TxnPhase::RolledBack;
    case TxnPhase::Committed:
    case TxnPhase::RolledBack:
        return false;
    }
    return false;
}

template <std::size_t N>
[[nodiscard]] inline bool SetFixedAscii(std::array<char, N>& dst, std::string_view src) noexcept {
    dst.fill('\0');
    if (src.empty() || src.size() >= N) { return false; }
    for (std::size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '\0') {
            dst.fill('\0');
            return false;
        }
        dst[i] = src[i];
    }
    return true;
}

template <std::size_t N>
[[nodiscard]] inline std::optional<std::string_view> ReadFixedAscii(const std::array<char, N>& src) noexcept {
    std::size_t len = 0;
    while (len < N && src[len] != '\0') { ++len; }
    if (len == 0u || len == N) { return std::nullopt; }
    for (std::size_t i = len; i < N; ++i) {
        if (src[i] != '\0') { return std::nullopt; }
    }
    return std::string_view(src.data(), len);
}

template <std::size_t N>
[[nodiscard]] inline bool SetFixedBareFilename(std::array<wchar_t, N>& dst, std::wstring_view src) noexcept {
    dst.fill(L'\0');
    if (src.size() >= N || !IsValidBareRelativeFilename(src)) { return false; }
    for (std::size_t i = 0; i < src.size(); ++i) { dst[i] = src[i]; }
    return true;
}

template <std::size_t N>
[[nodiscard]] inline std::optional<std::wstring_view>
ReadFixedBareFilename(const std::array<wchar_t, N>& src) noexcept {
    std::size_t len = 0;
    while (len < N && src[len] != L'\0') { ++len; }
    if (len == 0u || len == N) { return std::nullopt; }
    for (std::size_t i = len; i < N; ++i) {
        if (src[i] != L'\0') { return std::nullopt; }
    }
    const std::wstring_view view(src.data(), len);
    if (!IsValidBareRelativeFilename(view)) { return std::nullopt; }
    return view;
}

[[nodiscard]] inline bool FinalizeTxnRecord(UpdateTxnRecord& record, TxnSha256Fn sha256Fn) noexcept {
    if (sha256Fn == nullptr) { return false; }
    record.magic = kTxnRecordMagic;
    record.formatVersion = kTxnFormatVersion;
    record.recordBytes = kTxnRecordBytes;
    record.reservedSig.fill(0u);
    record.padding.fill(0u);
    record.recordSha256.fill(0u);
    std::array<std::uint8_t, kTxnHashedBytes> body{};
    std::memcpy(body.data(), &record, kTxnHashedBytes);
    return sha256Fn(body, record.recordSha256);
}

[[nodiscard]] inline bool ValidateTxnRecord(const UpdateTxnRecord& record, TxnSha256Fn sha256Fn,
                                            std::wstring_view expectedTargetName = {}) noexcept {
    if (sha256Fn == nullptr) { return false; }
    if (record.magic != kTxnRecordMagic || record.formatVersion != kTxnFormatVersion ||
        record.recordBytes != kTxnRecordBytes) {
        return false;
    }
    if (!IsValidTxnPhase(record.phase) || record.sequence == 0u || !IsNonZeroNonce(record.sessionNonce)) {
        return false;
    }
    if (std::any_of(record.reservedSig.begin(), record.reservedSig.end(), [](std::uint8_t b) { return b != 0u; })) {
        return false;
    }
    const auto oldVerStr = ReadFixedAscii(record.oldVersion);
    const auto targetVerStr = ReadFixedAscii(record.targetVersion);
    if (!oldVerStr.has_value() || !targetVerStr.has_value()) { return false; }
    const auto oldVer = ParseVersion(*oldVerStr);
    const auto targetVer = ParseVersion(*targetVerStr);
    if (!oldVer.has_value() || !targetVer.has_value() || !(*oldVer < *targetVer)) { return false; }

    const auto targetName = ReadFixedBareFilename(record.targetName);
    const auto stagedName = ReadFixedBareFilename(record.stagedName);
    const auto backupName = ReadFixedBareFilename(record.backupName);
    const auto applyCopyName = ReadFixedBareFilename(record.applyCopyName);
    if (!targetName.has_value() || !stagedName.has_value() || !backupName.has_value() || !applyCopyName.has_value()) {
        return false;
    }
    if (!expectedTargetName.empty() && !CaseInsensitiveFilenameEqual(*targetName, expectedTargetName)) { return false; }
    // All 4 sibling filenames must be mutually distinct (case-insensitive on Windows).
    const std::array<std::wstring_view, 4> names{*targetName, *stagedName, *backupName, *applyCopyName};
    for (std::size_t i = 0; i < names.size(); ++i) {
        for (std::size_t j = i + 1u; j < names.size(); ++j) {
            if (CaseInsensitiveFilenameEqual(names[i], names[j])) { return false; }
        }
    }

    std::array<std::uint8_t, kTxnHashedBytes> body{};
    std::memcpy(body.data(), &record, kTxnHashedBytes);
    std::array<std::uint8_t, 32> computed{};
    if (!sha256Fn(body, computed)) { return false; }
    volatile std::uint8_t diff = 0u;
    for (std::size_t i = 0; i < 32u; ++i) {
        diff = static_cast<std::uint8_t>(diff | static_cast<std::uint8_t>(computed[i] ^ record.recordSha256[i]));
    }
    return diff == 0u;
}

// ============================================================================
// Structured Payload Types & Pure Binary Codecs
// ============================================================================

enum class FetchStatus : std::uint32_t {
    UpToDate = 0,
    UpdateAvailableNoAuto = 1,
    Staged = 2,
    Blocked = 3,
    RateLimited = 4,
    TargetNotWritable = 5,
    NetworkError = 6,
    MetadataError = 7,
    HashMismatch = 8,
    PeVerifyFailed = 9,
    Cancelled = 10,
    InternalError = 11,
};

struct FetchRequestPayload {
    SemVer currentVersion{};
    std::wstring executablePath;
    std::wstring stateFilePath;
    bool downloadAllowed = false;
    bool manualTrigger = false;
};

struct FetchResultPayload {
    FetchStatus status = FetchStatus::InternalError;
    SemVer latestVersion{};
    std::wstring stagedFileName; // Bare relative filename when status == Staged.
    std::array<std::uint8_t, 32> expectedSha256{};
    FileIdentity stagedIdentity{};
    std::int32_t httpStatus = 0;
    std::uint32_t win32Error = 0;
    std::int64_t rateLimitResetUtcSec = 0;
    std::int64_t backoffUntilUtcSec = 0;
    std::int64_t lastCheckUtcSec = 0;
    std::uint32_t failCount = 0;
    std::string detail;
};

struct OldToApplyInitPayload {
    std::uint32_t oldPid = 0;
    SemVer oldVersion{};
    SemVer targetVersion{};
    bool performanceLogging = false;
    std::wstring targetExePath;
    std::wstring configPath;
    std::wstring explicitConfigPath;
    std::wstring stateFilePath;
    std::wstring windowTitle;
    std::wstring stagedName;
    std::wstring backupName;
    std::wstring applyCopyName;
    std::array<std::uint8_t, 32> oldExeSha256{};
    std::array<std::uint8_t, 32> newExeSha256{};
};

struct ApplyToNewInitPayload {
    std::uint32_t applyPid = 0;
    SemVer oldVersion{};
    SemVer targetVersion{};
    bool performanceLogging = false;
    bool suppressAutoUpdate = false;
    std::wstring targetExePath;
    std::wstring configPath;
    std::wstring explicitConfigPath;
    std::wstring stateFilePath;
    std::wstring windowTitle;
    std::wstring applyCopyName;
    std::wstring txnFileName;
};

struct ApplyToNewTakeoverPayload {
    bool exitRequested = false;
    bool needForegroundTransfer = false;
    std::vector<LaunchOptions> commands;
};

namespace detail {

class PayloadWriter {
public:
    void WriteU8(std::uint8_t v) { buf_.push_back(v); }
    void WriteBool(bool v) { WriteU8(v ? 1u : 0u); }
    template <typename T> void WritePod(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        const std::size_t off = buf_.size();
        buf_.resize(off + sizeof(T));
        std::memcpy(buf_.data() + off, &value, sizeof(T));
    }
    void WriteSemVer(SemVer v) {
        WritePod(v.major);
        WritePod(v.minor);
        WritePod(v.patch);
    }
    [[nodiscard]] bool WriteWide(std::wstring_view text, std::size_t maxChars = 32768u) {
        if (text.size() > maxChars || !IsValidUtf16(text)) { return false; }
        WritePod(static_cast<std::uint32_t>(text.size()));
        if (!text.empty()) {
            const std::size_t off = buf_.size();
            const std::size_t bytes = text.size() * sizeof(wchar_t);
            buf_.resize(off + bytes);
            std::memcpy(buf_.data() + off, text.data(), bytes);
        }
        return true;
    }
    [[nodiscard]] bool WriteBytes(std::span<const std::uint8_t> bytes, std::size_t maxBytes = 65536u) {
        if (bytes.size() > maxBytes) { return false; }
        WritePod(static_cast<std::uint32_t>(bytes.size()));
        if (!bytes.empty()) {
            const std::size_t off = buf_.size();
            buf_.resize(off + bytes.size());
            std::memcpy(buf_.data() + off, bytes.data(), bytes.size());
        }
        return true;
    }
    [[nodiscard]] bool WriteAscii(std::string_view text, std::size_t maxBytes = 1024u) {
        if (text.size() > maxBytes) { return false; }
        for (const char ch : text) {
            if (ch == '\0') { return false; }
        }
        return WriteBytes(
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), maxBytes);
    }
    [[nodiscard]] std::vector<std::uint8_t> Take() noexcept { return std::move(buf_); }

private:
    std::vector<std::uint8_t> buf_;
};

class PayloadReader {
public:
    explicit PayloadReader(std::span<const std::uint8_t> data) noexcept : data_(data) {}

    [[nodiscard]] bool Exhausted() const noexcept { return pos_ == data_.size(); }

    template <typename T> [[nodiscard]] bool ReadPod(T& out) noexcept {
        static_assert(std::is_trivially_copyable_v<T>);
        if (sizeof(T) > data_.size() - pos_) { return false; }
        std::memcpy(&out, data_.data() + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }
    [[nodiscard]] bool ReadBool(bool& out) noexcept {
        std::uint8_t v = 0;
        if (!ReadPod(v) || v > 1u) { return false; }
        out = (v != 0u);
        return true;
    }
    [[nodiscard]] bool ReadSemVer(SemVer& out) noexcept {
        return ReadPod(out.major) && ReadPod(out.minor) && ReadPod(out.patch);
    }
    [[nodiscard]] bool ReadWide(std::wstring& out, std::size_t maxChars = 32768u) {
        out.clear();
        std::uint32_t count = 0;
        if (!ReadPod(count) || count > maxChars) { return false; }
        const std::size_t bytes = static_cast<std::size_t>(count) * sizeof(wchar_t);
        if (bytes > data_.size() - pos_) { return false; }
        out.resize(count);
        if (bytes > 0u) { std::memcpy(out.data(), data_.data() + pos_, bytes); }
        pos_ += bytes;
        return IsValidUtf16(out);
    }
    [[nodiscard]] bool ReadBytes(std::vector<std::uint8_t>& out, std::size_t maxBytes = 65536u) {
        out.clear();
        std::uint32_t count = 0;
        if (!ReadPod(count) || count > maxBytes || count > data_.size() - pos_) { return false; }
        out.assign(data_.begin() + static_cast<std::ptrdiff_t>(pos_),
                   data_.begin() + static_cast<std::ptrdiff_t>(pos_ + count));
        pos_ += count;
        return true;
    }
    [[nodiscard]] bool ReadAscii(std::string& out, std::size_t maxBytes = 1024u) {
        std::vector<std::uint8_t> raw;
        if (!ReadBytes(raw, maxBytes)) { return false; }
        out.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
        for (const char ch : out) {
            if (ch == '\0') {
                out.clear();
                return false;
            }
        }
        return true;
    }

private:
    std::span<const std::uint8_t> data_;
    std::size_t pos_ = 0;
};

} // namespace detail

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> EncodeFetchRequest(const FetchRequestPayload& req) {
    if (req.executablePath.empty()) { return std::nullopt; }
    detail::PayloadWriter w;
    w.WriteSemVer(req.currentVersion);
    w.WriteBool(req.downloadAllowed);
    w.WriteBool(req.manualTrigger);
    if (!w.WriteWide(req.executablePath) || !w.WriteWide(req.stateFilePath)) { return std::nullopt; }
    return w.Take();
}

[[nodiscard]] inline std::optional<FetchRequestPayload> DecodeFetchRequest(std::span<const std::uint8_t> bytes) {
    detail::PayloadReader r(bytes);
    FetchRequestPayload out;
    if (!r.ReadSemVer(out.currentVersion) || !r.ReadBool(out.downloadAllowed) || !r.ReadBool(out.manualTrigger) ||
        !r.ReadWide(out.executablePath) || !r.ReadWide(out.stateFilePath) || !r.Exhausted() ||
        out.executablePath.empty()) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> EncodeFetchResult(const FetchResultPayload& res) {
    if (res.status == FetchStatus::Staged && !IsValidBareRelativeFilename(res.stagedFileName)) { return std::nullopt; }
    if (!res.stagedFileName.empty() && !IsValidBareRelativeFilename(res.stagedFileName)) { return std::nullopt; }
    detail::PayloadWriter w;
    w.WritePod(static_cast<std::uint32_t>(res.status));
    w.WriteSemVer(res.latestVersion);
    if (!w.WriteWide(res.stagedFileName, 127u)) { return std::nullopt; }
    w.WritePod(res.expectedSha256);
    w.WritePod(res.stagedIdentity);
    w.WritePod(res.httpStatus);
    w.WritePod(res.win32Error);
    w.WritePod(res.rateLimitResetUtcSec);
    w.WritePod(res.backoffUntilUtcSec);
    w.WritePod(res.lastCheckUtcSec);
    w.WritePod(res.failCount);
    if (!w.WriteAscii(res.detail, 512u)) { return std::nullopt; }
    return w.Take();
}

[[nodiscard]] inline std::optional<FetchResultPayload> DecodeFetchResult(std::span<const std::uint8_t> bytes) {
    detail::PayloadReader r(bytes);
    FetchResultPayload out;
    std::uint32_t statusRaw = 0;
    if (!r.ReadPod(statusRaw) || statusRaw > static_cast<std::uint32_t>(FetchStatus::InternalError)) {
        return std::nullopt;
    }
    out.status = static_cast<FetchStatus>(statusRaw);
    if (!r.ReadSemVer(out.latestVersion) || !r.ReadWide(out.stagedFileName, 127u) || !r.ReadPod(out.expectedSha256) ||
        !r.ReadPod(out.stagedIdentity) || !r.ReadPod(out.httpStatus) || !r.ReadPod(out.win32Error) ||
        !r.ReadPod(out.rateLimitResetUtcSec) || !r.ReadPod(out.backoffUntilUtcSec) || !r.ReadPod(out.lastCheckUtcSec) ||
        !r.ReadPod(out.failCount) || !r.ReadAscii(out.detail, 512u) || !r.Exhausted()) {
        return std::nullopt;
    }
    if (out.status == FetchStatus::Staged && !IsValidBareRelativeFilename(out.stagedFileName)) { return std::nullopt; }
    if (!out.stagedFileName.empty() && !IsValidBareRelativeFilename(out.stagedFileName)) { return std::nullopt; }
    return out;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> EncodeOldToApplyInit(const OldToApplyInitPayload& p) {
    if (p.oldPid == 0u || !(p.oldVersion < p.targetVersion) || p.targetExePath.empty() || p.configPath.empty() ||
        p.windowTitle.empty() || !IsValidBareRelativeFilename(p.stagedName) ||
        !IsValidBareRelativeFilename(p.backupName) || !IsValidBareRelativeFilename(p.applyCopyName)) {
        return std::nullopt;
    }
    detail::PayloadWriter w;
    w.WritePod(p.oldPid);
    w.WriteSemVer(p.oldVersion);
    w.WriteSemVer(p.targetVersion);
    w.WriteBool(p.performanceLogging);
    if (!w.WriteWide(p.targetExePath) || !w.WriteWide(p.configPath) || !w.WriteWide(p.explicitConfigPath) ||
        !w.WriteWide(p.stateFilePath) || !w.WriteWide(p.windowTitle, 256u) || !w.WriteWide(p.stagedName, 127u) ||
        !w.WriteWide(p.backupName, 127u) || !w.WriteWide(p.applyCopyName, 127u)) {
        return std::nullopt;
    }
    w.WritePod(p.oldExeSha256);
    w.WritePod(p.newExeSha256);
    return w.Take();
}

[[nodiscard]] inline std::optional<OldToApplyInitPayload> DecodeOldToApplyInit(std::span<const std::uint8_t> bytes) {
    detail::PayloadReader r(bytes);
    OldToApplyInitPayload out;
    if (!r.ReadPod(out.oldPid) || !r.ReadSemVer(out.oldVersion) || !r.ReadSemVer(out.targetVersion) ||
        !r.ReadBool(out.performanceLogging) || !r.ReadWide(out.targetExePath) || !r.ReadWide(out.configPath) ||
        !r.ReadWide(out.explicitConfigPath) || !r.ReadWide(out.stateFilePath) || !r.ReadWide(out.windowTitle, 256u) ||
        !r.ReadWide(out.stagedName, 127u) || !r.ReadWide(out.backupName, 127u) ||
        !r.ReadWide(out.applyCopyName, 127u) || !r.ReadPod(out.oldExeSha256) || !r.ReadPod(out.newExeSha256) ||
        !r.Exhausted()) {
        return std::nullopt;
    }
    if (out.oldPid == 0u || !(out.oldVersion < out.targetVersion) || out.targetExePath.empty() ||
        out.configPath.empty() || out.windowTitle.empty() || !IsValidBareRelativeFilename(out.stagedName) ||
        !IsValidBareRelativeFilename(out.backupName) || !IsValidBareRelativeFilename(out.applyCopyName)) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> EncodeApplyToNewInit(const ApplyToNewInitPayload& p) {
    if (p.applyPid == 0u || p.targetVersion < p.oldVersion || p.targetExePath.empty() || p.configPath.empty() ||
        p.windowTitle.empty() || !IsValidBareRelativeFilename(p.applyCopyName) ||
        !IsValidBareRelativeFilename(p.txnFileName)) {
        return std::nullopt;
    }
    detail::PayloadWriter w;
    w.WritePod(p.applyPid);
    w.WriteSemVer(p.oldVersion);
    w.WriteSemVer(p.targetVersion);
    w.WriteBool(p.performanceLogging);
    w.WriteBool(p.suppressAutoUpdate);
    if (!w.WriteWide(p.targetExePath) || !w.WriteWide(p.configPath) || !w.WriteWide(p.explicitConfigPath) ||
        !w.WriteWide(p.stateFilePath) || !w.WriteWide(p.windowTitle, 256u) || !w.WriteWide(p.applyCopyName, 127u) ||
        !w.WriteWide(p.txnFileName, 127u)) {
        return std::nullopt;
    }
    return w.Take();
}

[[nodiscard]] inline std::optional<ApplyToNewInitPayload> DecodeApplyToNewInit(std::span<const std::uint8_t> bytes) {
    detail::PayloadReader r(bytes);
    ApplyToNewInitPayload out;
    if (!r.ReadPod(out.applyPid) || !r.ReadSemVer(out.oldVersion) || !r.ReadSemVer(out.targetVersion) ||
        !r.ReadBool(out.performanceLogging) || !r.ReadBool(out.suppressAutoUpdate) || !r.ReadWide(out.targetExePath) ||
        !r.ReadWide(out.configPath) || !r.ReadWide(out.explicitConfigPath) || !r.ReadWide(out.stateFilePath) ||
        !r.ReadWide(out.windowTitle, 256u) || !r.ReadWide(out.applyCopyName, 127u) ||
        !r.ReadWide(out.txnFileName, 127u) || !r.Exhausted()) {
        return std::nullopt;
    }
    if (out.applyPid == 0u || out.targetVersion < out.oldVersion || out.targetExePath.empty() ||
        out.configPath.empty() || out.windowTitle.empty() || !IsValidBareRelativeFilename(out.applyCopyName) ||
        !IsValidBareRelativeFilename(out.txnFileName)) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>>
EncodeApplyToNewTakeover(const ApplyToNewTakeoverPayload& p) {
    if (p.commands.size() > kMaxQueuedTakeoverCommands) { return std::nullopt; }
    detail::PayloadWriter w;
    w.WriteBool(p.exitRequested);
    w.WriteBool(p.needForegroundTransfer);
    w.WritePod(static_cast<std::uint32_t>(p.commands.size()));
    for (const auto& cmd : p.commands) {
        std::vector<std::byte> encoded;
        try {
            encoded = SingleInstance::Encode(cmd);
        } catch (...) { return std::nullopt; }
        if (!w.WriteBytes(
                std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(encoded.data()), encoded.size()),
                SingleInstance::MaximumPayloadBytes)) {
            return std::nullopt;
        }
    }
    return w.Take();
}

[[nodiscard]] inline std::optional<ApplyToNewTakeoverPayload>
DecodeApplyToNewTakeover(std::span<const std::uint8_t> bytes) {
    detail::PayloadReader r(bytes);
    ApplyToNewTakeoverPayload out;
    std::uint32_t count = 0;
    if (!r.ReadBool(out.exitRequested) || !r.ReadBool(out.needForegroundTransfer) || !r.ReadPod(count) ||
        count > kMaxQueuedTakeoverCommands) {
        return std::nullopt;
    }
    out.commands.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::vector<std::uint8_t> raw;
        if (!r.ReadBytes(raw, SingleInstance::MaximumPayloadBytes)) { return std::nullopt; }
        COPYDATASTRUCT cds{};
        cds.dwData = SingleInstance::CopyDataTag;
        cds.cbData = static_cast<DWORD>(raw.size());
        cds.lpData = raw.empty() ? nullptr : raw.data();
        auto decoded = SingleInstance::Decode(cds);
        if (!decoded.has_value()) { return std::nullopt; }
        if (!decoded->pinFile.empty() && !decoded->pinFile.is_absolute()) { return std::nullopt; }
        out.commands.push_back(std::move(*decoded));
    }
    if (!r.Exhausted()) { return std::nullopt; }
    return out;
}

// ============================================================================
// Runtime handoff & process entrypoints (implemented in UpdateRunner.cpp, x64)
// ============================================================================

struct UpdateHandoffSession {
    HANDLE pipeIn = nullptr;
    HANDLE pipeOut = nullptr;
    HANDLE applyProcess = nullptr;
    std::array<std::uint8_t, 16> sessionNonce{};
    ApplyToNewInitPayload init{};

    UpdateHandoffSession() noexcept = default;
    ~UpdateHandoffSession() { CloseAll(); }
    UpdateHandoffSession(const UpdateHandoffSession&) = delete;
    UpdateHandoffSession& operator=(const UpdateHandoffSession&) = delete;
    UpdateHandoffSession(UpdateHandoffSession&& other) noexcept
        : pipeIn(other.pipeIn), pipeOut(other.pipeOut), applyProcess(other.applyProcess),
          sessionNonce(other.sessionNonce), init(std::move(other.init)) {
        other.pipeIn = nullptr;
        other.pipeOut = nullptr;
        other.applyProcess = nullptr;
    }
    UpdateHandoffSession& operator=(UpdateHandoffSession&& other) noexcept {
        if (this != &other) {
            CloseAll();
            pipeIn = other.pipeIn;
            pipeOut = other.pipeOut;
            applyProcess = other.applyProcess;
            sessionNonce = other.sessionNonce;
            init = std::move(other.init);
            other.pipeIn = nullptr;
            other.pipeOut = nullptr;
            other.applyProcess = nullptr;
        }
        return *this;
    }

    void ClosePipes() noexcept {
        if (pipeIn != nullptr) {
            CloseHandle(pipeIn);
            pipeIn = nullptr;
        }
        if (pipeOut != nullptr) {
            CloseHandle(pipeOut);
            pipeOut = nullptr;
        }
    }
    HANDLE ReleaseApplyProcess() noexcept {
        HANDLE h = applyProcess;
        applyProcess = nullptr;
        return h;
    }
    void CloseAll() noexcept {
        ClosePipes();
        if (applyProcess != nullptr) {
            CloseHandle(applyProcess);
            applyProcess = nullptr;
        }
    }
};

struct UpdateRuntime;

#if defined(_M_X64)
[[nodiscard]] int RunFetchMode(std::span<const std::wstring> arguments);
[[nodiscard]] int RunApplyMode(std::span<const std::wstring> arguments);
[[nodiscard]] bool AdoptUpdatedSilentSession(std::span<const std::wstring> arguments,
                                             std::optional<SingleInstance>& outInstance,
                                             UpdateHandoffSession& outSession, LaunchOptions& outLaunchOptions);
[[nodiscard]] bool SendNewInstanceReady(UpdateHandoffSession& session) noexcept;
[[nodiscard]] bool ReceiveNewInstanceTakeover(UpdateHandoffSession& session, ApplyToNewTakeoverPayload& outTakeover);
[[nodiscard]] bool SendNewInstanceAck(UpdateHandoffSession& session) noexcept;
void CleanupCommittedUpdateAfterApplyExit(HANDLE applyProcess, const std::filesystem::path& executablePath,
                                          const std::array<std::uint8_t, 16>& sessionNonce,
                                          const std::wstring& applyCopyName, HANDLE cancelEvent) noexcept;
void RecoverOrCleanUpdateTxnOnStartup(const std::filesystem::path& executablePath) noexcept;
void ConfirmHealthyColdStartUpdateTxn(const std::filesystem::path& executablePath) noexcept;
[[nodiscard]] std::filesystem::path DefaultUpdateStatePath();
[[nodiscard]] UpdateRuntime CreateDefaultUpdateRuntime();
#endif

} // namespace vispick::update
