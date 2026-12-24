#pragma once

#include "update/UpdateMetadata.h"

#include <windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vispick::update {

// Child-process DLL search-order lockdown (Fetch / Apply ONLY; NEVER call in Resident).
// Resolves kernel32!SetDefaultDllDirectories dynamically and calls it with
// LOAD_LIBRARY_SEARCH_SYSTEM32. Fail-Closed if unavailable or unsuccessful.
[[nodiscard]] bool EnableChildSystemDllLockdown(DWORD* outError = nullptr) noexcept;

// Dynamic System32\bcrypt.dll SHA-256 streaming hasher (Win7-safe: queries ObjectLength,
// allocates caller-owned object buffer, never sets BCRYPT_HASH_REUSABLE_FLAG).
class Sha256Hasher final {
public:
    Sha256Hasher() noexcept;
    ~Sha256Hasher();
    Sha256Hasher(const Sha256Hasher&) = delete;
    Sha256Hasher& operator=(const Sha256Hasher&) = delete;
    Sha256Hasher(Sha256Hasher&& other) noexcept;
    Sha256Hasher& operator=(Sha256Hasher&& other) noexcept;

    [[nodiscard]] bool Init() noexcept;
    [[nodiscard]] bool Update(std::span<const std::uint8_t> data) noexcept;
    [[nodiscard]] bool Finalize(std::array<std::uint8_t, 32>& outDigest) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] bool ComputeBufferSha256(std::span<const std::uint8_t> data,
                                       std::array<std::uint8_t, 32>& outDigest) noexcept;
[[nodiscard]] bool ComputeHandleSha256(HANDLE fileHandle, std::array<std::uint8_t, 32>& outDigest,
                                       std::uint64_t* outSize = nullptr) noexcept;
[[nodiscard]] bool ComputeFileSha256(const std::filesystem::path& path, std::array<std::uint8_t, 32>& outDigest,
                                     std::uint64_t* outSize = nullptr) noexcept;

[[nodiscard]] std::string BytesToLowerHex(std::span<const std::uint8_t> bytes);
[[nodiscard]] bool HexToBytes32(std::string_view hex64, std::array<std::uint8_t, 32>& outBytes) noexcept;
[[nodiscard]] bool ConstantTimeBytesEqual(std::span<const std::uint8_t> lhs,
                                          std::span<const std::uint8_t> rhs) noexcept;
[[nodiscard]] bool ConstantTimeHexEqual(std::string_view lhs, std::string_view rhs) noexcept;

// Generates 16 cryptographic random bytes via dynamic bcrypt!BCryptGenRandom,
// falling back to CoCreateGuid() x 2 when BCryptGenRandom is unavailable.
[[nodiscard]] bool GenerateNonce16(std::array<std::uint8_t, 16>& outNonce) noexcept;

enum class HttpErrorKind {
    None = 0,
    Cancelled,
    DllLoadFailed,
    TlsSetupFailed,
    PolicyRejected,
    RedirectRejected,
    Timeout,
    NetworkError,
    SizeLimitExceeded,
    FileWriteError,
    InvalidResponse,
};

struct TransportOptions {
    std::wstring userAgent;
    DWORD resolveTimeoutMs = 5000;
    DWORD connectTimeoutMs = 8000;
    DWORD sendTimeoutMs = 10000;
    DWORD receiveTimeoutMs = 5000;
    DWORD metadataWallTimeoutMs = 30000;
    DWORD downloadWallTimeoutMs = 120000;
#ifdef VISPICK_UPDATE_TEST_HOOKS
    bool allowLoopbackHttp = false;
    std::string apiBaseUrlOverride;
#endif
};

struct HttpResponseMeta {
    HttpErrorKind error = HttpErrorKind::None;
    int httpStatus = 0;
    DWORD win32Error = ERROR_SUCCESS;
    std::string etag;
    std::optional<std::int64_t> retryAfterSec;
    std::optional<std::int64_t> rateLimitResetUtcSec;
    std::optional<std::uint64_t> contentLength;
    std::uint64_t bytesReceived = 0;
    std::string detail;

    [[nodiscard]] bool Ok() const noexcept { return error == HttpErrorKind::None; }
};

struct HttpBufferResponse {
    HttpResponseMeta meta;
    std::string body;
};

// Stage 1: Fetch GitHub latest release metadata JSON (no redirects, 30s wall clock, <= 2 MiB).
[[nodiscard]] HttpBufferResponse FetchReleaseMetadata(const TransportOptions& options, std::string_view ifNoneMatch,
                                                      const std::atomic<bool>& cancelFlag);

// Stage 2+3: Fetch companion .sha256 asset into memory (up to 3 CDN redirects, 30s wall clock, <= 1 KiB).
[[nodiscard]] HttpBufferResponse FetchCompanionSha256(const TransportOptions& options, SemVer version,
                                                      std::string_view assetUrl, const std::atomic<bool>& cancelFlag);

// Stage 2+3: Stream executable asset directly into an already-open writable file handle
// (64 KiB chunks, cancel polling before every chunk, up to 3 CDN redirects, 120s wall clock).
[[nodiscard]] HttpResponseMeta DownloadExecutableToHandle(const TransportOptions& options, SemVer version,
                                                          std::string_view assetUrl, std::uint64_t expectedSize,
                                                          HANDLE outputFile, const std::atomic<bool>& cancelFlag);

} // namespace vispick::update
