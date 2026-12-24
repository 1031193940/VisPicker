// Minimal self-contained x64 Win32 GUI fixture for live update handoff E2E tests.
// Links ONLY vispick_options + user32; implements --internal-updated-silent 1:1 with UpdateRunner.
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr std::uint32_t kHandoffFrameMagic = 0x56505548u; // "VPUH"
constexpr std::uint16_t kHandoffFrameVersion = 1u;
constexpr std::uint32_t kMaxHandoffPayloadBytes = 256u * 1024u;
constexpr std::size_t kMaxQueuedTakeoverCommands = 64u;

constexpr std::uint16_t kFrameApplyToNewInit = 5u;
constexpr std::uint16_t kFrameNewToApplyReady = 6u;
constexpr std::uint16_t kFrameApplyToNewTakeover = 7u;
constexpr std::uint16_t kFrameNewToApplyAck = 8u;

constexpr ULONG_PTR kCopyDataTag = 0x56535031u;
constexpr DWORD kMaxCopyDataBytes = 64u * 1024u;
constexpr LRESULT kCopyDataRejected = 0;
constexpr LRESULT kCopyDataAccepted = 1;
constexpr LRESULT kCopyDataConfigConflict = 2;
constexpr std::uint32_t kCommandPinFile = 5u;
constexpr std::uint32_t kCommandExit = 16u;

constexpr wchar_t kMainWindowClass[] = L"VisPick.Main";

struct HandoffFrameHeader {
    std::uint32_t magic = kHandoffFrameMagic;
    std::uint16_t version = kHandoffFrameVersion;
    std::uint16_t type = 0;
    std::uint32_t payloadBytes = 0;
    std::uint32_t sequence = 0;
    std::array<std::uint8_t, 16> nonce{};
};
static_assert(sizeof(HandoffFrameHeader) == 32u);

struct WireHeader {
    std::uint32_t magic = 0;
    std::uint32_t version = 0;
    std::uint32_t command = 0;
    std::uint32_t flags = 0;
    std::uint32_t pinCodeUnits = 0;
    std::uint32_t configCodeUnits = 0;
};
static_assert(sizeof(WireHeader) == 24u);

struct SemVer {
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint16_t patch = 0;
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

struct DecodedCommand {
    std::uint32_t command = 0;
    std::uint32_t flags = 0;
    std::wstring pinFile;
    std::wstring configPath;
};

struct ApplyToNewTakeoverPayload {
    bool exitRequested = false;
    bool needForegroundTransfer = false;
    std::vector<DecodedCommand> commands;
};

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
    void Reset(HANDLE handle = nullptr) noexcept {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) { CloseHandle(handle_); }
        handle_ = handle;
    }
    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] bool Valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = nullptr;
};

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

[[nodiscard]] bool IsValidUtf16(std::wstring_view text) noexcept {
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

[[nodiscard]] bool IsValidBareRelativeFilename(std::wstring_view name) noexcept {
    if (name.empty() || name.size() > 127u || !IsValidUtf16(name)) { return false; }
    if (name == L"." || name == L".." || name.back() == L'.' || name.back() == L' ') { return false; }
    for (const wchar_t ch : name) {
        if (ch < 0x20u || ch == L'/' || ch == L'\\' || ch == L':' || ch == L'*' || ch == L'?' || ch == L'"' ||
            ch == L'<' || ch == L'>' || ch == L'|') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool CaseInsensitiveEqual(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size() || a.size() > static_cast<std::size_t>(INT_MAX)) { return false; }
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) ==
           CSTR_EQUAL;
}

[[nodiscard]] std::optional<HANDLE> ParseHandleHex(std::wstring_view text) noexcept {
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

[[nodiscard]] std::vector<std::wstring> ParseCommandLineArgs(const wchar_t* cmdLine) {
    std::vector<std::wstring> args;
    if (cmdLine == nullptr) { return args; }
    const wchar_t* p = cmdLine;

    // Skip argv[0] (program name) using standard Windows rules.
    while (*p == L' ' || *p == L'\t') { ++p; }
    bool inQuotes = false;
    while (*p != L'\0' && (inQuotes || (*p != L' ' && *p != L'\t'))) {
        if (*p == L'"') { inQuotes = !inQuotes; }
        ++p;
    }

    while (*p != L'\0') {
        while (*p == L' ' || *p == L'\t') { ++p; }
        if (*p == L'\0') { break; }
        std::wstring arg;
        inQuotes = false;
        while (*p != L'\0') {
            if (*p == L'\\') {
                std::size_t slashes = 0;
                while (*p == L'\\') {
                    ++slashes;
                    ++p;
                }
                if (*p == L'"') {
                    arg.append(slashes / 2u, L'\\');
                    if ((slashes % 2u) != 0u) {
                        arg.push_back(L'"');
                        ++p;
                    } else {
                        inQuotes = !inQuotes;
                        ++p;
                    }
                } else {
                    arg.append(slashes, L'\\');
                }
            } else if (*p == L'"') {
                if (inQuotes && p[1] == L'"') {
                    arg.push_back(L'"');
                    p += 2;
                } else {
                    inQuotes = !inQuotes;
                    ++p;
                }
            } else if (!inQuotes && (*p == L' ' || *p == L'\t')) {
                break;
            } else {
                arg.push_back(*p++);
            }
        }
        args.push_back(std::move(arg));
    }
    return args;
}

[[nodiscard]] std::wstring ReadEnvString(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0u || needed > 4096u) { return {}; }
    std::wstring value(needed, L'\0');
    const DWORD got = GetEnvironmentVariableW(name, value.data(), needed);
    if (got == 0u || got >= needed) { return {}; }
    value.resize(got);
    return value;
}

[[nodiscard]] std::wstring CurrentExecutablePath() {
    std::wstring buffer(32768u, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (len == 0u || len >= buffer.size()) { return {}; }
    buffer.resize(len);
    return buffer;
}

[[nodiscard]] std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) { return {}; }
    const int needed =
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) { return {}; }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed,
                                            nullptr, nullptr);
    if (written <= 0) { return {}; }
    out.resize(static_cast<std::size_t>(written));
    return out;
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

[[nodiscard]] bool IsNonZeroNonce(const std::array<std::uint8_t, 16>& nonce) noexcept {
    return std::any_of(nonce.begin(), nonce.end(), [](std::uint8_t b) { return b != 0u; });
}

[[nodiscard]] bool WriteFrame(HANDLE pipe, std::uint16_t type, std::uint32_t sequence,
                              const std::array<std::uint8_t, 16>& nonce, std::span<const std::uint8_t> payload = {}) {
    if (payload.size() > kMaxHandoffPayloadBytes || sequence == 0u || !IsNonZeroNonce(nonce)) { return false; }
    HandoffFrameHeader hdr{};
    hdr.magic = kHandoffFrameMagic;
    hdr.version = kHandoffFrameVersion;
    hdr.type = type;
    hdr.payloadBytes = static_cast<std::uint32_t>(payload.size());
    hdr.sequence = sequence;
    hdr.nonce = nonce;
    std::array<std::uint8_t, sizeof(hdr)> rawHdr{};
    std::memcpy(rawHdr.data(), &hdr, sizeof(hdr));
    return WriteExact(pipe, rawHdr) && (payload.empty() || WriteExact(pipe, payload));
}

[[nodiscard]] bool ReadFrame(HANDLE pipe, std::uint16_t expectedType, std::uint32_t expectedSequence,
                             const std::array<std::uint8_t, 16>* expectedNonce, HandoffFrameHeader& outHdr,
                             std::vector<std::uint8_t>& outPayload) {
    outHdr = {};
    outPayload.clear();
    std::array<std::uint8_t, sizeof(HandoffFrameHeader)> rawHdr{};
    if (!ReadExact(pipe, rawHdr)) { return false; }
    std::memcpy(&outHdr, rawHdr.data(), sizeof(outHdr));
    if (outHdr.magic != kHandoffFrameMagic || outHdr.version != kHandoffFrameVersion || outHdr.type != expectedType ||
        outHdr.sequence != expectedSequence || outHdr.payloadBytes > kMaxHandoffPayloadBytes ||
        !IsNonZeroNonce(outHdr.nonce)) {
        return false;
    }
    if (expectedNonce != nullptr && outHdr.nonce != *expectedNonce) { return false; }
    outPayload.resize(outHdr.payloadBytes);
    if (!outPayload.empty() && !ReadExact(pipe, outPayload)) {
        outPayload.clear();
        return false;
    }
    return true;
}

class PayloadReader final {
public:
    explicit PayloadReader(std::span<const std::uint8_t> data) noexcept : data_(data) {}
    [[nodiscard]] bool Exhausted() const noexcept { return pos_ == data_.size(); }

    template <typename T> [[nodiscard]] bool ReadPod(T& out) noexcept {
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

private:
    std::span<const std::uint8_t> data_;
    std::size_t pos_ = 0;
};

[[nodiscard]] std::optional<ApplyToNewInitPayload> DecodeApplyToNewInit(std::span<const std::uint8_t> bytes) {
    PayloadReader r(bytes);
    ApplyToNewInitPayload out;
    if (!r.ReadPod(out.applyPid) || !r.ReadSemVer(out.oldVersion) || !r.ReadSemVer(out.targetVersion) ||
        !r.ReadBool(out.performanceLogging) || !r.ReadBool(out.suppressAutoUpdate) || !r.ReadWide(out.targetExePath) ||
        !r.ReadWide(out.configPath) || !r.ReadWide(out.explicitConfigPath) || !r.ReadWide(out.stateFilePath) ||
        !r.ReadWide(out.windowTitle, 256u) || !r.ReadWide(out.applyCopyName, 127u) ||
        !r.ReadWide(out.txnFileName, 127u) || !r.Exhausted()) {
        return std::nullopt;
    }
    if (out.applyPid == 0u || out.targetExePath.empty() || out.configPath.empty() || out.windowTitle.empty() ||
        !IsValidBareRelativeFilename(out.applyCopyName) || !IsValidBareRelativeFilename(out.txnFileName)) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] std::optional<DecodedCommand> DecodeWireCommand(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < sizeof(WireHeader) || bytes.size() > kMaxCopyDataBytes) { return std::nullopt; }
    WireHeader hdr{};
    std::memcpy(&hdr, bytes.data(), sizeof(hdr));
    if (hdr.magic != static_cast<std::uint32_t>(kCopyDataTag) || hdr.version != 1u || (hdr.flags & ~7u) != 0u ||
        hdr.command > kCommandExit) {
        return std::nullopt;
    }
    const std::uint64_t codeUnits = static_cast<std::uint64_t>(hdr.pinCodeUnits) + hdr.configCodeUnits;
    if (sizeof(WireHeader) + codeUnits * sizeof(wchar_t) != bytes.size()) { return std::nullopt; }

    const auto* strBytes = bytes.data() + sizeof(WireHeader);
    std::wstring pin(hdr.pinCodeUnits, L'\0');
    std::wstring cfg(hdr.configCodeUnits, L'\0');
    if (!pin.empty()) { std::memcpy(pin.data(), strBytes, pin.size() * sizeof(wchar_t)); }
    if (!cfg.empty()) {
        std::memcpy(cfg.data(), strBytes + pin.size() * sizeof(wchar_t), cfg.size() * sizeof(wchar_t));
    }

    if (!IsValidUtf16(pin) || !IsValidUtf16(cfg)) { return std::nullopt; }
    if (hdr.command == kCommandPinFile ? pin.empty() : !pin.empty()) { return std::nullopt; }
    if ((hdr.flags & 3u) == 3u) { return std::nullopt; }

    return DecodedCommand{hdr.command, hdr.flags, std::move(pin), std::move(cfg)};
}

[[nodiscard]] std::optional<ApplyToNewTakeoverPayload> DecodeApplyToNewTakeover(std::span<const std::uint8_t> bytes) {
    PayloadReader r(bytes);
    ApplyToNewTakeoverPayload out;
    std::uint32_t count = 0;
    if (!r.ReadBool(out.exitRequested) || !r.ReadBool(out.needForegroundTransfer) || !r.ReadPod(count) ||
        count > kMaxQueuedTakeoverCommands) {
        return std::nullopt;
    }
    out.commands.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::vector<std::uint8_t> raw;
        if (!r.ReadBytes(raw, kMaxCopyDataBytes)) { return std::nullopt; }
        auto cmd = DecodeWireCommand(raw);
        if (!cmd.has_value()) { return std::nullopt; }
        out.commands.push_back(std::move(*cmd));
    }
    if (!r.Exhausted()) { return std::nullopt; }
    return out;
}

[[nodiscard]] bool ConfigMatches(std::wstring_view requested, std::wstring_view active) {
    if (!IsValidUtf16(requested) || !IsValidUtf16(active)) { return false; }
    if (requested.empty()) { return true; }
    if (active.empty()) { return false; }
    try {
        const auto reqNorm = std::filesystem::absolute(std::filesystem::path(requested)).lexically_normal().native();
        const auto actNorm = std::filesystem::absolute(std::filesystem::path(active)).lexically_normal().native();
        return CaseInsensitiveEqual(reqNorm, actNorm);
    } catch (...) { return false; }
}

[[nodiscard]] bool SafeDeleteNonReparseFile(const std::filesystem::path& path) noexcept {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) { return false; }
    if ((attrs & FILE_ATTRIBUTE_READONLY) != 0u) {
        (void)SetFileAttributesW(path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    }
    return DeleteFileW(path.c_str()) != FALSE;
}

struct FixtureState {
    std::mutex mutex;
    std::wstring markerPath;
    std::wstring exePath;
    std::wstring activeConfigPath;
    std::wstring windowTitle;
    bool takeoverExit = false;
    std::vector<std::uint32_t> takeoverCommands;
    std::vector<std::uint32_t> forwardedCommands;
    bool cleanupDone = false;

    void WriteMarkerLocked() const noexcept {
        if (markerPath.empty()) { return; }
        try {
            auto joinList = [](const std::vector<std::uint32_t>& items) {
                std::string out;
                for (std::size_t i = 0; i < items.size(); ++i) {
                    if (i > 0u) { out.push_back(','); }
                    out += std::to_string(items[i]);
                }
                return out;
            };
            std::string body;
            body += "pid=" + std::to_string(GetCurrentProcessId()) + "\n";
            body += "exe_path=" + WideToUtf8(exePath) + "\n";
            body += "window_title=" + WideToUtf8(windowTitle) + "\n";
            body += "takeover_exit=" + std::string(takeoverExit ? "1" : "0") + "\n";
            body += "takeover_count=" + std::to_string(takeoverCommands.size()) + "\n";
            body += "takeover_commands=" + joinList(takeoverCommands) + "\n";
            body += "forwarded_commands=" + joinList(forwardedCommands) + "\n";
            body += "cleanup_done=" + std::string(cleanupDone ? "1" : "0") + "\n";

            const std::wstring tmpPath = markerPath + L".tmp." + std::to_wstring(GetCurrentProcessId());
            ScopedHandle file(
                CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (!file.Valid()) { return; }
            const auto span =
                std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(body.data()), body.size());
            if (!WriteExact(file.Get(), span) || !FlushFileBuffers(file.Get())) {
                file.Reset();
                (void)DeleteFileW(tmpPath.c_str());
                return;
            }
            file.Reset();
            bool moved = false;
            for (int attempt = 0; attempt < 20; ++attempt) {
                if (MoveFileExW(tmpPath.c_str(), markerPath.c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    moved = true;
                    break;
                }
                Sleep(25u);
            }
            if (!moved) { (void)DeleteFileW(tmpPath.c_str()); }
        } catch (...) {}
    }

    void WriteMarker() noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        WriteMarkerLocked();
    }
};

LRESULT CALLBACK FixtureWndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        if (cs != nullptr) { SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams)); }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    auto* state = reinterpret_cast<FixtureState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (message) {
    case WM_COPYDATA: {
        if (state == nullptr || lParam == 0) { return kCopyDataRejected; }
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (cds->dwData != kCopyDataTag || cds->lpData == nullptr || cds->cbData < sizeof(WireHeader) ||
            cds->cbData > kMaxCopyDataBytes) {
            return kCopyDataRejected;
        }
        const auto cmd = DecodeWireCommand(
            std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(cds->lpData), cds->cbData));
        if (!cmd.has_value()) { return kCopyDataRejected; }
        if (!cmd->pinFile.empty() && !std::filesystem::path(cmd->pinFile).is_absolute()) { return kCopyDataRejected; }
        if (!ConfigMatches(cmd->configPath, state->activeConfigPath)) { return kCopyDataConfigConflict; }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->forwardedCommands.push_back(cmd->command);
            state->WriteMarkerLocked();
        }
        if (cmd->command == kCommandExit) { PostQuitMessage(0); }
        return kCopyDataAccepted;
    }
    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        if (wParam != 0) { PostQuitMessage(0); }
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

[[nodiscard]] HWND CreateStagingWindow(HINSTANCE instance, FixtureState* state) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &FixtureWndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kMainWindowClass;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return nullptr; }
    const std::wstring stagingTitle = L"VisPick.Main.Staging." + std::to_wstring(GetCurrentProcessId());
    return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kMainWindowClass, stagingTitle.c_str(), WS_OVERLAPPED,
                           0, 0, 0, 0, nullptr, nullptr, instance, state);
}

} // namespace

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    const auto args = ParseCommandLineArgs(GetCommandLineW());
    if (args.size() != 4u || args[0] != L"--internal-updated-silent") { return 2; }

    const auto parsedMutex = ParseHandleHex(args[1]);
    const auto parsedIn = ParseHandleHex(args[2]);
    const auto parsedOut = ParseHandleHex(args[3]);
    if (!parsedMutex.has_value() || !parsedIn.has_value() || !parsedOut.has_value()) { return 3; }

    // Clear inherit flags on all 3 inherited handles immediately; keep mutex alive until exit.
    if (!ClearHandleInheritFlag(*parsedMutex) || !ClearHandleInheritFlag(*parsedIn) ||
        !ClearHandleInheritFlag(*parsedOut)) {
        return 4;
    }
    ScopedHandle hMutex(*parsedMutex);
    ScopedHandle pipeIn(*parsedIn);
    ScopedHandle pipeOut(*parsedOut);
    if (GetFileType(pipeIn.Get()) != FILE_TYPE_PIPE || GetFileType(pipeOut.Get()) != FILE_TYPE_PIPE) { return 5; }

    HandoffFrameHeader initHdr{};
    std::vector<std::uint8_t> initBytes;
    if (!ReadFrame(pipeIn.Get(), kFrameApplyToNewInit, 4u, nullptr, initHdr, initBytes)) { return 6; }
    const auto init = DecodeApplyToNewInit(initBytes);
    if (!init.has_value()) { return 7; }

    const std::wstring mode = ReadEnvString(L"VISPICK_FIXTURE_MODE");
    if (mode == L"crash_before_ready") { return 77; }
    if (mode == L"hang_before_ready") {
        Sleep(60000u);
        return 79;
    }

    FixtureState state;
    state.markerPath = ReadEnvString(L"VISPICK_FIXTURE_MARKER_PATH");
    state.exePath = CurrentExecutablePath();
    state.activeConfigPath = init->configPath;
    state.windowTitle = init->windowTitle;

    if (mode == L"crash_after_ready" || mode == L"hang_after_ready") {
        HWND stagingHwnd = CreateStagingWindow(instance, &state);
        if (stagingHwnd == nullptr) { return 8; }
        (void)WriteFrame(pipeOut.Get(), kFrameNewToApplyReady, 5u, initHdr.nonce);
        if (mode == L"crash_after_ready") {
            DestroyWindow(stagingHwnd);
            return 78;
        }
        Sleep(60000u);
        DestroyWindow(stagingHwnd);
        return 80;
    }

    ScopedHandle hApply(OpenProcess(SYNCHRONIZE, FALSE, init->applyPid));
    HWND hwnd = CreateStagingWindow(instance, &state);
    if (hwnd == nullptr) { return 9; }

    if (!WriteFrame(pipeOut.Get(), kFrameNewToApplyReady, 5u, initHdr.nonce)) {
        DestroyWindow(hwnd);
        return 10;
    }

    HandoffFrameHeader takeoverHdr{};
    std::vector<std::uint8_t> takeoverBytes;
    if (!ReadFrame(pipeIn.Get(), kFrameApplyToNewTakeover, 6u, &initHdr.nonce, takeoverHdr, takeoverBytes)) {
        DestroyWindow(hwnd);
        return 11;
    }
    const auto takeover = DecodeApplyToNewTakeover(takeoverBytes);
    if (!takeover.has_value()) {
        DestroyWindow(hwnd);
        return 12;
    }

    // Publish public window title via SendMessageW(WM_SETTEXT) before sending ACK.
    SendMessageW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(init->windowTitle.c_str()));

    bool shouldQuitImmediately = takeover->exitRequested;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.takeoverExit = takeover->exitRequested;
        for (const auto& cmd : takeover->commands) {
            state.takeoverCommands.push_back(cmd.command);
            if (cmd.command == kCommandExit) { shouldQuitImmediately = true; }
        }
    }

    if (!WriteFrame(pipeOut.Get(), kFrameNewToApplyAck, 7u, initHdr.nonce)) {
        DestroyWindow(hwnd);
        return 13;
    }

    pipeIn.Reset();
    pipeOut.Reset();
    state.WriteMarker();

    // Background thread waits for Apply exit, deletes apply copy then .txn, and updates marker.
    const std::filesystem::path targetExePath(init->targetExePath);
    const std::filesystem::path targetDir = targetExePath.parent_path();
    const std::wstring targetName = targetExePath.filename().native();
    const std::wstring applyCopyName = init->applyCopyName;
    const std::wstring txnFileName = init->txnFileName;
    HANDLE rawApply = hApply.Get();

    std::thread cleanupThread([rawApply, targetDir, targetName, applyCopyName, txnFileName, &state]() {
        if (rawApply != nullptr && rawApply != INVALID_HANDLE_VALUE) { (void)WaitForSingleObject(rawApply, 15000u); }
        bool applyDeleted = true;
        if (IsValidBareRelativeFilename(applyCopyName) && !CaseInsensitiveEqual(applyCopyName, targetName)) {
            applyDeleted = false;
            for (int attempt = 0; attempt < 30; ++attempt) {
                if (SafeDeleteNonReparseFile(targetDir / applyCopyName)) {
                    applyDeleted = true;
                    break;
                }
                Sleep(100u);
            }
        }
        bool txnDeleted = true;
        if (IsValidBareRelativeFilename(txnFileName) && !CaseInsensitiveEqual(txnFileName, targetName)) {
            txnDeleted = false;
            for (int attempt = 0; attempt < 20; ++attempt) {
                if (SafeDeleteNonReparseFile(targetDir / txnFileName)) {
                    txnDeleted = true;
                    break;
                }
                Sleep(50u);
            }
        }
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.cleanupDone = applyDeleted && txnDeleted;
            state.WriteMarkerLocked();
        }
    });

    if (shouldQuitImmediately) { PostQuitMessage(0); }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    DestroyWindow(hwnd);
    if (cleanupThread.joinable()) { cleanupThread.join(); }
    state.WriteMarker();
    return 0;
}
