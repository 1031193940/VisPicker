#include "update/UpdateRunner.h"

#include "VisPickVersion.h"
#include "core/Paths.h"
#include "platform/FileCommit.h"
#include "platform/Window.h"
#include "update/UpdateController.h"
#include "update/UpdatePeVerify.h"
#include "update/UpdateTransport.h"

#include <objbase.h>
#include <sddl.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace vispick::update {
namespace {

constexpr UINT kWmApplyResumeIpc = WM_APP + 12;
constexpr UINT kWmApplyRetireIpc = WM_APP + 101;
constexpr UINT kWmApplyWorkerDone = WM_APP + 102;
constexpr std::size_t kMaxQueuedTakeoverBytes = 60u * 1024u;
constexpr DWORD kDefaultReadyTimeoutMs = 15000u;
constexpr DWORD kDefaultAckTimeoutMs = 1500u;
constexpr DWORD kDefaultOldExitTimeoutMs = 15000u;
constexpr DWORD kDefaultArmTimeoutMs = 5000u;

class ScopedHandle final {
public:
    explicit ScopedHandle(HANDLE handle = nullptr) noexcept : handle_(handle) {}
    ~ScopedHandle() { Reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }
    void Reset(HANDLE h = nullptr) noexcept {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) { CloseHandle(handle_); }
        handle_ = h;
    }
    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] HANDLE Release() noexcept { return std::exchange(handle_, nullptr); }
    [[nodiscard]] bool Valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = nullptr;
};

struct LocalMemDeleter {
    void operator()(wchar_t* ptr) const noexcept {
        if (ptr != nullptr) { LocalFree(ptr); }
    }
};

// Keep SEH isolated in a leaf function with no C++ unwind objects.
[[nodiscard]] bool ClearHandleInheritFlag(HANDLE handle) noexcept {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) { return false; }
    bool cleared = false;
    __try {
        cleared = SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0) != FALSE;
    } __except (GetExceptionCode() == STATUS_INVALID_HANDLE ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        cleared = false;
    }
    return cleared;
}

[[nodiscard]] bool IsValidPipeHandle(HANDLE handle) noexcept {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) { return false; }
    SetLastError(ERROR_SUCCESS);
    return GetFileType(handle) == FILE_TYPE_PIPE;
}

[[nodiscard]] bool WriteExact(HANDLE handle, std::span<const std::uint8_t> data) noexcept {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - offset, 65536u));
        DWORD written = 0;
        if (!WriteFile(handle, data.data() + offset, chunk, &written, nullptr) || written == 0u) { return false; }
        offset += written;
    }
    return true;
}

[[nodiscard]] bool ReadExact(HANDLE handle, std::span<std::uint8_t> out) noexcept {
    std::size_t offset = 0;
    while (offset < out.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(out.size() - offset, 65536u));
        DWORD readBytes = 0;
        if (!ReadFile(handle, out.data() + offset, chunk, &readBytes, nullptr) || readBytes == 0u) { return false; }
        offset += readBytes;
    }
    return true;
}

[[nodiscard]] bool WriteHandoffPipeFrame(HANDLE pipe, HandoffFrameType type, std::uint32_t sequence,
                                         const std::array<std::uint8_t, 16>& nonce,
                                         std::span<const std::uint8_t> payload = {}) {
    const auto frame = EncodeHandoffFrame(type, sequence, nonce, payload);
    if (frame.empty()) { return false; }
    return WriteExact(pipe, frame);
}

[[nodiscard]] bool ReadHandoffPipeFrame(HANDLE pipe, HandoffFrameHeader& outHeader,
                                        std::vector<std::uint8_t>& outPayload,
                                        std::optional<HandoffFrameType> expectedType = std::nullopt,
                                        std::optional<std::uint32_t> expectedSequence = std::nullopt,
                                        const std::array<std::uint8_t, 16>* expectedNonce = nullptr) {
    outHeader = {};
    outPayload.clear();
    std::array<std::uint8_t, sizeof(HandoffFrameHeader)> rawHdr{};
    if (!ReadExact(pipe, rawHdr)) { return false; }
    std::memcpy(&outHeader, rawHdr.data(), sizeof(outHeader));
    if (!ValidateHandoffFrameHeader(outHeader, expectedType, expectedSequence, expectedNonce)) { return false; }
    outPayload.resize(outHeader.payloadBytes);
    if (!outPayload.empty() && !ReadExact(pipe, outPayload)) {
        outPayload.clear();
        return false;
    }
    return true;
}

[[nodiscard]] bool WriteFetchPipeFrame(HANDLE pipe, FetchFrameType type, std::uint32_t sequence,
                                       const std::array<std::uint8_t, 16>& nonce,
                                       std::span<const std::uint8_t> payload) {
    if (payload.size() > kMaxFetchPayloadBytes || !IsNonZeroNonce(nonce)) { return false; }
    FetchFrameHeader hdr{};
    hdr.magic = kFetchFrameMagic;
    hdr.version = kFetchFrameVersion;
    hdr.type = static_cast<std::uint16_t>(type);
    hdr.payloadBytes = static_cast<std::uint32_t>(payload.size());
    hdr.sequence = sequence;
    hdr.nonce = nonce;
    std::array<std::uint8_t, sizeof(hdr)> rawHdr{};
    std::memcpy(rawHdr.data(), &hdr, sizeof(hdr));
    return WriteExact(pipe, rawHdr) && (payload.empty() || WriteExact(pipe, payload));
}

[[nodiscard]] bool ReadFetchPipeFrame(HANDLE pipe, FetchFrameType expectedType, std::uint32_t expectedSequence,
                                      const std::array<std::uint8_t, 16>* expectedNonce, FetchFrameHeader& outHeader,
                                      std::vector<std::uint8_t>& outPayload) {
    outHeader = {};
    outPayload.clear();
    std::array<std::uint8_t, sizeof(FetchFrameHeader)> rawHdr{};
    if (!ReadExact(pipe, rawHdr)) { return false; }
    std::memcpy(&outHeader, rawHdr.data(), sizeof(outHeader));
    if (!ValidateFetchFrameHeader(outHeader, expectedType, expectedSequence, expectedNonce)) { return false; }
    outPayload.resize(outHeader.payloadBytes);
    if (!outPayload.empty() && !ReadExact(pipe, outPayload)) {
        outPayload.clear();
        return false;
    }
    return true;
}

[[nodiscard]] bool ReadFileIdentityFromHandle(HANDLE hFile, FileIdentity& outId, bool& outReparseOrDir) noexcept {
    outId = {};
    outReparseOrDir = true;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(hFile, &info)) { return false; }
    outReparseOrDir = (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0u;
    outId.volumeSerial = info.dwVolumeSerialNumber;
    outId.fileIndexHigh = info.nFileIndexHigh;
    outId.fileIndexLow = info.nFileIndexLow;
    outId.valid = 1u;
    outId.fileSize = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32u) | info.nFileSizeLow;
    outId.lastWriteTime =
        (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32u) | info.ftLastWriteTime.dwLowDateTime;
    return true;
}

[[nodiscard]] bool QueryNonReparseFileIdentity(const std::filesystem::path& path, FileIdentity& outId) noexcept {
    outId = {};
    std::filesystem::path extPath;
    try {
        extPath = ExtendedFilePath(path);
    } catch (...) { return false; }
    ScopedHandle file(CreateFileW(extPath.c_str(), FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file.Valid()) { return false; }
    bool reparseOrDir = true;
    if (!ReadFileIdentityFromHandle(file.Get(), outId, reparseOrDir) || reparseOrDir) {
        outId = {};
        return false;
    }
    return true;
}

// Pure ISO C++20 RFC 6234 streaming SHA-256 for Resident-reachable paths (zero bcrypt.dll).
class PureSha256 final {
public:
    void Update(std::span<const std::uint8_t> data) noexcept {
        if (data.empty()) { return; }
        totalBytes_ += static_cast<std::uint64_t>(data.size());
        std::size_t off = 0;
        if (bufLen_ > 0u) {
            const std::size_t take = std::min<std::size_t>(64u - bufLen_, data.size());
            std::memcpy(buf_.data() + bufLen_, data.data(), take);
            bufLen_ += take;
            off += take;
            if (bufLen_ == 64u) {
                ProcessBlock(buf_.data());
                bufLen_ = 0u;
            }
        }
        while (data.size() - off >= 64u) {
            ProcessBlock(data.data() + off);
            off += 64u;
        }
        if (off < data.size()) {
            bufLen_ = data.size() - off;
            std::memcpy(buf_.data(), data.data() + off, bufLen_);
        }
    }
    void Finalize(std::array<std::uint8_t, 32>& out) noexcept {
        const std::uint64_t bits = totalBytes_ * 8ULL;
        if (bufLen_ >= 64u) { bufLen_ = 0u; }
        buf_[bufLen_++] = 0x80u;
        if (bufLen_ > 56u) {
            std::memset(buf_.data() + bufLen_, 0, 64u - bufLen_);
            ProcessBlock(buf_.data());
            bufLen_ = 0u;
        }
        std::memset(buf_.data() + bufLen_, 0, 56u - bufLen_);
        for (std::size_t i = 0; i < 8u; ++i) {
            buf_[56u + i] = static_cast<std::uint8_t>((bits >> ((7u - i) * 8u)) & 0xFFu);
        }
        ProcessBlock(buf_.data());
        for (std::size_t i = 0; i < 8u; ++i)
            for (std::size_t j = 0; j < 4u; ++j) {
                out[i * 4u + j] = static_cast<std::uint8_t>((h_[i] >> ((3u - j) * 8u)) & 0xFFu);
            }
    }

private:
    static constexpr std::uint32_t Rotr(std::uint32_t x, unsigned n) noexcept { return (x >> n) | (x << (32u - n)); }
    void ProcessBlock(const std::uint8_t* p) noexcept {
        static constexpr std::uint32_t kK[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16u; ++i) {
            w[i] = (static_cast<std::uint32_t>(p[i * 4u]) << 24u) |
                   (static_cast<std::uint32_t>(p[i * 4u + 1u]) << 16u) |
                   (static_cast<std::uint32_t>(p[i * 4u + 2u]) << 8u) | static_cast<std::uint32_t>(p[i * 4u + 3u]);
        }
        for (std::size_t i = 16u; i < 64u; ++i)
            w[i] = w[i - 16u] + (Rotr(w[i - 15u], 7u) ^ Rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u)) + w[i - 7u] +
                   (Rotr(w[i - 2u], 17u) ^ Rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u));
        std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], hh = h_[7];
        for (std::size_t i = 0; i < 64u; ++i) {
            const std::uint32_t t1 =
                hh + (Rotr(e, 6u) ^ Rotr(e, 11u) ^ Rotr(e, 25u)) + ((e & f) ^ ((~e) & g)) + kK[i] + w[i];
            const std::uint32_t t2 = (Rotr(a, 2u) ^ Rotr(a, 13u) ^ Rotr(a, 22u)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        h_[5] += f;
        h_[6] += g;
        h_[7] += hh;
    }
    std::array<std::uint32_t, 8> h_{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    std::array<std::uint8_t, 64> buf_{};
    std::size_t bufLen_ = 0u;
    std::uint64_t totalBytes_ = 0u;
};
[[nodiscard]] bool ComputePureBufferSha256(std::span<const std::uint8_t> data,
                                           std::array<std::uint8_t, 32>& out) noexcept {
    PureSha256 h;
    h.Update(data);
    h.Finalize(out);
    return true;
}
[[nodiscard]] bool ComputePureHandleSha256(HANDLE fileHandle, std::array<std::uint8_t, 32>& out) noexcept {
    out.fill(0u);
    LARGE_INTEGER zero{};
    if (fileHandle == nullptr || fileHandle == INVALID_HANDLE_VALUE ||
        !SetFilePointerEx(fileHandle, zero, nullptr, FILE_BEGIN)) {
        return false;
    }
    PureSha256 h;
    std::array<std::uint8_t, 8192> buf{};
    for (DWORD got = 0; ReadFile(fileHandle, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr);) {
        if (got == 0u) {
            h.Finalize(out);
            return true;
        }
        h.Update(std::span<const std::uint8_t>(buf.data(), got));
    }
    return false;
}

enum class FileInspectStatus { Ok, NotFound, IoError, Reparse };

[[nodiscard]] FileInspectStatus InspectNonReparseFileEx(const std::filesystem::path& path, FileIdentity& outId,
                                                        std::array<std::uint8_t, 32>& outSha256,
                                                        std::vector<std::uint8_t>* outBytes = nullptr,
                                                        std::uint64_t maxReadBytes = kMaxDownloadExeBytes) {
    outId = {};
    outSha256.fill(0u);
    if (outBytes != nullptr) { outBytes->clear(); }
    std::filesystem::path extPath;
    try {
        extPath = ExtendedFilePath(path);
    } catch (...) { return FileInspectStatus::IoError; }

    ScopedHandle file(CreateFileW(extPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file.Valid()) {
        const DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? FileInspectStatus::NotFound
                                                                            : FileInspectStatus::IoError;
    }

    bool reparseOrDir = true;
    if (!ReadFileIdentityFromHandle(file.Get(), outId, reparseOrDir)) { return FileInspectStatus::IoError; }
    if (reparseOrDir) { return FileInspectStatus::Reparse; }
    if (outBytes != nullptr) {
        if (outId.fileSize == 0u || outId.fileSize > maxReadBytes) { return FileInspectStatus::IoError; }
        outBytes->resize(static_cast<std::size_t>(outId.fileSize));
        if (!ReadExact(file.Get(), *outBytes)) {
            outBytes->clear();
            return FileInspectStatus::IoError;
        }
        return ComputeBufferSha256(*outBytes, outSha256) ? FileInspectStatus::Ok : FileInspectStatus::IoError;
    }
    return ComputePureHandleSha256(file.Get(), outSha256) ? FileInspectStatus::Ok : FileInspectStatus::IoError;
}

[[nodiscard]] bool InspectNonReparseFile(const std::filesystem::path& path, FileIdentity& outId,
                                         std::array<std::uint8_t, 32>& outSha256,
                                         std::vector<std::uint8_t>* outBytes = nullptr,
                                         std::uint64_t maxReadBytes = kMaxDownloadExeBytes) {
    return InspectNonReparseFileEx(path, outId, outSha256, outBytes, maxReadBytes) == FileInspectStatus::Ok;
}

[[nodiscard]] FileInspectStatus InspectNonReparseFileWithIoRetry(const std::filesystem::path& path, FileIdentity& outId,
                                                                 std::array<std::uint8_t, 32>& outSha256,
                                                                 const std::atomic<bool>& sessionEnding,
                                                                 HANDLE sessionEndEvent) {
    constexpr std::array<DWORD, 15> kDelaysMs = {50u,   100u,  150u,  250u,  400u,  600u,  1000u, 1000u,
                                                 1000u, 1000u, 1000u, 1000u, 1000u, 1000u, 1000u};
    for (std::size_t attempt = 0; attempt <= kDelaysMs.size(); ++attempt) {
        const FileInspectStatus st = InspectNonReparseFileEx(path, outId, outSha256);
        if (st != FileInspectStatus::IoError || attempt == kDelaysMs.size() ||
            sessionEnding.load(std::memory_order_acquire)) {
            return st;
        }
        if (sessionEndEvent != nullptr) {
            if (WaitForSingleObject(sessionEndEvent, kDelaysMs[attempt]) == WAIT_OBJECT_0) { return st; }
        } else {
            Sleep(kDelaysMs[attempt]);
        }
    }
    return FileInspectStatus::IoError;
}

[[nodiscard]] bool SafeDeleteNonReparseFile(const std::filesystem::path& path) noexcept {
    std::filesystem::path extPath;
    try {
        extPath = ExtendedFilePath(path);
    } catch (...) { return false; }
    const DWORD attrs = GetFileAttributesW(extPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) { return false; }
    if ((attrs & FILE_ATTRIBUTE_READONLY) != 0u) {
        (void)SetFileAttributesW(extPath.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    }
    return DeleteFileW(extPath.c_str()) != FALSE;
}

[[nodiscard]] bool FileExistsNonReparse(const std::filesystem::path& path) noexcept {
    std::filesystem::path extPath;
    try {
        extPath = ExtendedFilePath(path);
    } catch (...) { return false; }
    const DWORD attrs = GetFileAttributesW(extPath.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0u;
}

[[nodiscard]] bool WriteTxnRecordAtomic(const std::filesystem::path& directory, std::wstring_view exeFilename,
                                        UpdateTxnRecord& record) {
    if (!IsSupportedUpdateExecutableName(exeFilename)) { return false; }
    if (!FinalizeTxnRecord(record, &ComputePureBufferSha256)) { return false; }

    const auto txnPath = directory / TxnFilenameForExecutable(exeFilename);
    const auto tmpPath = directory / TxnTempFilenameForExecutable(exeFilename);
    std::filesystem::path extTxn;
    std::filesystem::path extTmp;
    try {
        extTxn = ExtendedFilePath(txnPath);
        extTmp = ExtendedFilePath(tmpPath);
    } catch (...) { return false; }

    const DWORD existingAttrs = GetFileAttributesW(extTxn.c_str());
    if (existingAttrs != INVALID_FILE_ATTRIBUTES &&
        (existingAttrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return false;
    }
    (void)SafeDeleteNonReparseFile(tmpPath);

    ScopedHandle hTmp(CreateFileW(extTmp.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr));
    if (!hTmp.Valid()) { return false; }

    std::array<std::uint8_t, kTxnRecordBytes> raw{};
    std::memcpy(raw.data(), &record, sizeof(record));
    if (!WriteExact(hTmp.Get(), raw) || !FlushFileBuffers(hTmp.Get())) {
        FILE_DISPOSITION_INFO disp{TRUE};
        (void)SetFileInformationByHandle(hTmp.Get(), FileDispositionInfo, &disp, sizeof(disp));
        return false;
    }
    hTmp.Reset();

    if (!MoveFileExW(extTmp.c_str(), extTxn.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        (void)SafeDeleteNonReparseFile(tmpPath);
        return false;
    }
    return true;
}

enum class TxnReadStatus {
    Ok,
    NotFound,
    IoError,
    Corrupt,
};

struct TxnReadResult {
    TxnReadStatus status = TxnReadStatus::IoError;
    UpdateTxnRecord record{};
};

[[nodiscard]] TxnReadResult ReadAndVerifyTxnRecord(const std::filesystem::path& directory,
                                                   std::wstring_view exeFilename) {
    TxnReadResult result{};
    if (!IsSupportedUpdateExecutableName(exeFilename)) { return result; }
    const auto txnPath = directory / TxnFilenameForExecutable(exeFilename);
    std::filesystem::path extTxn;
    try {
        extTxn = ExtendedFilePath(txnPath);
    } catch (...) { return result; }

    ScopedHandle file(CreateFileW(extTxn.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file.Valid()) {
        const DWORD err = GetLastError();
        result.status = (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? TxnReadStatus::NotFound
                                                                                     : TxnReadStatus::IoError;
        return result;
    }

    FileIdentity id{};
    bool reparseOrDir = true;
    if (!ReadFileIdentityFromHandle(file.Get(), id, reparseOrDir)) { return result; }
    if (reparseOrDir || id.fileSize != kTxnRecordBytes) {
        result.status = TxnReadStatus::Corrupt;
        return result;
    }
    std::array<std::uint8_t, kTxnRecordBytes> raw{};
    if (!ReadExact(file.Get(), raw)) { return result; }
    std::memcpy(&result.record, raw.data(), sizeof(result.record));
    if (!ValidateTxnRecord(result.record, &ComputePureBufferSha256, exeFilename)) {
        result.record = {};
        result.status = TxnReadStatus::Corrupt;
        return result;
    }
    result.status = TxnReadStatus::Ok;
    return result;
}

enum class StateReadStatus { Ok, NotFound, IoError, Corrupt };

[[nodiscard]] StateReadStatus LoadUpdateStateFileOnce(const std::filesystem::path& extPath, UpdateStateData& outState) {
    ScopedHandle file(CreateFileW(extPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file.Valid()) {
        const DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? StateReadStatus::NotFound
                                                                            : StateReadStatus::IoError;
    }

    FileIdentity id{};
    bool reparseOrDir = true;
    if (!ReadFileIdentityFromHandle(file.Get(), id, reparseOrDir)) { return StateReadStatus::IoError; }
    if (reparseOrDir || id.fileSize > 16u * 1024u) { return StateReadStatus::Corrupt; }
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(id.fileSize));
    if (!raw.empty() && !ReadExact(file.Get(), raw)) { return StateReadStatus::IoError; }
    auto parsed = ParseUpdateState(std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()));
    if (!parsed.has_value()) { return StateReadStatus::Corrupt; }
    outState = std::move(*parsed);
    return StateReadStatus::Ok;
}

[[nodiscard]] StateReadStatus LoadUpdateStateFileEx(const std::filesystem::path& statePath, UpdateStateData& outState) {
    outState = {};
    if (statePath.empty()) { return StateReadStatus::NotFound; }
    std::filesystem::path extPath;
    try {
        extPath = ExtendedFilePath(statePath);
    } catch (...) { return StateReadStatus::IoError; }
    for (int attempt = 0; attempt < 4; ++attempt) {
        const StateReadStatus st = LoadUpdateStateFileOnce(extPath, outState);
        if (st != StateReadStatus::IoError || attempt == 3) { return st; }
        Sleep(50u);
    }
    return StateReadStatus::IoError;
}

[[nodiscard]] std::optional<UpdateStateData> LoadUpdateStateFile(const std::filesystem::path& statePath) {
    UpdateStateData state{};
    return LoadUpdateStateFileEx(statePath, state) == StateReadStatus::Ok ? std::optional(std::move(state))
                                                                          : std::nullopt;
}

[[nodiscard]] bool SaveUpdateStateFile(const std::filesystem::path& statePath, const UpdateStateData& state,
                                       DWORD* outError = nullptr) noexcept {
    if (outError != nullptr) { *outError = ERROR_SUCCESS; }
    if (statePath.empty()) {
        if (outError != nullptr) { *outError = ERROR_INVALID_NAME; }
        return false;
    }
    try {
        const auto parent = statePath.parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                if (outError != nullptr) {
                    const int v = ec.value();
                    *outError = (v > 0) ? static_cast<DWORD>(v) : ERROR_ACCESS_DENIED;
                }
                return false;
            }
        }
        std::array<std::uint8_t, 16> nonce{};
        if (!GenerateNonce16(nonce)) {
            if (outError != nullptr) { *outError = ERROR_GEN_FAILURE; }
            return false;
        }
        const std::string suffix = BytesToLowerHex(std::span<const std::uint8_t>(nonce.data(), 8u));
        std::wstring wideSuffix;
        wideSuffix.reserve(suffix.size());
        for (const char ch : suffix) { wideSuffix.push_back(static_cast<wchar_t>(ch)); }
        const auto tmpPath = parent / (L".update-state-" + wideSuffix + L".tmp");
        const auto extTmp = ExtendedFilePath(tmpPath);
        const auto extDst = ExtendedFilePath(statePath);

        const DWORD dstAttrs = GetFileAttributesW(extDst.c_str());
        if (dstAttrs != INVALID_FILE_ATTRIBUTES &&
            (dstAttrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)) != 0u) {
            if (outError != nullptr) { *outError = ERROR_ACCESS_DENIED; }
            return false;
        }

        const std::string serialized = SerializeUpdateState(state);
        ScopedHandle hTmp(CreateFileW(extTmp.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr));
        if (!hTmp.Valid()) {
            if (outError != nullptr) { *outError = GetLastError(); }
            return false;
        }
        if (!WriteExact(hTmp.Get(), std::span<const std::uint8_t>(
                                        reinterpret_cast<const std::uint8_t*>(serialized.data()), serialized.size())) ||
            !FlushFileBuffers(hTmp.Get())) {
            const DWORD err = GetLastError();
            FILE_DISPOSITION_INFO disp{TRUE};
            (void)SetFileInformationByHandle(hTmp.Get(), FileDispositionInfo, &disp, sizeof(disp));
            if (outError != nullptr) { *outError = (err != ERROR_SUCCESS) ? err : ERROR_WRITE_FAULT; }
            return false;
        }
        hTmp.Reset();
        if (!MoveFileExW(extTmp.c_str(), extDst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD err = GetLastError();
            (void)SafeDeleteNonReparseFile(tmpPath);
            if (outError != nullptr) { *outError = (err != ERROR_SUCCESS) ? err : ERROR_ACCESS_DENIED; }
            return false;
        }
        return true;
    } catch (...) {
        if (outError != nullptr) { *outError = ERROR_ACCESS_DENIED; }
        return false;
    }
}

[[nodiscard]] std::wstring QuoteCommandLineArg(std::wstring_view arg) {
    std::wstring out;
    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2u + 1u, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(ch);
        }
    }
    out.append(backslashes * 2u, L'\\');
    out.push_back(L'"');
    return out;
}

class InheritHandlesGuard final {
public:
    explicit InheritHandlesGuard(std::span<const HANDLE> handles) noexcept {
        for (HANDLE h : handles) {
            if (h == nullptr || h == INVALID_HANDLE_VALUE) {
                ok_ = false;
                break;
            }
            if (!SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
                ok_ = false;
                break;
            }
            armed_.push_back(h);
        }
    }
    ~InheritHandlesGuard() {
        for (HANDLE h : armed_) { (void)SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0); }
    }
    InheritHandlesGuard(const InheritHandlesGuard&) = delete;
    InheritHandlesGuard& operator=(const InheritHandlesGuard&) = delete;
    [[nodiscard]] bool Ok() const noexcept { return ok_; }

private:
    std::vector<HANDLE> armed_;
    bool ok_ = true;
};

[[nodiscard]] bool SpawnWithHandleList(const std::filesystem::path& applicationPath,
                                       const std::vector<std::wstring>& args, std::span<HANDLE> inheritedHandles,
                                       PROCESS_INFORMATION& outProcess, DWORD* outError = nullptr) {
    outProcess = {};
    if (outError != nullptr) { *outError = ERROR_SUCCESS; }

    std::wstring cmdLine = QuoteCommandLineArg(applicationPath.native());
    for (const auto& arg : args) {
        cmdLine.push_back(L' ');
        cmdLine += QuoteCommandLineArg(arg);
    }

    InheritHandlesGuard inheritGuard(inheritedHandles);
    if (!inheritGuard.Ok()) {
        if (outError != nullptr) { *outError = GetLastError(); }
        return false;
    }

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    if (attrSize == 0u) {
        if (outError != nullptr) { *outError = GetLastError(); }
        return false;
    }
    std::vector<std::uint8_t> attrBuffer(attrSize);
    auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
    if (!InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize)) {
        if (outError != nullptr) { *outError = GetLastError(); }
        return false;
    }
    struct AttrListGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttrListGuard() { DeleteProcThreadAttributeList(list); }
    } attrGuard{attrList};

    if (!inheritedHandles.empty() &&
        !UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritedHandles.data(),
                                   inheritedHandles.size() * sizeof(HANDLE), nullptr, nullptr)) {
        if (outError != nullptr) { *outError = GetLastError(); }
        return false;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrList;

    const std::wstring workDir = applicationPath.parent_path().native();
    const BOOL created = CreateProcessW(applicationPath.c_str(), cmdLine.data(), nullptr, nullptr,
                                        inheritedHandles.empty() ? FALSE : TRUE, EXTENDED_STARTUPINFO_PRESENT, nullptr,
                                        workDir.empty() ? nullptr : workDir.c_str(), &si.StartupInfo, &outProcess);
    if (!created) {
        if (outError != nullptr) { *outError = GetLastError(); }
        return false;
    }
    return true;
}

[[nodiscard]] bool QueryTokenUserSidString(HANDLE processHandle, std::wstring& outSid) {
    outSid.clear();
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(processHandle, TOKEN_QUERY, &rawToken)) { return false; }
    ScopedHandle token(rawToken);
    DWORD bytes = 0;
    GetTokenInformation(token.Get(), TokenUser, nullptr, 0, &bytes);
    if (bytes == 0u || bytes > 65536u) { return false; }
    std::vector<std::uint8_t> buf(bytes);
    if (!GetTokenInformation(token.Get(), TokenUser, buf.data(), bytes, &bytes)) { return false; }
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
    wchar_t* rawSid = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &rawSid) || rawSid == nullptr) { return false; }
    const std::unique_ptr<wchar_t, LocalMemDeleter> sid(rawSid);
    outSid = sid.get();
    return !outSid.empty();
}

// Verify integrity level SID string strictly matches S-1-16-<RID> with RID >= 8192 (Medium).
[[nodiscard]] bool VerifyTokenIntegrityAtLeastMedium(HANDLE processHandle) {
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(processHandle, TOKEN_QUERY, &rawToken)) { return false; }
    ScopedHandle token(rawToken);
    DWORD bytes = 0;
    GetTokenInformation(token.Get(), TokenIntegrityLevel, nullptr, 0, &bytes);
    if (bytes == 0u || bytes > 65536u) { return false; }
    std::vector<std::uint8_t> buf(bytes);
    if (!GetTokenInformation(token.Get(), TokenIntegrityLevel, buf.data(), bytes, &bytes)) { return false; }
    const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
    wchar_t* rawSid = nullptr;
    if (!ConvertSidToStringSidW(label->Label.Sid, &rawSid) || rawSid == nullptr) { return false; }
    const std::unique_ptr<wchar_t, LocalMemDeleter> sid(rawSid);
    const std::wstring_view text(sid.get());
    constexpr std::wstring_view kPrefix = L"S-1-16-";
    if (!text.starts_with(kPrefix) || text.size() <= kPrefix.size()) { return false; }
    const std::wstring_view ridPart = text.substr(kPrefix.size());
    std::uint64_t rid = 0;
    for (const wchar_t ch : ridPart) {
        if (ch < L'0' || ch > L'9') { return false; }
        rid = rid * 10u + static_cast<std::uint64_t>(ch - L'0');
        if (rid > 0xFFFFFFFFu) { return false; }
    }
    return rid >= 8192u; // SECURITY_MANDATORY_MEDIUM_RID
}

[[nodiscard]] bool ProbeTargetAndDirectoryWritable(const std::filesystem::path& targetExePath, DWORD& outError) {
    outError = ERROR_SUCCESS;
    std::filesystem::path extTarget;
    try {
        extTarget = ExtendedFilePath(targetExePath);
    } catch (...) {
        outError = ERROR_INVALID_NAME;
        return false;
    }
    const DWORD attrs = GetFileAttributesW(extTarget.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        outError = GetLastError();
        return false;
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)) != 0u) {
        outError = ERROR_ACCESS_DENIED;
        return false;
    }

    std::array<std::uint8_t, 16> nonce{};
    if (!GenerateNonce16(nonce)) {
        outError = ERROR_GEN_FAILURE;
        return false;
    }
    const std::string hex = BytesToLowerHex(std::span<const std::uint8_t>(nonce.data(), 8u));
    std::wstring probeName = L".vispick-probe-";
    for (const char ch : hex) { probeName.push_back(static_cast<wchar_t>(ch)); }
    probeName += L".tmp";

    std::filesystem::path extProbe;
    try {
        extProbe = ExtendedFilePath(targetExePath.parent_path() / probeName);
    } catch (...) {
        outError = ERROR_INVALID_NAME;
        return false;
    }
    ScopedHandle hProbe(CreateFileW(extProbe.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                                    nullptr));
    if (!hProbe.Valid()) {
        outError = GetLastError();
        return false;
    }
    return true;
}

[[nodiscard]] bool GenerateResidentNonce16(std::array<std::uint8_t, 16>& outNonce) noexcept {
    outNonce.fill(0u);
    GUID g1{};
    GUID g2{};
    if (FAILED(CoCreateGuid(&g1)) || FAILED(CoCreateGuid(&g2))) { return false; }
    static_assert(sizeof(GUID) == 16u);
    std::array<std::uint8_t, 16> b1{};
    std::array<std::uint8_t, 16> b2{};
    std::memcpy(b1.data(), &g1, sizeof(g1));
    std::memcpy(b2.data(), &g2, sizeof(g2));
    for (std::size_t i = 0; i < outNonce.size(); ++i) { outNonce[i] = static_cast<std::uint8_t>(b1[i] ^ b2[i]); }
    if (!IsNonZeroNonce(outNonce)) { outNonce[0] = 1u; }
    return true;
}

[[nodiscard]] std::wstring MakeUniqueSiblingBareName(std::wstring_view prefix, std::wstring_view suffix) {
    std::array<std::uint8_t, 16> nonce{};
    if (!GenerateResidentNonce16(nonce)) { return {}; }
    const std::string hex = BytesToLowerHex(std::span<const std::uint8_t>(nonce.data(), 8u));
    std::wstring name(prefix);
    for (const char ch : hex) { name.push_back(static_cast<wchar_t>(ch)); }
    name += suffix;
    return IsValidBareRelativeFilename(name) ? name : std::wstring{};
}

#ifdef VISPICK_UPDATE_TEST_HOOKS
[[nodiscard]] std::wstring ReadTestEnvString(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0u || needed > 4096u) { return {}; }
    std::wstring value(needed, L'\0');
    const DWORD got = GetEnvironmentVariableW(name, value.data(), needed);
    if (got == 0u || got >= needed) { return {}; }
    value.resize(got);
    return value;
}

[[nodiscard]] std::optional<DWORD> ReadTestEnvDword(const wchar_t* name) {
    const std::wstring text = ReadTestEnvString(name);
    if (text.empty()) { return std::nullopt; }
    std::uint64_t val = 0;
    for (const wchar_t ch : text) {
        if (ch < L'0' || ch > L'9') { return std::nullopt; }
        val = val * 10u + static_cast<std::uint64_t>(ch - L'0');
        if (val > std::numeric_limits<DWORD>::max()) { return std::nullopt; }
    }
    return static_cast<DWORD>(val);
}

[[nodiscard]] std::wstring EffectiveInstanceIdentity() {
    const std::wstring custom = ReadTestEnvString(L"VISPICK_UPDATE_TEST_IDENTITY");
    return custom.empty() ? std::wstring(L"VisPick") : custom;
}
#else
[[nodiscard]] std::wstring EffectiveInstanceIdentity() {
    return L"VisPick";
}
#endif

// ============================================================================
// Apply Mode IPC Proxy Window (W_apply) & Worker Logic
// ============================================================================

struct RetiredIpcSnapshot {
    std::vector<LaunchOptions> commands;
    bool exitRequested = false;
    bool needForegroundTransfer = false;
};

class ApplyProxyWindow final : public Window {
public:
    ApplyProxyWindow(std::filesystem::path activeConfigPath, std::atomic<bool>& sessionEnding, HANDLE sessionEndEvent,
                     HANDLE workerDoneEvent) noexcept
        : activeConfigPath_(std::move(activeConfigPath)), sessionEnding_(sessionEnding),
          sessionEndEvent_(sessionEndEvent), workerDoneEvent_(workerDoneEvent) {}

    ~ApplyProxyWindow() override { Destroy(); }

    void CreateHidden(const std::wstring& windowTitle) {
        windowTitle_ = windowTitle;
        Create({SingleInstance::MainWindowClass, 0, IDC_ARROW}, windowTitle_.c_str(), WS_OVERLAPPED,
               WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, {0, 0, 0, 0}, WindowActivation::Passive);
    }

    [[nodiscard]] bool ExitRequested() const noexcept { return exitRequested_.load(std::memory_order_acquire); }

protected:
    LRESULT OnMessage(UINT message, WPARAM parameter, LPARAM data) override {
        switch (message) {
        case WM_COPYDATA: {
            if (retired_ || !data) { return SingleInstance::Retry; }
            const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(data);
            auto request = SingleInstance::Decode(*cds);
            if (!request.has_value()) { return SingleInstance::Rejected; }
            if (!request->pinFile.empty() && !request->pinFile.is_absolute()) { return SingleInstance::Rejected; }
            if (!SingleInstance::ConfigMatches(request->configPath, activeConfigPath_)) {
                return SingleInstance::ConfigConflict;
            }
            if (request->command == AppCommand::None) {
                const bool hasNone = std::any_of(buffered_.begin(), buffered_.end(), [](const LaunchOptions& item) {
                    return item.command == AppCommand::None;
                });
                if (hasNone) { return SingleInstance::Accepted; }
            }
            const std::size_t entryBytes = 4u + static_cast<std::size_t>(cds->cbData);
            if ((baseQueuedCount_ + buffered_.size()) >= kMaxQueuedTakeoverCommands ||
                queuedPayloadBytes_ + entryBytes > kMaxQueuedTakeoverBytes) {
                return SingleInstance::Retry;
            }
            if (request->command == AppCommand::Exit) { exitRequested_.store(true, std::memory_order_release); }
            if (request->command == AppCommand::Screenshot || request->command == AppCommand::Gif ||
                request->command == AppCommand::Pin) {
                needForegroundTransfer_ = true;
            }
            queuedPayloadBytes_ += entryBytes;
            buffered_.push_back(std::move(*request));
            return SingleInstance::Accepted;
        }
        case kWmApplyRetireIpc: {
            retired_ = true;
            // Clear window title immediately so FindWindowW stops matching W_apply.
            // Keep the hidden window alive until RunApplyMode exits its message loop
            // so DoneSignalGuard can reliably post kWmApplyWorkerDone (including during WM_ENDSESSION).
            SendMessageW(Handle(), WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L""));
            if (data != 0) {
                auto* snapshot = reinterpret_cast<RetiredIpcSnapshot*>(data);
                snapshot->commands.insert(snapshot->commands.end(), std::make_move_iterator(buffered_.begin()),
                                          std::make_move_iterator(buffered_.end()));
                buffered_.clear();
                baseQueuedCount_ = 0;
                queuedPayloadBytes_ = 0;
                snapshot->exitRequested = snapshot->exitRequested || exitRequested_.load(std::memory_order_acquire);
                snapshot->needForegroundTransfer = snapshot->needForegroundTransfer || needForegroundTransfer_;
            }
            return 1;
        }
        case kWmApplyResumeIpc: {
            if (sessionEnding_.load(std::memory_order_acquire) || data < 0) { return 0; }
            retired_ = false;
            buffered_.clear();
            baseQueuedCount_ = static_cast<std::size_t>(parameter);
            queuedPayloadBytes_ = static_cast<std::size_t>(data);
            SendMessageW(Handle(), WM_SETTEXT, 0, reinterpret_cast<LPARAM>(windowTitle_.c_str()));
            return 1;
        }
        case kWmApplyWorkerDone:
            PostQuitMessage(static_cast<int>(parameter));
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (parameter != 0) {
                retired_ = true;
                SendMessageW(Handle(), WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L""));
                sessionEnding_.store(true, std::memory_order_release);
                if (sessionEndEvent_ != nullptr) { (void)SetEvent(sessionEndEvent_); }
                // Policy A: synchronously wait for worker to complete shutdown rollback before returning.
                if (workerDoneEvent_ != nullptr) {
                    const ULONGLONG deadline = GetTickCount64() + 15000ULL;
                    for (;;) {
                        const ULONGLONG now = GetTickCount64();
                        if (now >= deadline) { break; }
                        const DWORD remaining = static_cast<DWORD>(deadline - now);
                        const DWORD wait = MsgWaitForMultipleObjectsEx(1, &workerDoneEvent_, remaining, QS_SENDMESSAGE,
                                                                       MWMO_INPUTAVAILABLE);
                        if (wait == WAIT_OBJECT_0 || wait == WAIT_TIMEOUT || wait == WAIT_FAILED) { break; }
                        MSG msg{};
                        while (PeekMessageW(&msg, nullptr, kWmApplyRetireIpc, kWmApplyRetireIpc, PM_REMOVE)) {
                            TranslateMessage(&msg);
                            DispatchMessageW(&msg);
                        }
                    }
                }
            }
            return 0;
        default:
            return Window::OnMessage(message, parameter, data);
        }
    }

private:
    std::filesystem::path activeConfigPath_;
    std::wstring windowTitle_;
    std::atomic<bool>& sessionEnding_;
    HANDLE sessionEndEvent_ = nullptr;
    HANDLE workerDoneEvent_ = nullptr;
    std::deque<LaunchOptions> buffered_;
    std::size_t baseQueuedCount_ = 0;
    std::size_t queuedPayloadBytes_ = 0;
    bool retired_ = false;
    std::atomic<bool> exitRequested_{false};
    bool needForegroundTransfer_ = false;
};

enum class ReplaceOutcome {
    Replaced,
    AbortedTargetIntact,
    FailedNeedRestoreCheck,
};

[[nodiscard]] bool
RestoreBackupToTarget(const std::filesystem::path& targetPath, const std::filesystem::path& backupPath,
                      const std::filesystem::path& stagedPath, const std::array<std::uint8_t, 32>& expectedOldSha,
                      const std::array<std::uint8_t, 32>& expectedNewSha, const std::atomic<bool>& sessionEnding,
                      HANDLE sessionEndEvent, bool fastForShutdown, DWORD& outError) noexcept {
    outError = ERROR_SUCCESS;
    std::filesystem::path extBackup;
    std::filesystem::path extTarget;
    std::filesystem::path extStaged;
    try {
        extBackup = ExtendedFilePath(backupPath);
        extTarget = ExtendedFilePath(targetPath);
        if (!stagedPath.empty()) { extStaged = ExtendedFilePath(stagedPath); }
    } catch (...) {
        outError = ERROR_INVALID_NAME;
        return false;
    }

    enum class RestoreStep { Restored, Retry, FailClosed };
    auto tryRestoreOnce = [&]() -> RestoreStep {
        FileIdentity id{};
        std::array<std::uint8_t, 32> sha{};
        const auto backupStatus = InspectNonReparseFileEx(backupPath, id, sha);
        if (backupStatus == FileInspectStatus::IoError) {
            outError = GetLastError() ? GetLastError() : ERROR_SHARING_VIOLATION;
            return RestoreStep::Retry;
        }
        if (backupStatus != FileInspectStatus::Ok || !ConstantTimeBytesEqual(sha, expectedOldSha)) {
            outError = ERROR_FILE_CORRUPT;
            return RestoreStep::FailClosed;
        }

        // Security check: NEVER overwrite a target manually replaced by the user.
        const auto targetStatus = InspectNonReparseFileEx(targetPath, id, sha);
        if (targetStatus == FileInspectStatus::IoError) {
            outError = GetLastError() ? GetLastError() : ERROR_SHARING_VIOLATION;
            return RestoreStep::Retry;
        }
        if (targetStatus == FileInspectStatus::Reparse) {
            outError = ERROR_ACCESS_DENIED;
            return RestoreStep::FailClosed;
        }
        if (targetStatus == FileInspectStatus::NotFound) {
            if (MoveFileExW(extBackup.c_str(), extTarget.c_str(), MOVEFILE_WRITE_THROUGH)) {
                outError = ERROR_SUCCESS;
                return RestoreStep::Restored;
            }
            outError = GetLastError();
            return RestoreStep::Retry;
        }
        if (ConstantTimeBytesEqual(sha, expectedOldSha)) {
            (void)SafeDeleteNonReparseFile(backupPath);
            outError = ERROR_SUCCESS;
            return RestoreStep::Restored;
        }
        if (!ConstantTimeBytesEqual(sha, expectedNewSha)) {
            outError = ERROR_INVALID_DATA;
            return RestoreStep::FailClosed;
        }

        if (MoveFileExW(extBackup.c_str(), extTarget.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            outError = ERROR_SUCCESS;
            return RestoreStep::Restored;
        }
        outError = GetLastError();
        if (!extStaged.empty()) {
            (void)SafeDeleteNonReparseFile(stagedPath);
            if (MoveFileExW(extTarget.c_str(), extStaged.c_str(), MOVEFILE_WRITE_THROUGH)) {
                const DWORD movedAttrs = GetFileAttributesW(extStaged.c_str());
                (void)SetFileAttributesW(extStaged.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
                if (MoveFileExW(extBackup.c_str(), extTarget.c_str(), MOVEFILE_WRITE_THROUGH)) {
                    (void)SafeDeleteNonReparseFile(stagedPath);
                    outError = ERROR_SUCCESS;
                    return RestoreStep::Restored;
                }
                outError = GetLastError();
                if (movedAttrs != INVALID_FILE_ATTRIBUTES) { (void)SetFileAttributesW(extStaged.c_str(), movedAttrs); }
                (void)MoveFileExW(extStaged.c_str(), extTarget.c_str(), MOVEFILE_WRITE_THROUGH);
            } else {
                outError = GetLastError();
            }
        }
        return RestoreStep::Retry;
    };

    constexpr std::array<DWORD, 8> kFastDelaysMs = {40u, 60u, 80u, 100u, 150u, 200u, 250u, 300u};
    constexpr std::array<DWORD, 15> kNormalDelaysMs = {50u,   100u,  150u,  250u,  400u,  600u,  1000u, 1000u,
                                                       1000u, 1000u, 1000u, 1000u, 1000u, 1000u, 1000u};
    const bool useFast = fastForShutdown || sessionEnding.load(std::memory_order_acquire);
    const std::span<const DWORD> delays =
        useFast ? std::span<const DWORD>(kFastDelaysMs) : std::span<const DWORD>(kNormalDelaysMs);
    for (std::size_t attempt = 0; attempt <= delays.size(); ++attempt) {
        const RestoreStep step = tryRestoreOnce();
        if (step == RestoreStep::Restored) { return true; }
        if (step == RestoreStep::FailClosed || attempt == delays.size()) { return false; }
        if (useFast || sessionEndEvent == nullptr) {
            Sleep(delays[attempt]);
        } else if (sessionEnding.load(std::memory_order_acquire) ||
                   WaitForSingleObject(sessionEndEvent, delays[attempt]) == WAIT_OBJECT_0) {
            constexpr std::array<DWORD, 4> kShutdownTailMs = {0u, 50u, 100u, 200u};
            for (const DWORD tailDelay : kShutdownTailMs) {
                if (tailDelay > 0u) { Sleep(tailDelay); }
                const RestoreStep tailStep = tryRestoreOnce();
                if (tailStep == RestoreStep::Restored) { return true; }
                if (tailStep == RestoreStep::FailClosed) { return false; }
            }
            return false;
        }
    }
    return false;
}

[[nodiscard]] ReplaceOutcome
ReplaceExecutableKeepBackup(const std::filesystem::path& targetPath, const std::filesystem::path& stagedPath,
                            const std::filesystem::path& backupPath, const std::array<std::uint8_t, 32>& expectedOldSha,
                            const std::array<std::uint8_t, 32>& expectedNewSha, const std::atomic<bool>& sessionEnding,
                            HANDLE sessionEndEvent, DWORD& outError) noexcept {
    outError = ERROR_SUCCESS;
    std::filesystem::path extTarget;
    std::filesystem::path extStaged;
    std::filesystem::path extBackup;
    try {
        extTarget = ExtendedFilePath(targetPath);
        extStaged = ExtendedFilePath(stagedPath);
        extBackup = ExtendedFilePath(backupPath);
    } catch (...) {
        outError = ERROR_INVALID_NAME;
        return ReplaceOutcome::AbortedTargetIntact;
    }

    // Backoff schedule totals 2600 ms for transient AV/scanner sharing locks.
    constexpr std::array<DWORD, 6> kRetryDelaysMs = {100u, 200u, 300u, 500u, 700u, 800u};
    for (std::size_t attempt = 0; attempt <= kRetryDelaysMs.size(); ++attempt) {
        if (sessionEnding.load(std::memory_order_acquire)) {
            outError = ERROR_SHUTDOWN_IN_PROGRESS;
            return ReplaceOutcome::AbortedTargetIntact;
        }
        if (attempt > 0u) {
            FileIdentity id{};
            std::array<std::uint8_t, 32> sha{};
            FileInspectStatus st = InspectNonReparseFileEx(targetPath, id, sha);
            if (st == FileInspectStatus::Ok && !ConstantTimeBytesEqual(sha, expectedOldSha)) {
                st = FileInspectStatus::Reparse;
            }
            if (st == FileInspectStatus::Ok) {
                st = InspectNonReparseFileEx(stagedPath, id, sha);
                if (st == FileInspectStatus::Ok && !ConstantTimeBytesEqual(sha, expectedNewSha)) {
                    st = FileInspectStatus::Reparse;
                }
            }
            if (st == FileInspectStatus::IoError) {
                const DWORD ioErr = GetLastError();
                outError = (ioErr != ERROR_SUCCESS) ? ioErr : ERROR_SHARING_VIOLATION;
                if (attempt == kRetryDelaysMs.size()) { return ReplaceOutcome::AbortedTargetIntact; }
                if (sessionEndEvent != nullptr) {
                    if (WaitForSingleObject(sessionEndEvent, kRetryDelaysMs[attempt]) == WAIT_OBJECT_0) {
                        outError = ERROR_SHUTDOWN_IN_PROGRESS;
                        return ReplaceOutcome::AbortedTargetIntact;
                    }
                } else {
                    Sleep(kRetryDelaysMs[attempt]);
                }
                continue;
            }
            if (st != FileInspectStatus::Ok) {
                outError = ERROR_INVALID_DATA;
                return ReplaceOutcome::AbortedTargetIntact;
            }
        }
        if (ReplaceFileW(extTarget.c_str(), extStaged.c_str(), extBackup.c_str(), REPLACEFILE_IGNORE_MERGE_ERRORS,
                         nullptr, nullptr)) {
            FileIdentity backupId{};
            std::array<std::uint8_t, 32> backupSha{};
            if (InspectNonReparseFileWithIoRetry(backupPath, backupId, backupSha, sessionEnding, sessionEndEvent) ==
                    FileInspectStatus::Ok &&
                !ConstantTimeBytesEqual(backupSha, expectedOldSha)) {
                DWORD restoreErr = ERROR_SUCCESS;
                (void)RestoreBackupToTarget(targetPath, backupPath, stagedPath, backupSha, expectedNewSha,
                                            sessionEnding, sessionEndEvent, false, restoreErr);
                outError = ERROR_INVALID_DATA;
                return ReplaceOutcome::FailedNeedRestoreCheck;
            }
            return ReplaceOutcome::Replaced;
        }
        outError = GetLastError();

        // Fail-Closed when ReplaceFileW is unsupported by the underlying filesystem.
        if (outError == ERROR_NOT_SUPPORTED || outError == ERROR_INVALID_FUNCTION) {
            return ReplaceOutcome::AbortedTargetIntact;
        }

        // Explicitly distinguish 1176/1177 (target may already be renamed to backup) from 1175.
        if (outError == ERROR_UNABLE_TO_MOVE_REPLACEMENT || outError == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2) {
            DWORD restoreErr = ERROR_SUCCESS;
            (void)RestoreBackupToTarget(targetPath, backupPath, stagedPath, expectedOldSha, expectedNewSha,
                                        sessionEnding, sessionEndEvent, false, restoreErr);
            return ReplaceOutcome::FailedNeedRestoreCheck;
        }

        const bool retryable = (outError == ERROR_SHARING_VIOLATION || outError == ERROR_LOCK_VIOLATION ||
                                outError == ERROR_ACCESS_DENIED || outError == ERROR_UNABLE_TO_REMOVE_REPLACED);
        if (!retryable || attempt == kRetryDelaysMs.size()) {
            if (!FileExistsNonReparse(targetPath) && FileExistsNonReparse(backupPath)) {
                DWORD restoreErr = ERROR_SUCCESS;
                (void)RestoreBackupToTarget(targetPath, backupPath, stagedPath, expectedOldSha, expectedNewSha,
                                            sessionEnding, sessionEndEvent, false, restoreErr);
            }
            return ReplaceOutcome::AbortedTargetIntact;
        }

        if (sessionEndEvent != nullptr) {
            if (WaitForSingleObject(sessionEndEvent, kRetryDelaysMs[attempt]) == WAIT_OBJECT_0) {
                outError = ERROR_SHUTDOWN_IN_PROGRESS;
                return ReplaceOutcome::AbortedTargetIntact;
            }
        } else {
            Sleep(kRetryDelaysMs[attempt]);
        }
    }
    return ReplaceOutcome::AbortedTargetIntact;
}

template <typename PipeOp>
[[nodiscard]] bool WaitPipeOpWithCancel(HANDLE pipe, DWORD timeoutMs, HANDLE processHandle, HANDLE sessionEndEvent,
                                        bool& outSessionEnding, PipeOp&& op) {
    outSessionEnding = false;
    if (sessionEndEvent != nullptr && WaitForSingleObject(sessionEndEvent, 0) == WAIT_OBJECT_0) {
        outSessionEnding = true;
        return false;
    }
    ScopedHandle doneEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!doneEvent.Valid()) { return false; }

    std::atomic<bool> cancelRequested{false};
    bool opOk = false;
    std::thread ioThread([&]() {
        if (!cancelRequested.load(std::memory_order_acquire)) { opOk = op(); }
        (void)SetEvent(doneEvent.Get());
    });

    std::array<HANDLE, 3> waitHandles{};
    std::size_t handleCount = 0;
    waitHandles[handleCount++] = doneEvent.Get();
    if (processHandle != nullptr && handleCount < waitHandles.size()) { waitHandles[handleCount++] = processHandle; }
    if (sessionEndEvent != nullptr && handleCount < waitHandles.size()) {
        waitHandles[handleCount++] = sessionEndEvent;
    }

    const DWORD wait = WaitForMultipleObjects(static_cast<DWORD>(handleCount), waitHandles.data(), FALSE, timeoutMs);
    if (wait == WAIT_OBJECT_0) {
        ioThread.join();
        return opOk;
    }

    if (sessionEndEvent != nullptr && wait == WAIT_OBJECT_0 + static_cast<DWORD>(handleCount) - 1u) {
        outSessionEnding = true;
    }
    cancelRequested.store(true, std::memory_order_release);
    for (;;) {
        (void)CancelIoEx(pipe, nullptr);
        if (WaitForSingleObject(doneEvent.Get(), 20u) == WAIT_OBJECT_0) { break; }
    }
    ioThread.join();
    return false;
}

[[nodiscard]] bool WaitReadHandoffFrameWithCancel(HANDLE pipe, HandoffFrameType expectedType,
                                                  std::uint32_t expectedSequence,
                                                  const std::array<std::uint8_t, 16>& expectedNonce, DWORD timeoutMs,
                                                  HANDLE processHandle, HANDLE sessionEndEvent,
                                                  std::vector<std::uint8_t>& outPayload, bool& outSessionEnding) {
    outPayload.clear();
    HandoffFrameHeader header{};
    std::vector<std::uint8_t> payload;
    const bool ok = WaitPipeOpWithCancel(pipe, timeoutMs, processHandle, sessionEndEvent, outSessionEnding, [&]() {
        return ReadHandoffPipeFrame(pipe, header, payload, expectedType, expectedSequence, &expectedNonce);
    });
    if (ok) { outPayload = std::move(payload); }
    return ok;
}

[[nodiscard]] bool WaitWriteHandoffFrameWithCancel(HANDLE pipe, HandoffFrameType type, std::uint32_t sequence,
                                                   const std::array<std::uint8_t, 16>& nonce,
                                                   std::span<const std::uint8_t> payload, DWORD timeoutMs,
                                                   HANDLE processHandle, HANDLE sessionEndEvent,
                                                   bool& outSessionEnding) {
    outSessionEnding = false;
    const auto frame = EncodeHandoffFrame(type, sequence, nonce, payload);
    if (frame.empty()) { return false; }
    return WaitPipeOpWithCancel(pipe, timeoutMs, processHandle, sessionEndEvent, outSessionEnding,
                                [&]() { return WriteExact(pipe, frame); });
}

} // namespace

std::filesystem::path DefaultUpdateStatePath() {
    std::array<wchar_t, MAX_PATH> buffer{};
    const HRESULT hr = SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, buffer.data());
    if (FAILED(hr) || buffer[0] == L'\0') { return {}; }
    return std::filesystem::path(buffer.data()) / L"VisPick" / L"update-state.ini";
}

// ============================================================================
// RunFetchMode (--internal-update-fetch <hex_hPipeIn> <hex_hPipeOut>)
// ============================================================================

int RunFetchMode(std::span<const std::wstring> arguments) {
    if (arguments.size() != 3u) { return 10; }
    const auto parsedIn = ParseHandleHex(arguments[1]);
    const auto parsedOut = ParseHandleHex(arguments[2]);
    if (!parsedIn.has_value() || !parsedOut.has_value()) { return 11; }

    // Clear inherit flags immediately on startup before any other work.
    if (!ClearHandleInheritFlag(*parsedIn) || !ClearHandleInheritFlag(*parsedOut)) { return 12; }
    ScopedHandle pipeIn(*parsedIn);
    ScopedHandle pipeOut(*parsedOut);
    if (!IsValidPipeHandle(pipeIn.Get()) || !IsValidPipeHandle(pipeOut.Get())) { return 13; }

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    DWORD lockdownError = ERROR_SUCCESS;
    if (!EnableChildSystemDllLockdown(&lockdownError)) { return 14; }

    FetchFrameHeader reqHdr{};
    std::vector<std::uint8_t> reqBytes;
    if (!ReadFetchPipeFrame(pipeIn.Get(), FetchFrameType::Request, 1u, nullptr, reqHdr, reqBytes)) { return 15; }
    const auto req = DecodeFetchRequest(reqBytes);
    if (!req.has_value()) { return 16; }

    // Start minimal cancel-listener thread blocking on pipeIn (parent close/write sets cancelFlag).
    std::atomic<bool> cancelFlag{false};
    std::mutex stagedCleanupMutex;
    std::filesystem::path activeStagedPath;
    bool stagedSentToParent = false;
    ScopedHandle fetchDoneEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!fetchDoneEvent.Valid()) { return 19; }
    std::thread cancelThread([hIn = pipeIn.Get(), hDone = fetchDoneEvent.Get(), &cancelFlag, &stagedCleanupMutex,
                              &activeStagedPath, &stagedSentToParent]() {
        std::uint8_t byte = 0;
        DWORD got = 0;
        (void)ReadFile(hIn, &byte, 1u, &got, nullptr);
        cancelFlag.store(true, std::memory_order_seq_cst);
        if (WaitForSingleObject(hDone, 250u) == WAIT_TIMEOUT) {
            {
                std::lock_guard<std::mutex> lock(stagedCleanupMutex);
                if (!stagedSentToParent && !activeStagedPath.empty()) {
                    (void)SafeDeleteNonReparseFile(activeStagedPath);
                }
            }
            ExitProcess(20u);
        }
    });
    struct CancelJoinGuard {
        HANDLE hIn;
        HANDLE hDone;
        std::thread& t;
        ~CancelJoinGuard() {
            (void)SetEvent(hDone);
            (void)CancelIoEx(hIn, nullptr);
            if (t.joinable()) { t.join(); }
        }
    } cancelGuard{pipeIn.Get(), fetchDoneEvent.Get(), cancelThread};

    FetchResultPayload result;
    result.status = FetchStatus::InternalError;

    const std::filesystem::path targetExe(req->executablePath);
    const std::filesystem::path statePath =
        req->stateFilePath.empty() ? DefaultUpdateStatePath() : std::filesystem::path(req->stateFilePath);
    UpdateStateData state{};
    const StateReadStatus stateReadStatus = LoadUpdateStateFileEx(statePath, state);
    const std::int64_t nowUtc = CurrentUtcSeconds();

    auto writeBackResult = [&]() -> int {
        result.rateLimitResetUtcSec = state.rateLimitResetUtcSec;
        result.backoffUntilUtcSec = state.backoffUntilUtcSec;
        result.lastCheckUtcSec = state.lastCheckUtcSec;
        result.failCount = state.failCount;
        auto encoded = EncodeFetchResult(result);
        bool written = false;
        if (encoded.has_value() && result.status == FetchStatus::Staged) {
            std::unique_lock<std::mutex> lock(stagedCleanupMutex);
            if (cancelFlag.load(std::memory_order_seq_cst)) {
                lock.unlock();
                (void)SafeDeleteNonReparseFile(targetExe.parent_path() / result.stagedFileName);
                result.status = FetchStatus::Cancelled;
                result.stagedFileName.clear();
                result.detail = "Cancelled";
                encoded = EncodeFetchResult(result);
            } else {
                written = WriteFetchPipeFrame(pipeOut.Get(), FetchFrameType::Result, 2u, reqHdr.nonce, *encoded);
                stagedSentToParent = written;
            }
        }
        if (encoded.has_value() && result.status != FetchStatus::Staged) {
            written = WriteFetchPipeFrame(pipeOut.Get(), FetchFrameType::Result, 2u, reqHdr.nonce, *encoded);
        }
        if (!written) {
            if (result.status == FetchStatus::Staged && !result.stagedFileName.empty()) {
                (void)SafeDeleteNonReparseFile(targetExe.parent_path() / result.stagedFileName);
            }
            return encoded.has_value() ? 18 : 17;
        }
        return 0;
    };

    if (stateReadStatus == StateReadStatus::IoError) {
        const DWORD ioErr = GetLastError();
        result.status = FetchStatus::TargetNotWritable;
        result.win32Error = (ioErr != ERROR_SUCCESS) ? ioErr : ERROR_SHARING_VIOLATION;
        result.detail = "Update state file is temporarily unreadable";
        return writeBackResult();
    }

    if (state.rateLimitResetUtcSec > nowUtc) {
        result.status = FetchStatus::RateLimited;
        result.detail = "Rate limit window active";
        return writeBackResult();
    }

    TransportOptions transportOpts;
    transportOpts.userAgent = L"VisPick/" VISPICK_PRODUCT_VERSION_W;
    UrlPolicyOptions urlPolicy{};
#ifdef VISPICK_UPDATE_TEST_HOOKS
    if (const std::wstring baseUrlW = ReadTestEnvString(L"VISPICK_UPDATE_TEST_API_BASE"); !baseUrlW.empty()) {
        std::string ascii;
        bool asciiOk = true;
        for (const wchar_t ch : baseUrlW) {
            if (ch == 0u || ch > 0x7Fu) {
                asciiOk = false;
                break;
            }
            ascii.push_back(static_cast<char>(ch));
        }
        if (asciiOk) {
            transportOpts.allowLoopbackHttp = true;
            transportOpts.apiBaseUrlOverride = std::move(ascii);
            urlPolicy.allowLoopbackHttp = true;
        }
    }
    if (const auto t = ReadTestEnvDword(L"VISPICK_UPDATE_TEST_META_TIMEOUT_MS")) {
        transportOpts.metadataWallTimeoutMs = *t;
    }
    if (const auto t = ReadTestEnvDword(L"VISPICK_UPDATE_TEST_DL_TIMEOUT_MS")) {
        transportOpts.downloadWallTimeoutMs = *t;
    }
#endif

    const std::string etagToSend = ShouldSendEtag(state, req->currentVersion) ? state.etag : std::string{};
    const auto metaResp = FetchReleaseMetadata(transportOpts, etagToSend, cancelFlag);

    if (metaResp.meta.error == HttpErrorKind::Cancelled || cancelFlag.load(std::memory_order_acquire)) {
        result.status = FetchStatus::Cancelled;
        result.detail = "Cancelled";
        return writeBackResult();
    }
    if (!metaResp.meta.Ok()) {
        RecordCheckFailure(state, nowUtc, metaResp.meta.httpStatus, metaResp.meta.retryAfterSec,
                           metaResp.meta.rateLimitResetUtcSec);
        (void)SaveUpdateStateFile(statePath, state);
        result.status = FetchStatus::NetworkError;
        result.httpStatus = metaResp.meta.httpStatus;
        result.win32Error = metaResp.meta.win32Error;
        result.detail = metaResp.meta.detail;
        return writeBackResult();
    }
    if (metaResp.meta.httpStatus == 304) {
        RecordCheckNotModified(state, nowUtc, metaResp.meta.etag);
        (void)SaveUpdateStateFile(statePath, state);
        result.httpStatus = 304;
        const auto cachedVer = ParseVersion(state.cachedLatestVersion);
        if (cachedVer.has_value() && *cachedVer > req->currentVersion &&
            IsUpdateBlocked(state, *cachedVer, state.blockedSha256)) {
            result.status = FetchStatus::Blocked;
            result.latestVersion = *cachedVer;
            result.detail = "Cached candidate version is in failure blocklist";
        } else {
            result.status = FetchStatus::UpToDate;
            result.latestVersion = req->currentVersion;
        }
        return writeBackResult();
    }
    if (metaResp.meta.httpStatus == 403 || metaResp.meta.httpStatus == 429) {
        RecordCheckFailure(state, nowUtc, metaResp.meta.httpStatus, metaResp.meta.retryAfterSec,
                           metaResp.meta.rateLimitResetUtcSec);
        (void)SaveUpdateStateFile(statePath, state);
        result.status = FetchStatus::RateLimited;
        result.httpStatus = metaResp.meta.httpStatus;
        result.detail = "GitHub API rate limited";
        return writeBackResult();
    }
    if (metaResp.meta.httpStatus != 200) {
        RecordCheckFailure(state, nowUtc, metaResp.meta.httpStatus);
        (void)SaveUpdateStateFile(statePath, state);
        result.status = FetchStatus::NetworkError;
        result.httpStatus = metaResp.meta.httpStatus;
        result.detail = "Unexpected HTTP status";
        return writeBackResult();
    }

    const auto parsed = ParseLatestReleaseJson(metaResp.body, urlPolicy);
    if (!parsed.Ok()) {
        RecordCheckFailure(state, nowUtc, 0);
        (void)SaveUpdateStateFile(statePath, state);
        result.status = FetchStatus::MetadataError;
        result.detail = parsed.message;
        return writeBackResult();
    }

    const ReleaseMetadata& rel = *parsed.release;
    const bool isNewer = rel.version > req->currentVersion;
    const bool isBlocked = isNewer && IsUpdateBlocked(state, rel.version, rel.expectedSha256);
    RecordCheckSuccess(state, nowUtc, metaResp.meta.etag, rel.version);
    if (isNewer && !isBlocked) {
        state.etag.clear();
        if (ParseVersion(state.blockedVersion) == rel.version) {
            state.blockedVersion.clear();
            state.blockedSha256.clear();
        }
    }
    DWORD stateSaveErr = ERROR_SUCCESS;
    const bool stateSaved = SaveUpdateStateFile(statePath, state, &stateSaveErr);
    result.latestVersion = rel.version;

    if (!isNewer) {
        result.status = FetchStatus::UpToDate;
        return writeBackResult();
    }

    if (isBlocked) {
        result.status = FetchStatus::Blocked;
        result.detail = "Candidate version is in failure blocklist";
        return writeBackResult();
    }

    // User Decision #1: when AutoUpdate=false (downloadAllowed=false), report availability ONLY.
    if (!req->downloadAllowed) {
        result.status = FetchStatus::UpdateAvailableNoAuto;
        return writeBackResult();
    }

    // Fail-closed: if update-state.ini cannot be written, we cannot persist an anti-loop
    // failure blocklist if the upgrade rolls back. Refuse to download or stage.
    if (!stateSaved) {
        result.status = FetchStatus::TargetNotWritable;
        result.win32Error = (stateSaveErr != ERROR_SUCCESS) ? stateSaveErr : ERROR_ACCESS_DENIED;
        result.detail = "Update state file is not writable";
        return writeBackResult();
    }
    if (!IsSupportedUpdateExecutableName(targetExe.filename().native())) {
        result.status = FetchStatus::TargetNotWritable;
        result.win32Error = ERROR_FILENAME_EXCED_RANGE;
        result.detail = "Target executable filename exceeds supported length";
        return writeBackResult();
    }

    // Verify companion .sha256 if digest wasn't already verified via GitHub asset.digest.
    if (!rel.digestVerified && rel.companionSha256Asset.has_value()) {
        const auto shaResp =
            FetchCompanionSha256(transportOpts, rel.version, rel.companionSha256Asset->browserDownloadUrl, cancelFlag);
        if (shaResp.meta.error == HttpErrorKind::Cancelled || cancelFlag.load(std::memory_order_acquire)) {
            result.status = FetchStatus::Cancelled;
            return writeBackResult();
        }
        if (!shaResp.meta.Ok() || shaResp.meta.httpStatus != 200 ||
            !VerifySha256Asset(shaResp.body, rel.exeAsset.name, rel.expectedSha256)) {
            RecordCheckFailure(state, nowUtc, shaResp.meta.httpStatus);
            (void)SaveUpdateStateFile(statePath, state);
            result.status = FetchStatus::HashMismatch;
            result.detail = "Companion .sha256 verification failed";
            return writeBackResult();
        }
    }

    // Pre-download check: target exe not read-only / not reparse point, directory writable & deletable.
    DWORD writableErr = ERROR_SUCCESS;
    if (!ProbeTargetAndDirectoryWritable(targetExe, writableErr)) {
        result.status = FetchStatus::TargetNotWritable;
        result.win32Error = writableErr;
        result.detail = "Target executable or directory is not writable";
        return writeBackResult();
    }

    const std::wstring stagedName = MakeUniqueSiblingBareName(L".vispick-upd-", L".tmp");
    if (stagedName.empty()) {
        result.status = FetchStatus::InternalError;
        result.detail = "Failed generating staging filename";
        return writeBackResult();
    }
    const std::filesystem::path stagedPath = targetExe.parent_path() / stagedName;
    std::filesystem::path extStaged;
    try {
        extStaged = ExtendedFilePath(stagedPath);
    } catch (...) {
        result.status = FetchStatus::InternalError;
        return writeBackResult();
    }

    ScopedHandle hStaged;
    DWORD stagedCreateErr = ERROR_SUCCESS;
    {
        std::unique_lock<std::mutex> lock(stagedCleanupMutex);
        if (cancelFlag.load(std::memory_order_seq_cst)) {
            lock.unlock();
            result.status = FetchStatus::Cancelled;
            result.detail = "Cancelled";
            return writeBackResult();
        }
        hStaged.Reset(CreateFileW(extStaged.c_str(), GENERIC_WRITE | GENERIC_READ | DELETE, FILE_SHARE_DELETE, nullptr,
                                  CREATE_NEW, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr));
        if (hStaged.Valid()) {
            activeStagedPath = stagedPath;
        } else {
            stagedCreateErr = GetLastError();
        }
    }
    if (!hStaged.Valid()) {
        result.status = FetchStatus::TargetNotWritable;
        result.win32Error = stagedCreateErr;
        result.detail = "Cannot create staging file";
        return writeBackResult();
    }

    auto discardStaged = [&]() noexcept {
        if (hStaged.Valid()) {
            FILE_DISPOSITION_INFO disp{TRUE};
            (void)SetFileInformationByHandle(hStaged.Get(), FileDispositionInfo, &disp, sizeof(disp));
            hStaged.Reset();
        }
        (void)SafeDeleteNonReparseFile(stagedPath);
    };

    const auto dlMeta = DownloadExecutableToHandle(transportOpts, rel.version, rel.exeAsset.browserDownloadUrl,
                                                   rel.expectedSize, hStaged.Get(), cancelFlag);
    if (dlMeta.error == HttpErrorKind::Cancelled || cancelFlag.load(std::memory_order_acquire)) {
        discardStaged();
        result.status = FetchStatus::Cancelled;
        result.detail = "Download cancelled";
        return writeBackResult();
    }
    if (!dlMeta.Ok() || dlMeta.httpStatus != 200) {
        discardStaged();
        RecordCheckFailure(state, nowUtc, dlMeta.httpStatus, dlMeta.retryAfterSec, dlMeta.rateLimitResetUtcSec);
        (void)SaveUpdateStateFile(statePath, state);
        result.status = (dlMeta.httpStatus == 403 || dlMeta.httpStatus == 429) ? FetchStatus::RateLimited
                                                                               : FetchStatus::NetworkError;
        result.httpStatus = dlMeta.httpStatus;
        result.win32Error = dlMeta.win32Error;
        result.detail = dlMeta.detail;
        return writeBackResult();
    }

    if (!FlushFileBuffers(hStaged.Get())) {
        const DWORD flushErr = GetLastError();
        discardStaged();
        result.status = FetchStatus::TargetNotWritable;
        result.win32Error = flushErr;
        result.detail = "FlushFileBuffers failed on staging file";
        return writeBackResult();
    }
    hStaged.Reset();

    // Post-flush on-disk verification: BCrypt SHA-256 + UpdatePeVerify.
    FileIdentity stagedId{};
    std::array<std::uint8_t, 32> actualSha{};
    std::vector<std::uint8_t> peBytes;
    if (!InspectNonReparseFile(stagedPath, stagedId, actualSha, &peBytes, kMaxDownloadExeBytes) ||
        stagedId.fileSize != rel.expectedSize) {
        discardStaged();
        RecordCheckFailure(state, nowUtc, 0);
        (void)SaveUpdateStateFile(statePath, state);
        result.status = FetchStatus::HashMismatch;
        result.detail = "Failed reading flushed staging file";
        return writeBackResult();
    }

    if (!ConstantTimeHexEqual(BytesToLowerHex(actualSha), rel.expectedSha256)) {
        discardStaged();
        RecordCheckFailure(state, nowUtc, 0);
        (void)SaveUpdateStateFile(statePath, state);
        result.status = FetchStatus::HashMismatch;
        result.detail = "Downloaded executable SHA-256 mismatch";
        return writeBackResult();
    }

    const auto peResult = VerifyPeVersionInfo(peBytes, rel.version, req->currentVersion);
    if (!peResult.Ok() || peResult.info.translationKey != L"040904B0") {
        discardStaged();
        RecordCheckFailure(state, nowUtc, 0);
        (void)SaveUpdateStateFile(statePath, state);
        result.status = FetchStatus::PeVerifyFailed;
        result.detail = peResult.Ok() ? "PE translation key is not 040904B0" : peResult.message;
        return writeBackResult();
    }

    if (cancelFlag.load(std::memory_order_acquire)) {
        discardStaged();
        result.status = FetchStatus::Cancelled;
        result.detail = "Cancelled";
        return writeBackResult();
    }

    result.status = FetchStatus::Staged;
    result.stagedFileName = stagedName;
    result.expectedSha256 = actualSha;
    result.stagedIdentity = stagedId;
    return writeBackResult();
}

// ============================================================================
// RunApplyMode (--internal-update-apply <hex_hMutex> <hex_hPipeIn> <hex_hPipeOut>)
// ============================================================================

int RunApplyMode(std::span<const std::wstring> arguments) {
    if (arguments.size() != 4u) { return 20; }
    const auto parsedMutex = ParseHandleHex(arguments[1]);
    const auto parsedIn = ParseHandleHex(arguments[2]);
    const auto parsedOut = ParseHandleHex(arguments[3]);
    if (!parsedMutex.has_value() || !parsedIn.has_value() || !parsedOut.has_value()) { return 21; }

    if (!ClearHandleInheritFlag(*parsedIn) || !ClearHandleInheritFlag(*parsedOut)) { return 22; }
    ScopedHandle pipeIn(*parsedIn);
    ScopedHandle pipeOut(*parsedOut);
    if (!IsValidPipeHandle(pipeIn.Get()) || !IsValidPipeHandle(pipeOut.Get())) { return 23; }

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (!EnableChildSystemDllLockdown()) { return 24; }

    const std::wstring identity = EffectiveInstanceIdentity();
    std::optional<SingleInstance> adoptedInstance;
    try {
        adoptedInstance.emplace(SingleInstance::AdoptForUpdate(*parsedMutex, identity));
    } catch (...) { return 25; }

    HandoffFrameHeader initHdr{};
    std::vector<std::uint8_t> initBytes;
    if (!ReadHandoffPipeFrame(pipeIn.Get(), initHdr, initBytes, HandoffFrameType::OldToApplyInit, 1u, nullptr)) {
        return 26;
    }
    const auto init = DecodeOldToApplyInit(initBytes);
    if (!init.has_value()) { return 27; }
    if (init->windowTitle != adoptedInstance->WindowTitle()) { return 28; }
    if (init->oldPid == GetCurrentProcessId()) { return 29; }

    // Open old process handle BEFORE sending APPLY_TO_OLD_ARMED to prevent PID reuse.
    ScopedHandle hOldProcess(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, init->oldPid));
    if (!hOldProcess.Valid()) { return 30; }

    // Verify same session, same user SID, and integrity level >= Medium (S-1-16-8192+).
    DWORD selfSession = 0;
    DWORD oldSession = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &selfSession) ||
        !ProcessIdToSessionId(init->oldPid, &oldSession) || selfSession != oldSession) {
        return 31;
    }
    std::wstring selfSid;
    std::wstring oldSid;
    if (!QueryTokenUserSidString(GetCurrentProcess(), selfSid) || !QueryTokenUserSidString(hOldProcess.Get(), oldSid) ||
        selfSid != oldSid || !VerifyTokenIntegrityAtLeastMedium(hOldProcess.Get())) {
        return 32;
    }

    // Verify FindWindowW belongs to oldPid.
    const HWND oldWindow = FindWindowW(SingleInstance::MainWindowClass, adoptedInstance->WindowTitle().c_str());
    DWORD windowPid = 0;
    if (oldWindow == nullptr || GetWindowThreadProcessId(oldWindow, &windowPid) == 0u || windowPid != init->oldPid) {
        return 33;
    }

    const std::filesystem::path targetExe(init->targetExePath);
    const std::filesystem::path targetDir = targetExe.parent_path();
    const std::wstring targetFilename = targetExe.filename().native();
    if (!IsSupportedUpdateExecutableName(targetFilename)) { return 34; }

    const auto txnRes = ReadAndVerifyTxnRecord(targetDir, targetFilename);
    if (txnRes.status != TxnReadStatus::Ok) { return 35; }
    UpdateTxnRecord txn = txnRes.record;
    if (txn.phase != static_cast<std::uint32_t>(TxnPhase::Prepared) || txn.sessionNonce != initHdr.nonce) { return 36; }
    if (!ConstantTimeBytesEqual(txn.oldExeSha256, init->oldExeSha256) ||
        !ConstantTimeBytesEqual(txn.newExeSha256, init->newExeSha256)) {
        return 37;
    }
    const auto txnStaged = ReadFixedBareFilename(txn.stagedName);
    const auto txnBackup = ReadFixedBareFilename(txn.backupName);
    const auto txnApply = ReadFixedBareFilename(txn.applyCopyName);
    if (!txnStaged.has_value() || !txnBackup.has_value() || !txnApply.has_value() ||
        !CaseInsensitiveFilenameEqual(*txnStaged, init->stagedName) ||
        !CaseInsensitiveFilenameEqual(*txnBackup, init->backupName) ||
        !CaseInsensitiveFilenameEqual(*txnApply, init->applyCopyName)) {
        return 38;
    }

    // Verify selfExe != targetExe (not same file object), same dir, and SHA-256(self) == SHA-256(target) == txn.old.
    const std::filesystem::path selfExe = ExecutablePath();
    if (!CaseInsensitiveFilenameEqual(selfExe.parent_path().native(), targetDir.native()) ||
        !CaseInsensitiveFilenameEqual(selfExe.filename().native(), init->applyCopyName)) {
        return 39;
    }
    FileIdentity selfId{};
    FileIdentity targetId{};
    std::array<std::uint8_t, 32> selfSha{};
    std::array<std::uint8_t, 32> targetSha{};
    std::vector<std::uint8_t> selfBytes;
    if (!InspectNonReparseFile(selfExe, selfId, selfSha, &selfBytes, kMaxDownloadExeBytes) ||
        !InspectNonReparseFile(targetExe, targetId, targetSha) || SameFileObject(selfId, targetId) ||
        !ConstantTimeBytesEqual(selfSha, targetSha) || !ConstantTimeBytesEqual(selfSha, txn.oldExeSha256)) {
        return 40;
    }
    const auto selfPeVerify = VerifyPeVersionInfo(selfBytes, init->oldVersion, SemVer{0, 0, 0});
    selfBytes.clear();
    selfBytes.shrink_to_fit();
    if (!selfPeVerify.Ok() || selfPeVerify.info.translationKey != L"040904B0") { return 40; }

    // Verify stagedExe: same directory, non-reparse, SHA-256 == txn.newExeSha256, full UpdatePeVerify.
    const std::filesystem::path stagedPath = targetDir / init->stagedName;
    const std::filesystem::path backupPath = targetDir / init->backupName;

    FileIdentity stagedId{};
    std::array<std::uint8_t, 32> stagedSha{};
    std::vector<std::uint8_t> stagedBytes;
    if (!InspectNonReparseFile(stagedPath, stagedId, stagedSha, &stagedBytes, kMaxDownloadExeBytes) ||
        !ConstantTimeBytesEqual(stagedSha, txn.newExeSha256)) {
        return 41;
    }
    const auto peVerify = VerifyPeVersionInfo(stagedBytes, init->targetVersion, init->oldVersion);
    if (!peVerify.Ok() || peVerify.info.translationKey != L"040904B0") { return 42; }
    stagedBytes.clear();
    stagedBytes.shrink_to_fit();

    // Send APPLY_TO_OLD_ARMED and wait strictly for OLD_TO_APPLY_GO.
    if (!WriteHandoffPipeFrame(pipeOut.Get(), HandoffFrameType::ApplyToOldArmed, 2u, initHdr.nonce)) { return 43; }

    HandoffFrameHeader goHdr{};
    std::vector<std::uint8_t> goPayload;
    if (!ReadHandoffPipeFrame(pipeIn.Get(), goHdr, goPayload, std::nullopt, 3u, &initHdr.nonce) ||
        goHdr.type != static_cast<std::uint16_t>(HandoffFrameType::OldToApplyGo)) {
        // ABORT or broken pipe before GO: NEVER touch T. Keep .txn(Prepared) intact while Apply
        // is still running so P_old (sendAbortAndCleanup / sendGo) or cold-start recovery cleans
        // applyCopyPath first and then .txn without orphaning applyCopyPath.
        return 0;
    }

    // Close P_old pipes now that GO is confirmed.
    pipeIn.Reset();
    pipeOut.Reset();

    std::atomic<bool> sessionEnding{false};
    ScopedHandle sessionEndEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle workerDoneEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!sessionEndEvent.Valid() || !workerDoneEvent.Valid()) { return 44; }

    ApplyProxyWindow proxyWindow(init->configPath, sessionEnding, sessionEndEvent.Get(), workerDoneEvent.Get());
    try {
        proxyWindow.CreateHidden(adoptedInstance->WindowTitle());
    } catch (...) { return 45; }
    const HWND proxyHwnd = proxyWindow.Handle();

    DWORD readyTimeoutMs = kDefaultReadyTimeoutMs;
    DWORD ackTimeoutMs = kDefaultAckTimeoutMs;
#ifdef VISPICK_UPDATE_TEST_HOOKS
    if (const auto t = ReadTestEnvDword(L"VISPICK_UPDATE_TEST_READY_TIMEOUT_MS")) { readyTimeoutMs = *t; }
    if (const auto t = ReadTestEnvDword(L"VISPICK_UPDATE_TEST_ACK_TIMEOUT_MS")) { ackTimeoutMs = *t; }
#endif

    int workerExitCode = 0;

    std::thread worker([&]() {
        struct DoneSignalGuard {
            HANDLE doneEv;
            HWND hwnd;
            int& exitCode;
            ~DoneSignalGuard() {
                (void)SetEvent(doneEv);
                PostMessageW(hwnd, kWmApplyWorkerDone, static_cast<WPARAM>(exitCode), 0);
            }
        } doneSignal{workerDoneEvent.Get(), proxyHwnd, workerExitCode};

        bool proxyRetired = false;
        RetiredIpcSnapshot retiredSnapshot{};
        auto ensureProxyRetired = [&]() -> bool {
            if (proxyRetired) { return true; }
            DWORD_PTR result = 0;
            if (SendMessageTimeoutW(proxyHwnd, kWmApplyRetireIpc, 0, reinterpret_cast<LPARAM>(&retiredSnapshot),
                                    SMTO_BLOCK, 5000u, &result) != 0 &&
                result == 1u) {
                proxyRetired = true;
                return true;
            }
            return false;
        };
        auto isExitAlreadyRequested = [&]() noexcept -> bool {
            return retiredSnapshot.exitRequested || proxyWindow.ExitRequested();
        };
        constexpr DWORD kHandoffPipeBufferBytes = 65536u;
        auto tryHandoffToRecoveredOldOnce = [&](bool suppressAutoUpdate) -> bool {
            if (sessionEnding.load(std::memory_order_acquire)) { return false; }

            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
            HANDLE rawToOldRead = nullptr;
            HANDLE rawToOldWrite = nullptr;
            HANDLE rawFromOldRead = nullptr;
            HANDLE rawFromOldWrite = nullptr;
            if (!CreatePipe(&rawToOldRead, &rawToOldWrite, &sa, kHandoffPipeBufferBytes) ||
                !CreatePipe(&rawFromOldRead, &rawFromOldWrite, &sa, kHandoffPipeBufferBytes)) {
                if (rawToOldRead != nullptr) { CloseHandle(rawToOldRead); }
                if (rawToOldWrite != nullptr) { CloseHandle(rawToOldWrite); }
                if (rawFromOldRead != nullptr) { CloseHandle(rawFromOldRead); }
                if (rawFromOldWrite != nullptr) { CloseHandle(rawFromOldWrite); }
                return false;
            }
            ScopedHandle toOldRead(rawToOldRead);
            ScopedHandle toOldWrite(rawToOldWrite);
            ScopedHandle fromOldRead(rawFromOldRead);
            ScopedHandle fromOldWrite(rawFromOldWrite);

            PROCESS_INFORMATION piOld{};
            bool spawned = false;
            try {
                auto mutexShare = adoptedInstance->ShareForUpdate();
                std::array<HANDLE, 3> childHandles{mutexShare.Handle(), toOldRead.Get(), fromOldWrite.Get()};
                const std::vector<std::wstring> oldArgs{
                    L"--internal-updated-silent", FormatHandleHex(mutexShare.Handle()),
                    FormatHandleHex(toOldRead.Get()), FormatHandleHex(fromOldWrite.Get())};
                spawned = SpawnWithHandleList(targetExe, oldArgs, childHandles, piOld);
            } catch (...) { spawned = false; }
            toOldRead.Reset();
            fromOldWrite.Reset();
            if (!spawned) { return false; }

            ScopedHandle hOldRecovered(piOld.hProcess);
            if (piOld.hThread != nullptr) { CloseHandle(piOld.hThread); }

            auto abortRecoveredChild = [&]() noexcept {
                if (hOldRecovered.Valid()) {
                    (void)TerminateProcess(hOldRecovered.Get(), 1u);
                    (void)WaitForSingleObject(hOldRecovered.Get(), 3000u);
                }
            };

            ApplyToNewInitPayload oldInit;
            oldInit.applyPid = GetCurrentProcessId();
            oldInit.oldVersion = init->oldVersion;
            oldInit.targetVersion = init->oldVersion;
            oldInit.performanceLogging = init->performanceLogging;
            oldInit.suppressAutoUpdate = suppressAutoUpdate;
            oldInit.targetExePath = init->targetExePath;
            oldInit.configPath = init->configPath;
            oldInit.explicitConfigPath = init->explicitConfigPath;
            oldInit.stateFilePath = init->stateFilePath;
            oldInit.windowTitle = init->windowTitle;
            oldInit.applyCopyName = init->applyCopyName;
            oldInit.txnFileName = TxnFilenameForExecutable(targetFilename);
            const auto encodedOldInit = EncodeApplyToNewInit(oldInit);
            bool initShutdown = false;
            if (!encodedOldInit.has_value() ||
                !WaitWriteHandoffFrameWithCancel(toOldWrite.Get(), HandoffFrameType::ApplyToNewInit, 4u, initHdr.nonce,
                                                 *encodedOldInit, readyTimeoutMs, hOldRecovered.Get(),
                                                 sessionEndEvent.Get(), initShutdown)) {
                abortRecoveredChild();
                return false;
            }

            std::vector<std::uint8_t> readyPayload;
            bool readyShutdown = false;
            if (!WaitReadHandoffFrameWithCancel(fromOldRead.Get(), HandoffFrameType::NewToApplyReady, 5u, initHdr.nonce,
                                                readyTimeoutMs, hOldRecovered.Get(), sessionEndEvent.Get(),
                                                readyPayload, readyShutdown)) {
                abortRecoveredChild();
                return false;
            }
            if (readyShutdown || sessionEnding.load(std::memory_order_acquire)) {
                abortRecoveredChild();
                return false;
            }

            if (!ensureProxyRetired()) {
                abortRecoveredChild();
                return false;
            }
            if (retiredSnapshot.needForegroundTransfer) { (void)AllowSetForegroundWindow(piOld.dwProcessId); }

            ApplyToNewTakeoverPayload takeover;
            takeover.exitRequested = retiredSnapshot.exitRequested;
            takeover.needForegroundTransfer = retiredSnapshot.needForegroundTransfer;
            takeover.commands = retiredSnapshot.commands;
            const auto encodedTakeover = EncodeApplyToNewTakeover(takeover);
            bool takeoverWriteShutdown = false;
            if (!encodedTakeover.has_value() ||
                !WaitWriteHandoffFrameWithCancel(toOldWrite.Get(), HandoffFrameType::ApplyToNewTakeover, 6u,
                                                 initHdr.nonce, *encodedTakeover, ackTimeoutMs, hOldRecovered.Get(),
                                                 sessionEndEvent.Get(), takeoverWriteShutdown)) {
                abortRecoveredChild();
                return false;
            }

            std::vector<std::uint8_t> ackPayload;
            bool ackShutdown = false;
            if (!WaitReadHandoffFrameWithCancel(fromOldRead.Get(), HandoffFrameType::NewToApplyAck, 7u, initHdr.nonce,
                                                ackTimeoutMs, hOldRecovered.Get(), sessionEndEvent.Get(), ackPayload,
                                                ackShutdown)) {
                abortRecoveredChild();
                return false;
            }
            return true;
        };
        auto handoffToRecoveredOld = [&](bool suppressAutoUpdate) -> bool {
            if (sessionEnding.load(std::memory_order_acquire)) { return false; }

            // Ensure .txn is persisted in RolledBack phase (keeping oldVersion < targetVersion valid)
            // and do NOT delete .txn while Apply is still running.
            if (txn.phase != static_cast<std::uint32_t>(TxnPhase::RolledBack)) {
                txn.phase = static_cast<std::uint32_t>(TxnPhase::RolledBack);
                ++txn.sequence;
                txn.updatedUtcSec = CurrentUtcSeconds();
                (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);
            }

            for (int attempt = 0; attempt < 2; ++attempt) {
                if (attempt > 0 && (WaitForSingleObject(sessionEndEvent.Get(), 200u) == WAIT_OBJECT_0 ||
                                    sessionEnding.load(std::memory_order_acquire))) {
                    return false;
                }
                if (tryHandoffToRecoveredOldOnce(suppressAutoUpdate)) { return true; }
                if (sessionEnding.load(std::memory_order_acquire)) { return false; }
            }
            return false;
        };

        // 1) Wait for P_old to exit (also waking on WM_ENDSESSION).
        std::array<HANDLE, 2> oldWait{hOldProcess.Get(), sessionEndEvent.Get()};
        const DWORD oldWaitRes = WaitForMultipleObjects(2, oldWait.data(), FALSE, kDefaultOldExitTimeoutMs);
        if (oldWaitRes != WAIT_OBJECT_0 || sessionEnding.load(std::memory_order_acquire)) {
            // Policy A in Prepared phase: NEVER replace T; clean staged and leave .txn(RolledBack)
            // so next cold start cleans applyCopyName and .txn once Apply has exited.
            (void)SafeDeleteNonReparseFile(stagedPath);
            const bool isShutdown = (oldWaitRes == WAIT_OBJECT_0 + 1u) || sessionEnding.load(std::memory_order_acquire);
            txn.phase = static_cast<std::uint32_t>(TxnPhase::RolledBack);
            ++txn.sequence;
            txn.lastWin32Error = isShutdown ? ERROR_SHUTDOWN_IN_PROGRESS : ERROR_TIMEOUT;
            txn.updatedUtcSec = CurrentUtcSeconds();
            (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);
            ensureProxyRetired();
            workerExitCode = isShutdown ? 0 : 46;
            return;
        }
        hOldProcess.Reset();

        // 2) Re-verify T and staged FileIdentity + SHA-256 right before replacement.
        FileIdentity reTargetId{};
        FileIdentity reStagedId{};
        std::array<std::uint8_t, 32> reTargetSha{};
        std::array<std::uint8_t, 32> reStagedSha{};
        const bool targetIntactOld = InspectNonReparseFileWithIoRetry(targetExe, reTargetId, reTargetSha, sessionEnding,
                                                                      sessionEndEvent.Get()) == FileInspectStatus::Ok &&
                                     SameFileObject(reTargetId, targetId) &&
                                     ConstantTimeBytesEqual(reTargetSha, txn.oldExeSha256);
        const bool stagedIntactNew =
            !sessionEnding.load(std::memory_order_acquire) &&
            InspectNonReparseFileWithIoRetry(stagedPath, reStagedId, reStagedSha, sessionEnding,
                                             sessionEndEvent.Get()) == FileInspectStatus::Ok &&
            SameFileObject(reStagedId, stagedId) && ConstantTimeBytesEqual(reStagedSha, txn.newExeSha256);
        if (sessionEnding.load(std::memory_order_acquire) || !targetIntactOld || !stagedIntactNew) {
            (void)SafeDeleteNonReparseFile(stagedPath);
            const bool isShutdown = sessionEnding.load(std::memory_order_acquire);
            txn.phase = static_cast<std::uint32_t>(TxnPhase::RolledBack);
            ++txn.sequence;
            txn.lastWin32Error = isShutdown ? ERROR_SHUTDOWN_IN_PROGRESS : ERROR_INVALID_DATA;
            txn.updatedUtcSec = CurrentUtcSeconds();
            (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);
            if (targetIntactOld && !isShutdown && !isExitAlreadyRequested()) {
                if (!handoffToRecoveredOld(false)) { ensureProxyRetired(); }
            } else {
                ensureProxyRetired();
            }
            workerExitCode = isShutdown ? 0 : 47;
            return;
        }

        // 3) Atomic replacement keeping backup.
        DWORD replaceErr = ERROR_SUCCESS;
        const ReplaceOutcome replaced =
            ReplaceExecutableKeepBackup(targetExe, stagedPath, backupPath, txn.oldExeSha256, txn.newExeSha256,
                                        sessionEnding, sessionEndEvent.Get(), replaceErr);
        if (replaced != ReplaceOutcome::Replaced) {
            (void)SafeDeleteNonReparseFile(stagedPath);
            FileIdentity afterTargetId{};
            std::array<std::uint8_t, 32> afterTargetSha{};
            const bool targetStillOld =
                InspectNonReparseFileWithIoRetry(targetExe, afterTargetId, afterTargetSha, sessionEnding,
                                                 sessionEndEvent.Get()) == FileInspectStatus::Ok &&
                ConstantTimeBytesEqual(afterTargetSha, txn.oldExeSha256);
            if (!targetStillOld && !FileExistsNonReparse(targetExe) && FileExistsNonReparse(backupPath)) {
                ensureProxyRetired();
                txn.phase = static_cast<std::uint32_t>(TxnPhase::RollingBack);
                ++txn.sequence;
                ++txn.rollbackAttempts;
                txn.lastWin32Error = replaceErr;
                txn.updatedUtcSec = CurrentUtcSeconds();
                (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);
            } else {
                const bool isShutdown = sessionEnding.load(std::memory_order_acquire);
                txn.phase = static_cast<std::uint32_t>(TxnPhase::RolledBack);
                ++txn.sequence;
                txn.lastWin32Error = replaceErr;
                txn.updatedUtcSec = CurrentUtcSeconds();
                (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);
                if (targetStillOld && !isShutdown && !isExitAlreadyRequested()) {
                    if (!handoffToRecoveredOld(false)) { ensureProxyRetired(); }
                } else {
                    ensureProxyRetired();
                }
            }
            workerExitCode = sessionEnding.load(std::memory_order_acquire) ? 0 : 48;
            return;
        }

        // Advance .txn -> Replaced.
        FileIdentity newTargetId{};
        FileIdentity backupId{};
        std::array<std::uint8_t, 32> tmpSha{};
        (void)InspectNonReparseFile(targetExe, newTargetId, tmpSha);
        (void)InspectNonReparseFile(backupPath, backupId, tmpSha);
        txn.phase = static_cast<std::uint32_t>(TxnPhase::Replaced);
        ++txn.sequence;
        txn.updatedUtcSec = CurrentUtcSeconds();
        txn.applyPid = GetCurrentProcessId();
        txn.targetId = newTargetId;
        txn.backupId = backupId;
        (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);

        auto performRollback = [&](HANDLE hNewProcess, DWORD reasonError, bool isPolicyAShutdown) {
            txn.phase = static_cast<std::uint32_t>(TxnPhase::RollingBack);
            ++txn.sequence;
            ++txn.rollbackAttempts;
            txn.lastWin32Error = reasonError;
            txn.updatedUtcSec = CurrentUtcSeconds();
            (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);

            bool newProcessExited = true;
            if (hNewProcess != nullptr && hNewProcess != INVALID_HANDLE_VALUE) {
                (void)TerminateProcess(hNewProcess, 1u);
                newProcessExited = (WaitForSingleObject(hNewProcess, 3000u) == WAIT_OBJECT_0);
            }
            if (newProcessExited && proxyRetired && !isPolicyAShutdown && !isExitAlreadyRequested() &&
                !sessionEnding.load(std::memory_order_acquire)) {
                std::size_t alreadyBytes = 0;
                try {
                    for (const auto& cmd : retiredSnapshot.commands) {
                        alreadyBytes += 4u + SingleInstance::Encode(cmd).size();
                    }
                } catch (...) { alreadyBytes = kMaxQueuedTakeoverBytes; }
                DWORD_PTR resumeResult = 0;
                if (SendMessageTimeoutW(proxyHwnd, kWmApplyResumeIpc,
                                        static_cast<WPARAM>(retiredSnapshot.commands.size()),
                                        static_cast<LPARAM>(alreadyBytes), SMTO_BLOCK, 2000u, &resumeResult) != 0 &&
                    resumeResult == 1u) {
                    proxyRetired = false;
                }
            }

            DWORD restoreErr = ERROR_SUCCESS;
            const bool restored =
                RestoreBackupToTarget(targetExe, backupPath, stagedPath, txn.oldExeSha256, txn.newExeSha256,
                                      sessionEnding, sessionEndEvent.Get(), isPolicyAShutdown, restoreErr);
            (void)SafeDeleteNonReparseFile(stagedPath);

            // Policy A shutdown rollback does NOT write to the failure blocklist.
            bool blocklistSaved = true;
            if (!isPolicyAShutdown) {
                const std::filesystem::path statePath =
                    init->stateFilePath.empty() ? DefaultUpdateStatePath() : std::filesystem::path(init->stateFilePath);
                UpdateStateData st = LoadUpdateStateFile(statePath).value_or(UpdateStateData{});
                RecordBlockedUpdate(st, init->targetVersion, BytesToLowerHex(txn.newExeSha256));
                blocklistSaved = SaveUpdateStateFile(statePath, st);
            }

            if (restored) {
                txn.phase = static_cast<std::uint32_t>(TxnPhase::RolledBack);
                ++txn.sequence;
                txn.updatedUtcSec = CurrentUtcSeconds();
                (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);
                // Do NOT delete txnPath while Apply is still running; recovered P_old (or cold start)
                // cleans applyCopyName and txnPath after Apply exits.
            }

            const bool shouldShutdown = isPolicyAShutdown || sessionEnding.load(std::memory_order_acquire);
            if (!shouldShutdown && !isExitAlreadyRequested() && restored) {
                const bool suppressAutoUpdateOnRecovery = !blocklistSaved;
                if (!handoffToRecoveredOld(suppressAutoUpdateOnRecovery)) { ensureProxyRetired(); }
            } else {
                ensureProxyRetired();
            }
        };

        if (sessionEnding.load(std::memory_order_acquire)) {
            performRollback(nullptr, ERROR_SHUTDOWN_IN_PROGRESS, true);
            workerExitCode = 0;
            return;
        }

        // 4) Create pipes and spawn P_new from original path T with ONLY 3 inherited handles.
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
        HANDLE rawToNewRead = nullptr;
        HANDLE rawToNewWrite = nullptr;
        HANDLE rawFromNewRead = nullptr;
        HANDLE rawFromNewWrite = nullptr;
        if (!CreatePipe(&rawToNewRead, &rawToNewWrite, &sa, kHandoffPipeBufferBytes) ||
            !CreatePipe(&rawFromNewRead, &rawFromNewWrite, &sa, kHandoffPipeBufferBytes)) {
            if (rawToNewRead != nullptr) { CloseHandle(rawToNewRead); }
            if (rawToNewWrite != nullptr) { CloseHandle(rawToNewWrite); }
            if (rawFromNewRead != nullptr) { CloseHandle(rawFromNewRead); }
            if (rawFromNewWrite != nullptr) { CloseHandle(rawFromNewWrite); }
            performRollback(nullptr, GetLastError(), false);
            workerExitCode = 49;
            return;
        }
        ScopedHandle toNewRead(rawToNewRead);
        ScopedHandle toNewWrite(rawToNewWrite);
        ScopedHandle fromNewRead(rawFromNewRead);
        ScopedHandle fromNewWrite(rawFromNewWrite);

        PROCESS_INFORMATION piNew{};
        DWORD spawnErr = ERROR_SUCCESS;
        bool spawned = false;
        try {
            auto mutexShare = adoptedInstance->ShareForUpdate();
            std::array<HANDLE, 3> childHandles{mutexShare.Handle(), toNewRead.Get(), fromNewWrite.Get()};
            const std::vector<std::wstring> newArgs{L"--internal-updated-silent", FormatHandleHex(mutexShare.Handle()),
                                                    FormatHandleHex(toNewRead.Get()),
                                                    FormatHandleHex(fromNewWrite.Get())};
            spawned = SpawnWithHandleList(targetExe, newArgs, childHandles, piNew, &spawnErr);
        } catch (...) {
            spawned = false;
            spawnErr = ERROR_GEN_FAILURE;
        }
        toNewRead.Reset();
        fromNewWrite.Reset();

        if (!spawned) {
            const bool isShutdown = sessionEnding.load(std::memory_order_acquire);
            performRollback(nullptr, spawnErr, isShutdown);
            workerExitCode = isShutdown ? 0 : 50;
            return;
        }
        ScopedHandle hNewProcess(piNew.hProcess);
        if (piNew.hThread != nullptr) { CloseHandle(piNew.hThread); }

        // Advance .txn -> Starting.
        txn.phase = static_cast<std::uint32_t>(TxnPhase::Starting);
        ++txn.sequence;
        txn.newPid = piNew.dwProcessId;
        txn.updatedUtcSec = CurrentUtcSeconds();
        (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);

        if (sessionEnding.load(std::memory_order_acquire)) {
            performRollback(hNewProcess.Get(), ERROR_SHUTDOWN_IN_PROGRESS, true);
            workerExitCode = 0;
            return;
        }

        // 5) Send APPLY_TO_NEW_INIT and wait up to 15s for NEW_TO_APPLY_READY.
        ApplyToNewInitPayload newInit;
        newInit.applyPid = GetCurrentProcessId();
        newInit.oldVersion = init->oldVersion;
        newInit.targetVersion = init->targetVersion;
        newInit.performanceLogging = init->performanceLogging;
        newInit.suppressAutoUpdate = false;
        newInit.targetExePath = init->targetExePath;
        newInit.configPath = init->configPath;
        newInit.explicitConfigPath = init->explicitConfigPath;
        newInit.stateFilePath = init->stateFilePath;
        newInit.windowTitle = init->windowTitle;
        newInit.applyCopyName = init->applyCopyName;
        newInit.txnFileName = TxnFilenameForExecutable(targetFilename);
        const auto encodedNewInit = EncodeApplyToNewInit(newInit);
        bool initShutdown = false;
        if (!encodedNewInit.has_value() ||
            !WaitWriteHandoffFrameWithCancel(toNewWrite.Get(), HandoffFrameType::ApplyToNewInit, 4u, initHdr.nonce,
                                             *encodedNewInit, readyTimeoutMs, hNewProcess.Get(), sessionEndEvent.Get(),
                                             initShutdown)) {
            const bool isShutdown = initShutdown || sessionEnding.load(std::memory_order_acquire);
            performRollback(hNewProcess.Get(), isShutdown ? ERROR_SHUTDOWN_IN_PROGRESS : ERROR_BROKEN_PIPE, isShutdown);
            workerExitCode = isShutdown ? 0 : 51;
            return;
        }

        std::vector<std::uint8_t> readyPayload;
        bool wokeByShutdown = false;
        if (!WaitReadHandoffFrameWithCancel(fromNewRead.Get(), HandoffFrameType::NewToApplyReady, 5u, initHdr.nonce,
                                            readyTimeoutMs, hNewProcess.Get(), sessionEndEvent.Get(), readyPayload,
                                            wokeByShutdown)) {
            const bool isShutdown = wokeByShutdown || sessionEnding.load(std::memory_order_acquire);
            performRollback(hNewProcess.Get(), isShutdown ? ERROR_SHUTDOWN_IN_PROGRESS : ERROR_TIMEOUT, isShutdown);
            workerExitCode = isShutdown ? 0 : 52;
            return;
        }

        if (sessionEnding.load(std::memory_order_acquire)) {
            performRollback(hNewProcess.Get(), ERROR_SHUTDOWN_IN_PROGRESS, true);
            workerExitCode = 0;
            return;
        }

        // 6) Retire W_apply, transfer foreground if needed, send TAKEOVER, wait 2.5s for ACK.
        if (!ensureProxyRetired()) {
            const bool isShutdown = sessionEnding.load(std::memory_order_acquire);
            performRollback(hNewProcess.Get(), isShutdown ? ERROR_SHUTDOWN_IN_PROGRESS : ERROR_TIMEOUT, isShutdown);
            workerExitCode = isShutdown ? 0 : 53;
            return;
        }
        if (retiredSnapshot.needForegroundTransfer) { (void)AllowSetForegroundWindow(piNew.dwProcessId); }

        ApplyToNewTakeoverPayload takeover;
        takeover.exitRequested = retiredSnapshot.exitRequested;
        takeover.needForegroundTransfer = retiredSnapshot.needForegroundTransfer;
        takeover.commands = retiredSnapshot.commands; // Preserve retiredSnapshot in case P_new fails ACK.
        const auto encodedTakeover = EncodeApplyToNewTakeover(takeover);
        bool takeoverWriteShutdown = false;
        if (!encodedTakeover.has_value() ||
            !WaitWriteHandoffFrameWithCancel(toNewWrite.Get(), HandoffFrameType::ApplyToNewTakeover, 6u, initHdr.nonce,
                                             *encodedTakeover, ackTimeoutMs, hNewProcess.Get(), sessionEndEvent.Get(),
                                             takeoverWriteShutdown)) {
            const bool isShutdown = takeoverWriteShutdown || sessionEnding.load(std::memory_order_acquire);
            performRollback(hNewProcess.Get(), isShutdown ? ERROR_SHUTDOWN_IN_PROGRESS : ERROR_BROKEN_PIPE, isShutdown);
            workerExitCode = isShutdown ? 0 : 53;
            return;
        }

        std::vector<std::uint8_t> ackPayload;
        bool ackShutdown = false;
        if (!WaitReadHandoffFrameWithCancel(fromNewRead.Get(), HandoffFrameType::NewToApplyAck, 7u, initHdr.nonce,
                                            ackTimeoutMs, hNewProcess.Get(), sessionEndEvent.Get(), ackPayload,
                                            ackShutdown)) {
            const bool isShutdown = ackShutdown || sessionEnding.load(std::memory_order_acquire);
            performRollback(hNewProcess.Get(), isShutdown ? ERROR_SHUTDOWN_IN_PROGRESS : ERROR_TIMEOUT, isShutdown);
            workerExitCode = isShutdown ? 0 : 54;
            return;
        }

        // 7) Commit: delete backup/staged, advance .txn -> Committed (keep .txn for P_new cleanup).
        (void)SafeDeleteNonReparseFile(backupPath);
        (void)SafeDeleteNonReparseFile(stagedPath);
        txn.phase = static_cast<std::uint32_t>(TxnPhase::Committed);
        ++txn.sequence;
        txn.updatedUtcSec = CurrentUtcSeconds();
        (void)WriteTxnRecordAtomic(targetDir, targetFilename, txn);
        workerExitCode = 0;
    });

    MSG msg{};
    BOOL status = 0;
    while ((status = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (worker.joinable()) { worker.join(); }
    proxyWindow.Destroy();
    adoptedInstance.reset();
    return workerExitCode;
}

// ============================================================================
// P_new Takeover Helpers (--internal-updated-silent)
// ============================================================================

bool AdoptUpdatedSilentSession(std::span<const std::wstring> arguments, std::optional<SingleInstance>& outInstance,
                               UpdateHandoffSession& outSession, LaunchOptions& outLaunchOptions) {
    outInstance.reset();
    outSession.CloseAll();
    outLaunchOptions = {};
    if (arguments.size() != 4u) { return false; }

    const auto parsedMutex = ParseHandleHex(arguments[1]);
    const auto parsedIn = ParseHandleHex(arguments[2]);
    const auto parsedOut = ParseHandleHex(arguments[3]);
    if (!parsedMutex.has_value() || !parsedIn.has_value() || !parsedOut.has_value()) { return false; }

    if (!ClearHandleInheritFlag(*parsedIn) || !ClearHandleInheritFlag(*parsedOut)) { return false; }
    ScopedHandle pipeIn(*parsedIn);
    ScopedHandle pipeOut(*parsedOut);
    if (!IsValidPipeHandle(pipeIn.Get()) || !IsValidPipeHandle(pipeOut.Get())) { return false; }

    try {
        outInstance.emplace(SingleInstance::AdoptForUpdate(*parsedMutex, EffectiveInstanceIdentity()));
    } catch (...) { return false; }

    HandoffFrameHeader initHdr{};
    std::vector<std::uint8_t> initBytes;
    if (!ReadHandoffPipeFrame(pipeIn.Get(), initHdr, initBytes, HandoffFrameType::ApplyToNewInit, 4u, nullptr)) {
        outInstance.reset();
        return false;
    }
    const auto init = DecodeApplyToNewInit(initBytes);
    if (!init.has_value() || init->windowTitle != outInstance->WindowTitle()) {
        outInstance.reset();
        return false;
    }

    // Open Apply process handle immediately while Apply is guaranteed alive on the pipe.
    ScopedHandle hApply(OpenProcess(SYNCHRONIZE, FALSE, init->applyPid));
    outSession.pipeIn = pipeIn.Release();
    outSession.pipeOut = pipeOut.Release();
    outSession.applyProcess = hApply.Release();
    outSession.sessionNonce = initHdr.nonce;
    outSession.init = *init;

    outLaunchOptions.command = AppCommand::None;
    outLaunchOptions.performanceLogging = init->performanceLogging;
    if (!init->explicitConfigPath.empty()) { outLaunchOptions.configPath = init->explicitConfigPath; }
    return true;
}

bool SendNewInstanceReady(UpdateHandoffSession& session) noexcept {
    if (session.pipeOut == nullptr) { return false; }
    try {
        return WriteHandoffPipeFrame(session.pipeOut, HandoffFrameType::NewToApplyReady, 5u, session.sessionNonce);
    } catch (...) { return false; }
}

bool ReceiveNewInstanceTakeover(UpdateHandoffSession& session, ApplyToNewTakeoverPayload& outTakeover) {
    outTakeover = {};
    if (session.pipeIn == nullptr) { return false; }
    HandoffFrameHeader hdr{};
    std::vector<std::uint8_t> payload;
    if (!ReadHandoffPipeFrame(session.pipeIn, hdr, payload, HandoffFrameType::ApplyToNewTakeover, 6u,
                              &session.sessionNonce)) {
        return false;
    }
    const auto decoded = DecodeApplyToNewTakeover(payload);
    if (!decoded.has_value()) { return false; }
    outTakeover = std::move(*decoded);
    return true;
}

bool SendNewInstanceAck(UpdateHandoffSession& session) noexcept {
    if (session.pipeOut == nullptr) { return false; }
    bool ok = false;
    try {
        ok = WriteHandoffPipeFrame(session.pipeOut, HandoffFrameType::NewToApplyAck, 7u, session.sessionNonce);
    } catch (...) { ok = false; }
    session.ClosePipes();
    return ok;
}

void CleanupCommittedUpdateAfterApplyExit(HANDLE applyProcess, const std::filesystem::path& executablePath,
                                          const std::array<std::uint8_t, 16>& sessionNonce,
                                          const std::wstring& applyCopyName, HANDLE cancelEvent) noexcept {
    try {
        if (applyProcess != nullptr && applyProcess != INVALID_HANDLE_VALUE) {
            if (cancelEvent != nullptr) {
                std::array<HANDLE, 2> handles{applyProcess, cancelEvent};
                const DWORD wait = WaitForMultipleObjects(2, handles.data(), FALSE, 15000u);
                if (wait != WAIT_OBJECT_0) { return; }
            } else {
                if (WaitForSingleObject(applyProcess, 15000u) != WAIT_OBJECT_0) { return; }
            }
        }

        const auto targetDir = executablePath.parent_path();
        const auto targetName = executablePath.filename().native();
        if (!IsSupportedUpdateExecutableName(targetName)) { return; }

        const auto txnRes = ReadAndVerifyTxnRecord(targetDir, targetName);
        if (txnRes.status == TxnReadStatus::Ok && txnRes.record.sessionNonce == sessionNonce &&
            (txnRes.record.phase == static_cast<std::uint32_t>(TxnPhase::Committed) ||
             txnRes.record.phase == static_cast<std::uint32_t>(TxnPhase::RolledBack))) {
            const UpdateTxnRecord& txn = txnRes.record;
            const auto retryDelete = [&](const std::filesystem::path& p, int maxAttempts, DWORD waitMs) noexcept {
                for (int i = 0; i < maxAttempts; ++i) {
                    if (SafeDeleteNonReparseFile(p)) { return true; }
                    if (i + 1 == maxAttempts) { break; }
                    if (cancelEvent != nullptr) {
                        if (WaitForSingleObject(cancelEvent, waitMs) == WAIT_OBJECT_0) { break; }
                    } else {
                        Sleep(waitMs);
                    }
                }
                return !FileExistsNonReparse(p);
            };
            bool applyCopyGone = true;
            if (const auto copyName = ReadFixedBareFilename(txn.applyCopyName);
                copyName.has_value() && !CaseInsensitiveFilenameEqual(*copyName, targetName)) {
                applyCopyGone = retryDelete(targetDir / *copyName, 10, 150u);
            }
            bool backupGone = true;
            if (const auto backupName = ReadFixedBareFilename(txn.backupName);
                backupName.has_value() && !CaseInsensitiveFilenameEqual(*backupName, targetName)) {
                backupGone = retryDelete(targetDir / *backupName, 10, 150u);
            }
            bool stagedGone = true;
            if (const auto stagedName = ReadFixedBareFilename(txn.stagedName);
                stagedName.has_value() && !CaseInsensitiveFilenameEqual(*stagedName, targetName)) {
                stagedGone = retryDelete(targetDir / *stagedName, (cancelEvent != nullptr) ? 80 : 10,
                                         (cancelEvent != nullptr) ? 250u : 150u);
            }
            if (applyCopyGone && backupGone && stagedGone) {
                (void)SafeDeleteNonReparseFile(targetDir / TxnFilenameForExecutable(targetName));
            }
            return;
        }

        // Fallback if .txn already cleaned: delete only the validated applyCopyName.
        if (IsValidBareRelativeFilename(applyCopyName) && !CaseInsensitiveFilenameEqual(applyCopyName, targetName)) {
            const auto copyPath = targetDir / applyCopyName;
            for (int i = 0; i < 10; ++i) {
                if (SafeDeleteNonReparseFile(copyPath)) { break; }
                if (cancelEvent != nullptr) {
                    if (WaitForSingleObject(cancelEvent, 150u) == WAIT_OBJECT_0) { break; }
                } else {
                    Sleep(150u);
                }
            }
        }
    } catch (...) {}
}

// ============================================================================
// Cold-Start Precise Transaction Recovery (Zero Wildcards!)
// ============================================================================

void RecoverOrCleanUpdateTxnOnStartup(const std::filesystem::path& executablePath) noexcept {
    try {
        const auto targetDir = executablePath.parent_path();
        const auto targetName = executablePath.filename().native();
        if (targetDir.empty() || !IsSupportedUpdateExecutableName(targetName)) { return; }

        // 1) Delete any stray atomic temp file .<exe>.update.txn.tmp.
        (void)SafeDeleteNonReparseFile(targetDir / TxnTempFilenameForExecutable(targetName));

        // 2) Check exact .<exe>.update.txn without any wildcard search.
        const auto txnPath = targetDir / TxnFilenameForExecutable(targetName);
        if (!FileExistsNonReparse(txnPath)) { return; }

        const auto txnRes = ReadAndVerifyTxnRecord(targetDir, targetName);
        if (txnRes.status == TxnReadStatus::NotFound || txnRes.status == TxnReadStatus::IoError) { return; }
        if (txnRes.status == TxnReadStatus::Corrupt) {
            // Corrupt/invalid transaction file: delete only .txn itself.
            (void)SafeDeleteNonReparseFile(txnPath);
            return;
        }
        const UpdateTxnRecord& txn = txnRes.record;
        const auto stagedName = ReadFixedBareFilename(txn.stagedName);
        const auto backupName = ReadFixedBareFilename(txn.backupName);
        const auto applyCopyName = ReadFixedBareFilename(txn.applyCopyName);
        if (!stagedName.has_value() || !backupName.has_value() || !applyCopyName.has_value()) {
            (void)SafeDeleteNonReparseFile(txnPath);
            return;
        }

        const auto stagedPath = targetDir / *stagedName;
        const auto backupPath = targetDir / *backupName;
        const auto applyCopyPath = targetDir / *applyCopyName;
        if (FileExistsNonReparse(applyCopyPath)) {
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            if (FileExistsNonReparse(applyCopyPath)) { return; }
        }
        const auto phase = static_cast<TxnPhase>(txn.phase);

        if (phase == TxnPhase::RolledBack) {
            (void)SafeDeleteNonReparseFile(stagedPath);
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            if (!FileExistsNonReparse(applyCopyPath) && !FileExistsNonReparse(stagedPath)) {
                (void)SafeDeleteNonReparseFile(txnPath);
            }
            return;
        }
        if (phase == TxnPhase::Prepared) {
            FileIdentity prepId{};
            std::array<std::uint8_t, 32> prepSha{};
            const FileInspectStatus prepStatus = InspectNonReparseFileEx(executablePath, prepId, prepSha);
            if (prepStatus == FileInspectStatus::IoError) { return; }
            if (prepStatus == FileInspectStatus::Ok && ConstantTimeBytesEqual(prepSha, txn.oldExeSha256)) {
                (void)SafeDeleteNonReparseFile(stagedPath);
                (void)SafeDeleteNonReparseFile(applyCopyPath);
                if (!FileExistsNonReparse(applyCopyPath) && !FileExistsNonReparse(stagedPath)) {
                    (void)SafeDeleteNonReparseFile(txnPath);
                }
                return;
            }
            if (prepStatus != FileInspectStatus::NotFound &&
                !(prepStatus == FileInspectStatus::Ok && ConstantTimeBytesEqual(prepSha, txn.newExeSha256))) {
                return;
            }
        }
        if (phase == TxnPhase::Committed) {
            (void)SafeDeleteNonReparseFile(backupPath);
            (void)SafeDeleteNonReparseFile(stagedPath);
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            if (!FileExistsNonReparse(applyCopyPath) && !FileExistsNonReparse(backupPath) &&
                !FileExistsNonReparse(stagedPath)) {
                (void)SafeDeleteNonReparseFile(txnPath);
            }
            return;
        }

        // Replaced / Starting / RollingBack: decide deterministically by SHA-256(T).
        if (!FileExistsNonReparse(executablePath)) {
            bool targetRestored = false;
            if (FileExistsNonReparse(backupPath)) {
                const std::atomic<bool> noShutdown{false};
                DWORD restoreErr = ERROR_SUCCESS;
                targetRestored = RestoreBackupToTarget(executablePath, backupPath, stagedPath, txn.oldExeSha256,
                                                       txn.newExeSha256, noShutdown, nullptr, false, restoreErr);
            }
            (void)SafeDeleteNonReparseFile(stagedPath);
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            if (targetRestored && !FileExistsNonReparse(applyCopyPath) && !FileExistsNonReparse(stagedPath)) {
                (void)SafeDeleteNonReparseFile(txnPath);
            }
            return;
        }

        FileIdentity targetId{};
        std::array<std::uint8_t, 32> targetSha{};
        const bool targetReadable = InspectNonReparseFile(executablePath, targetId, targetSha);
        if (!targetReadable) { return; }
        if (targetReadable && ConstantTimeBytesEqual(targetSha, txn.oldExeSha256)) {
            // Already running on the restored old binary: clean backup, staging, apply copy, and .txn.
            (void)SafeDeleteNonReparseFile(backupPath);
            (void)SafeDeleteNonReparseFile(stagedPath);
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            if (!FileExistsNonReparse(applyCopyPath) && !FileExistsNonReparse(backupPath) &&
                !FileExistsNonReparse(stagedPath)) {
                (void)SafeDeleteNonReparseFile(txnPath);
            }
            return;
        }
        if (targetReadable && ConstantTimeBytesEqual(targetSha, txn.newExeSha256)) {
            // New binary has not yet proven healthy initialization; preserve backupPath and txnPath
            // until App::Run completes startup and invokes ConfirmHealthyColdStartUpdateTxn().
            (void)SafeDeleteNonReparseFile(stagedPath);
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            return;
        }

        // Unknown / manually-replaced T: never touch T or backup; clean staging/apply/txn only.
        (void)SafeDeleteNonReparseFile(stagedPath);
        (void)SafeDeleteNonReparseFile(applyCopyPath);
        if (!FileExistsNonReparse(applyCopyPath) && !FileExistsNonReparse(stagedPath)) {
            (void)SafeDeleteNonReparseFile(txnPath);
        }
    } catch (...) {}
}

void ConfirmHealthyColdStartUpdateTxn(const std::filesystem::path& executablePath) noexcept {
    try {
        const auto targetDir = executablePath.parent_path();
        const auto targetName = executablePath.filename().native();
        if (targetDir.empty() || !IsSupportedUpdateExecutableName(targetName)) { return; }

        const auto txnPath = targetDir / TxnFilenameForExecutable(targetName);
        if (!FileExistsNonReparse(txnPath)) { return; }

        const auto txnRes = ReadAndVerifyTxnRecord(targetDir, targetName);
        if (txnRes.status == TxnReadStatus::NotFound || txnRes.status == TxnReadStatus::IoError) { return; }
        if (txnRes.status == TxnReadStatus::Corrupt) {
            (void)SafeDeleteNonReparseFile(txnPath);
            return;
        }
        const UpdateTxnRecord& txn = txnRes.record;
        const auto phase = static_cast<TxnPhase>(txn.phase);
        const auto stagedName = ReadFixedBareFilename(txn.stagedName);
        const auto backupName = ReadFixedBareFilename(txn.backupName);
        const auto applyCopyName = ReadFixedBareFilename(txn.applyCopyName);
        if (!stagedName.has_value() || !backupName.has_value() || !applyCopyName.has_value()) { return; }

        const auto stagedPath = targetDir / *stagedName;
        const auto backupPath = targetDir / *backupName;
        const auto applyCopyPath = targetDir / *applyCopyName;
        if (FileExistsNonReparse(applyCopyPath)) {
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            if (FileExistsNonReparse(applyCopyPath)) { return; }
        }

        if (phase != TxnPhase::Committed && phase != TxnPhase::RolledBack) {
            if (phase != TxnPhase::Prepared && phase != TxnPhase::Replaced && phase != TxnPhase::Starting &&
                phase != TxnPhase::RollingBack) {
                return;
            }
            FileIdentity targetId{};
            std::array<std::uint8_t, 32> targetSha{};
            if (!InspectNonReparseFile(executablePath, targetId, targetSha) ||
                (!ConstantTimeBytesEqual(targetSha, txn.newExeSha256) &&
                 !ConstantTimeBytesEqual(targetSha, txn.oldExeSha256))) {
                return;
            }
        }

        (void)SafeDeleteNonReparseFile(backupPath);
        (void)SafeDeleteNonReparseFile(stagedPath);
        (void)SafeDeleteNonReparseFile(applyCopyPath);
        if (!FileExistsNonReparse(backupPath) && !FileExistsNonReparse(applyCopyPath) &&
            !FileExistsNonReparse(stagedPath)) {
            (void)SafeDeleteNonReparseFile(txnPath);
        }
    } catch (...) {}
}

// ============================================================================
// Production UpdateRuntime Implementation (wired by App.cpp on x64)
// ============================================================================

UpdateRuntime CreateDefaultUpdateRuntime() {
    UpdateRuntime rt;
    FileIdentity initialSelfId{};
    (void)QueryNonReparseFileIdentity(ExecutablePath(), initialSelfId);

    rt.launchFetch = [](const FetchLaunchParams& params, FetchProcessHandle& outHandle) -> bool {
        outHandle = {};
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
        HANDLE rawToChildRead = nullptr;
        HANDLE rawToChildWrite = nullptr;
        HANDLE rawFromChildRead = nullptr;
        HANDLE rawFromChildWrite = nullptr;
        if (!CreatePipe(&rawToChildRead, &rawToChildWrite, &sa, 0) ||
            !CreatePipe(&rawFromChildRead, &rawFromChildWrite, &sa, 0)) {
            if (rawToChildRead != nullptr) { CloseHandle(rawToChildRead); }
            if (rawToChildWrite != nullptr) { CloseHandle(rawToChildWrite); }
            if (rawFromChildRead != nullptr) { CloseHandle(rawFromChildRead); }
            if (rawFromChildWrite != nullptr) { CloseHandle(rawFromChildWrite); }
            return false;
        }
        ScopedHandle toChildRead(rawToChildRead);
        ScopedHandle toChildWrite(rawToChildWrite);
        ScopedHandle fromChildRead(rawFromChildRead);
        ScopedHandle fromChildWrite(rawFromChildWrite);

        std::array<std::uint8_t, 16> nonce{};
        if (!GenerateResidentNonce16(nonce)) { return false; }

        FetchRequestPayload req;
        req.currentVersion = params.currentVersion;
        req.executablePath = params.executablePath.native();
        req.stateFilePath = params.stateFilePath.native();
        req.downloadAllowed = params.downloadAllowed;
        req.manualTrigger = params.manualTrigger;
        const auto encodedReq = EncodeFetchRequest(req);
        if (!encodedReq.has_value()) { return false; }

        std::array<HANDLE, 2> childHandles{toChildRead.Get(), fromChildWrite.Get()};
        const std::vector<std::wstring> args{L"--internal-update-fetch", FormatHandleHex(toChildRead.Get()),
                                             FormatHandleHex(fromChildWrite.Get())};
        PROCESS_INFORMATION pi{};
        if (!SpawnWithHandleList(params.executablePath, args, childHandles, pi)) { return false; }
        ScopedHandle hFetchProcess(pi.hProcess);
        if (pi.hThread != nullptr) { CloseHandle(pi.hThread); }
        toChildRead.Reset();
        fromChildWrite.Reset();

        if (!WriteFetchPipeFrame(toChildWrite.Get(), FetchFrameType::Request, 1u, nonce, *encodedReq)) {
            if (hFetchProcess.Valid()) { (void)TerminateProcess(hFetchProcess.Get(), 1u); }
            return false;
        }

        outHandle.process = hFetchProcess.Release();
        outHandle.pipeToChild = toChildWrite.Release();
        outHandle.pipeFromChild = fromChildRead.Release();
        outHandle.nonce = nonce;
        return true;
    };

    rt.waitFetch = [](FetchProcessHandle& handle, FetchResultPayload& outResult) -> bool {
        outResult = {};
        if (handle.pipeFromChild == nullptr) { return false; }
        FetchFrameHeader hdr{};
        std::vector<std::uint8_t> payload;
        const bool readOk =
            ReadFetchPipeFrame(handle.pipeFromChild, FetchFrameType::Result, 2u, &handle.nonce, hdr, payload);
        if (handle.process != nullptr) { (void)WaitForSingleObject(handle.process, 5000u); }
        if (!readOk) { return false; }
        const auto decoded = DecodeFetchResult(payload);
        if (!decoded.has_value()) { return false; }
        outResult = std::move(*decoded);
        return true;
    };

    rt.cancelFetch = [](FetchProcessHandle& handle) noexcept {
        // Closing pipeToChild wakes Fetch's cancel-listener thread cleanly.
        if (handle.pipeToChild != nullptr) {
            CloseHandle(handle.pipeToChild);
            handle.pipeToChild = nullptr;
        }
    };

    rt.closeFetchHandle = [](FetchProcessHandle& handle) noexcept {
        if (handle.pipeToChild != nullptr) {
            CloseHandle(handle.pipeToChild);
            handle.pipeToChild = nullptr;
        }
        if (handle.pipeFromChild != nullptr) {
            CloseHandle(handle.pipeFromChild);
            handle.pipeFromChild = nullptr;
        }
        if (handle.process != nullptr) {
            CloseHandle(handle.process);
            handle.process = nullptr;
        }
    };

    rt.armHandoff = [initialSelfId](const HandoffArmParams& params, ArmedHandoffHandle& outHandle,
                                    std::wstring& outError) -> bool {
        outHandle = {};
        outError.clear();
        if (params.singleInstance == nullptr) {
            outError = L"Missing SingleInstance";
            return false;
        }

        const auto targetDir = params.executablePath.parent_path();
        const auto targetName = params.executablePath.filename().native();
        if (!IsSupportedUpdateExecutableName(targetName) || !IsValidBareRelativeFilename(params.stagedName)) {
            outError = L"Invalid update filenames";
            return false;
        }

        const auto txnPath = targetDir / TxnFilenameForExecutable(targetName);
        ConfirmHealthyColdStartUpdateTxn(params.executablePath);
        if (FileExistsNonReparse(txnPath)) {
            outError = L"Prior update transaction is still pending cleanup";
            return false;
        }

        FileIdentity targetId{};
        if (initialSelfId.valid == 0u || !QueryNonReparseFileIdentity(params.executablePath, targetId) ||
            !SameFileObject(targetId, initialSelfId) || targetId.fileSize != initialSelfId.fileSize ||
            targetId.lastWriteTime != initialSelfId.lastWriteTime) {
            outError = L"Executable changed on disk since startup";
            return false;
        }

        std::array<std::uint8_t, 32> oldExeSha{};
        if (!InspectNonReparseFile(params.executablePath, targetId, oldExeSha)) {
            outError = L"Cannot hash current executable";
            return false;
        }
        if (!SameFileObject(targetId, initialSelfId) || targetId.fileSize != initialSelfId.fileSize ||
            targetId.lastWriteTime != initialSelfId.lastWriteTime) {
            outError = L"Executable changed on disk since startup";
            return false;
        }

        std::array<std::uint8_t, 16> sessionNonce{};
        if (!GenerateResidentNonce16(sessionNonce)) {
            outError = L"Cannot generate handoff nonce";
            return false;
        }

        const std::wstring backupName = MakeUniqueSiblingBareName(L".vispick-bak-", L".tmp");
        const std::wstring applyCopyName = MakeUniqueSiblingBareName(L".vispick-apply-", L".exe");
        if (backupName.empty() || applyCopyName.empty()) {
            outError = L"Cannot create temporary handoff names";
            return false;
        }

        const auto applyCopyPath = targetDir / applyCopyName;
        std::filesystem::path extTarget;
        std::filesystem::path extApplyCopy;
        try {
            extTarget = ExtendedFilePath(params.executablePath);
            extApplyCopy = ExtendedFilePath(applyCopyPath);
        } catch (...) {
            outError = L"Invalid path";
            return false;
        }

        if (!CopyFileW(extTarget.c_str(), extApplyCopy.c_str(), TRUE)) {
            outError = L"Cannot copy updater helper";
            return false;
        }
        (void)SetFileAttributesW(extApplyCopy.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);

        FileIdentity applyCopyId{};
        std::array<std::uint8_t, 32> applyCopySha{};
        if (!InspectNonReparseFile(applyCopyPath, applyCopyId, applyCopySha) ||
            !ConstantTimeBytesEqual(applyCopySha, oldExeSha)) {
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            outError = L"Updater helper copy verification failed";
            return false;
        }

        // Write .txn (Prepared).
        UpdateTxnRecord txn{};
        txn.phase = static_cast<std::uint32_t>(TxnPhase::Prepared);
        txn.sequence = 1u;
        txn.sessionNonce = sessionNonce;
        txn.createdUtcSec = CurrentUtcSeconds();
        txn.updatedUtcSec = txn.createdUtcSec;
        txn.oldExeSha256 = oldExeSha;
        txn.newExeSha256 = params.newExeSha256;
        txn.targetId = targetId;
        txn.stagedId = params.stagedIdentity;
        txn.applyCopyId = applyCopyId;
        if (!SetFixedAscii(txn.oldVersion, params.oldVersion.Format()) ||
            !SetFixedAscii(txn.targetVersion, params.targetVersion.Format()) ||
            !SetFixedBareFilename(txn.targetName, targetName) ||
            !SetFixedBareFilename(txn.stagedName, params.stagedName) ||
            !SetFixedBareFilename(txn.backupName, backupName) ||
            !SetFixedBareFilename(txn.applyCopyName, applyCopyName) ||
            !WriteTxnRecordAtomic(targetDir, targetName, txn)) {
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            (void)SafeDeleteNonReparseFile(txnPath);
            outError = L"Cannot write update transaction record";
            return false;
        }

        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
        HANDLE rawToApplyRead = nullptr;
        HANDLE rawToApplyWrite = nullptr;
        HANDLE rawFromApplyRead = nullptr;
        HANDLE rawFromApplyWrite = nullptr;
        if (!CreatePipe(&rawToApplyRead, &rawToApplyWrite, &sa, 0) ||
            !CreatePipe(&rawFromApplyRead, &rawFromApplyWrite, &sa, 0)) {
            if (rawToApplyRead != nullptr) { CloseHandle(rawToApplyRead); }
            if (rawToApplyWrite != nullptr) { CloseHandle(rawToApplyWrite); }
            if (rawFromApplyRead != nullptr) { CloseHandle(rawFromApplyRead); }
            if (rawFromApplyWrite != nullptr) { CloseHandle(rawFromApplyWrite); }
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            (void)SafeDeleteNonReparseFile(txnPath);
            outError = L"Cannot create handoff pipes";
            return false;
        }
        ScopedHandle toApplyRead(rawToApplyRead);
        ScopedHandle toApplyWrite(rawToApplyWrite);
        ScopedHandle fromApplyRead(rawFromApplyRead);
        ScopedHandle fromApplyWrite(rawFromApplyWrite);

        PROCESS_INFORMATION pi{};
        bool spawned = false;
        try {
            auto mutexShare = params.singleInstance->ShareForUpdate();
            std::array<HANDLE, 3> childHandles{mutexShare.Handle(), toApplyRead.Get(), fromApplyWrite.Get()};
            const std::vector<std::wstring> args{L"--internal-update-apply", FormatHandleHex(mutexShare.Handle()),
                                                 FormatHandleHex(toApplyRead.Get()),
                                                 FormatHandleHex(fromApplyWrite.Get())};
            spawned = SpawnWithHandleList(applyCopyPath, args, childHandles, pi);
        } catch (...) { spawned = false; }
        toApplyRead.Reset();
        fromApplyWrite.Reset();

        if (!spawned) {
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            (void)SafeDeleteNonReparseFile(txnPath);
            outError = L"Cannot start updater helper process";
            return false;
        }
        ScopedHandle hApplyProcess(pi.hProcess);
        if (pi.hThread != nullptr) { CloseHandle(pi.hThread); }

        OldToApplyInitPayload init;
        init.oldPid = GetCurrentProcessId();
        init.oldVersion = params.oldVersion;
        init.targetVersion = params.targetVersion;
        init.performanceLogging = params.performanceLogging;
        init.targetExePath = params.executablePath.native();
        init.configPath = params.configPath.native();
        init.explicitConfigPath = params.explicitConfigPath.native();
        init.stateFilePath = params.stateFilePath.native();
        init.windowTitle = params.singleInstance->WindowTitle();
        init.stagedName = params.stagedName;
        init.backupName = backupName;
        init.applyCopyName = applyCopyName;
        init.oldExeSha256 = oldExeSha;
        init.newExeSha256 = params.newExeSha256;

        const auto encodedInit = EncodeOldToApplyInit(init);
        if (!encodedInit.has_value() || !WriteHandoffPipeFrame(toApplyWrite.Get(), HandoffFrameType::OldToApplyInit, 1u,
                                                               sessionNonce, *encodedInit)) {
            if (hApplyProcess.Valid()) {
                (void)TerminateProcess(hApplyProcess.Get(), 1u);
                (void)WaitForSingleObject(hApplyProcess.Get(), 3000u);
            }
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            (void)SafeDeleteNonReparseFile(txnPath);
            outError = L"Failed sending handoff init";
            return false;
        }

        DWORD armTimeoutMs = kDefaultArmTimeoutMs;
#ifdef VISPICK_UPDATE_TEST_HOOKS
        if (const auto t = ReadTestEnvDword(L"VISPICK_UPDATE_TEST_ARM_TIMEOUT_MS")) { armTimeoutMs = *t; }
#endif
        std::vector<std::uint8_t> armedPayload;
        bool ignoredShutdown = false;
        if (!WaitReadHandoffFrameWithCancel(fromApplyRead.Get(), HandoffFrameType::ApplyToOldArmed, 2u, sessionNonce,
                                            armTimeoutMs, hApplyProcess.Get(), nullptr, armedPayload,
                                            ignoredShutdown)) {
            if (hApplyProcess.Valid()) {
                (void)TerminateProcess(hApplyProcess.Get(), 1u);
                (void)WaitForSingleObject(hApplyProcess.Get(), 3000u);
            }
            (void)SafeDeleteNonReparseFile(applyCopyPath);
            (void)SafeDeleteNonReparseFile(txnPath);
            outError = L"Updater helper did not confirm armed state";
            return false;
        }

        outHandle.process = hApplyProcess.Release();
        outHandle.pipeToApply = toApplyWrite.Release();
        outHandle.pipeFromApply = fromApplyRead.Release();
        outHandle.sessionNonce = sessionNonce;
        outHandle.applyCopyPath = applyCopyPath;
        outHandle.txnPath = txnPath;
        return true;
    };

    rt.sendGo = [](ArmedHandoffHandle& handle) noexcept -> bool {
        bool ok = false;
        if (handle.pipeToApply != nullptr) {
            try {
                ok = WriteHandoffPipeFrame(handle.pipeToApply, HandoffFrameType::OldToApplyGo, 3u, handle.sessionNonce);
            } catch (...) { ok = false; }
            CloseHandle(handle.pipeToApply);
            handle.pipeToApply = nullptr;
        }
        if (handle.pipeFromApply != nullptr) {
            CloseHandle(handle.pipeFromApply);
            handle.pipeFromApply = nullptr;
        }
        if (handle.process != nullptr) {
            if (!ok) { (void)WaitForSingleObject(handle.process, 3000u); }
            CloseHandle(handle.process);
            handle.process = nullptr;
        }
        if (!ok) {
            if (!handle.applyCopyPath.empty()) { (void)SafeDeleteNonReparseFile(handle.applyCopyPath); }
            if (!handle.txnPath.empty() &&
                (handle.applyCopyPath.empty() || !FileExistsNonReparse(handle.applyCopyPath))) {
                (void)SafeDeleteNonReparseFile(handle.txnPath);
            }
        }
        handle.applyCopyPath.clear();
        handle.txnPath.clear();
        return ok;
    };

    rt.sendAbortAndCleanup = [](ArmedHandoffHandle& handle) noexcept {
        if (handle.pipeToApply != nullptr) {
            try {
                (void)WriteHandoffPipeFrame(handle.pipeToApply, HandoffFrameType::OldToApplyAbort, 3u,
                                            handle.sessionNonce);
            } catch (...) {}
            CloseHandle(handle.pipeToApply);
            handle.pipeToApply = nullptr;
        }
        if (handle.pipeFromApply != nullptr) {
            CloseHandle(handle.pipeFromApply);
            handle.pipeFromApply = nullptr;
        }
        if (handle.process != nullptr) {
            (void)WaitForSingleObject(handle.process, 3000u);
            CloseHandle(handle.process);
            handle.process = nullptr;
        }
        if (!handle.applyCopyPath.empty()) { (void)SafeDeleteNonReparseFile(handle.applyCopyPath); }
        if (!handle.txnPath.empty() && (handle.applyCopyPath.empty() || !FileExistsNonReparse(handle.applyCopyPath))) {
            (void)SafeDeleteNonReparseFile(handle.txnPath);
        }
        handle.applyCopyPath.clear();
        handle.txnPath.clear();
    };

    rt.deleteStagedFile = [](const std::filesystem::path& executablePath, const std::wstring& stagedName) noexcept {
        if (IsValidBareRelativeFilename(stagedName)) {
            (void)SafeDeleteNonReparseFile(executablePath.parent_path() / stagedName);
        }
    };

    rt.loadState = [](const std::filesystem::path& statePath) -> std::optional<UpdateStateData> {
        return LoadUpdateStateFile(statePath.empty() ? DefaultUpdateStatePath() : statePath);
    };

    rt.nowUtcSec = []() noexcept -> std::int64_t { return CurrentUtcSeconds(); };
    rt.tickCountMs = []() noexcept -> std::uint64_t {
        using QueryUnbiasedFn = BOOL(WINAPI*)(PULONGLONG);
        static const QueryUnbiasedFn queryFn = []() noexcept {
            const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
            const FARPROC proc = k32 ? GetProcAddress(k32, "QueryUnbiasedInterruptTime") : nullptr;
            QueryUnbiasedFn fn = nullptr;
            if (proc) { std::memcpy(&fn, &proc, sizeof(fn)); }
            return fn;
        }();
        ULONGLONG ticks100ns = 0;
        return (queryFn && queryFn(&ticks100ns)) ? static_cast<std::uint64_t>(ticks100ns / 10000ULL) : GetTickCount64();
    };
    rt.randomSeed = []() noexcept -> std::uint32_t {
        LARGE_INTEGER qpc{};
        (void)QueryPerformanceCounter(&qpc);
        return static_cast<std::uint32_t>(GetTickCount64() ^ static_cast<std::uint64_t>(GetCurrentProcessId()) ^
                                          static_cast<std::uint64_t>(qpc.QuadPart));
    };

    return rt;
}

} // namespace vispick::update
