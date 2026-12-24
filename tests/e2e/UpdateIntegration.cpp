// End-to-end integration tests for VisPick x64 auto-update (Fetch/Apply/Takeover/Rollback).
// Uses an isolated 127.0.0.1:0 Winsock2 HTTP server, unique per-scenario identities,
// isolated scratch directories, and Job Object process cleanup.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>

#include "core/AppCommand.h"
#include "core/Config.h"
#include "core/Paths.h"
#include "imaging/Bitmap.h"
#include "imaging/ImageCodec.h"
#include "platform/Console.h"
#include "platform/SingleInstance.h"
#include "update/UpdateMetadata.h"
#include "update/UpdateRunner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using namespace vispick;
using namespace vispick::update;

struct CliPaths {
    std::filesystem::path product;
    std::filesystem::path testApp;
    std::filesystem::path fixture9900;
    std::filesystem::path fixture9901;
    std::filesystem::path x86Product;
};

// ============================================================================
// Pure RFC 6234 SHA-256 & Binary Utilities
// ============================================================================

[[nodiscard]] std::uint32_t Rotr32(std::uint32_t x, unsigned n) noexcept {
    return (x >> n) | (x << (32u - n));
}

[[nodiscard]] std::array<std::uint8_t, 32> ComputeSha256(std::span<const std::uint8_t> data) {
    constexpr std::array<std::uint32_t, 64> kK = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    std::array<std::uint32_t, 8> h = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    const std::uint64_t totalBits = static_cast<std::uint64_t>(data.size()) * 8ULL;
    auto processBlock = [&](const std::uint8_t* block) noexcept {
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16u; ++i) {
            const std::size_t o = i * 4u;
            w[i] = (static_cast<std::uint32_t>(block[o]) << 24u) | (static_cast<std::uint32_t>(block[o + 1u]) << 16u) |
                   (static_cast<std::uint32_t>(block[o + 2u]) << 8u) | static_cast<std::uint32_t>(block[o + 3u]);
        }
        for (std::size_t i = 16u; i < 64u; ++i) {
            const std::uint32_t s0 = Rotr32(w[i - 15u], 7u) ^ Rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
            const std::uint32_t s1 = Rotr32(w[i - 2u], 17u) ^ Rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (std::size_t i = 0; i < 64u; ++i) {
            const std::uint32_t S1 = Rotr32(e, 6u) ^ Rotr32(e, 11u) ^ Rotr32(e, 25u);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = hh + S1 + ch + kK[i] + w[i];
            const std::uint32_t S0 = Rotr32(a, 2u) ^ Rotr32(a, 13u) ^ Rotr32(a, 22u);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = S0 + maj;
            hh = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    };

    std::size_t offset = 0;
    while (data.size() - offset >= 64u) {
        processBlock(data.data() + offset);
        offset += 64u;
    }
    std::array<std::uint8_t, 128> tail{};
    const std::size_t rem = data.size() - offset;
    if (rem > 0u) { std::memcpy(tail.data(), data.data() + offset, rem); }
    tail[rem] = 0x80u;
    const std::size_t paddedLen = (rem + 9u <= 64u) ? 64u : 128u;
    for (int i = 0; i < 8; ++i) {
        tail[paddedLen - 8u + static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>((totalBits >> ((7 - i) * 8)) & 0xFFu);
    }
    processBlock(tail.data());
    if (paddedLen == 128u) { processBlock(tail.data() + 64u); }

    std::array<std::uint8_t, 32> out{};
    for (std::size_t i = 0; i < 8u; ++i) {
        out[i * 4u + 0u] = static_cast<std::uint8_t>((h[i] >> 24u) & 0xFFu);
        out[i * 4u + 1u] = static_cast<std::uint8_t>((h[i] >> 16u) & 0xFFu);
        out[i * 4u + 2u] = static_cast<std::uint8_t>((h[i] >> 8u) & 0xFFu);
        out[i * 4u + 3u] = static_cast<std::uint8_t>(h[i] & 0xFFu);
    }
    return out;
}

[[nodiscard]] std::string ToLowerHex(std::span<const std::uint8_t> bytes) {
    constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2u);
    for (const std::uint8_t b : bytes) {
        out.push_back(kHex[b >> 4u]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

[[nodiscard]] std::array<std::uint8_t, 16> MakeTestNonce() {
    static std::atomic<std::uint64_t> counter{1u};
    LARGE_INTEGER qpc{};
    (void)QueryPerformanceCounter(&qpc);
    struct Seed {
        std::uint64_t seq;
        std::uint64_t tick;
        std::uint64_t qpcVal;
        std::uint32_t pid;
        std::uint32_t tid;
    } seed{counter.fetch_add(1u), GetTickCount64(), static_cast<std::uint64_t>(qpc.QuadPart), GetCurrentProcessId(),
           GetCurrentThreadId()};
    std::array<std::uint8_t, sizeof(seed)> raw{};
    std::memcpy(raw.data(), &seed, sizeof(seed));
    const auto digest = ComputeSha256(raw);
    std::array<std::uint8_t, 16> nonce{};
    std::memcpy(nonce.data(), digest.data(), nonce.size());
    nonce[0] |= 1u;
    return nonce;
}

[[nodiscard]] std::vector<std::uint8_t> ReadBinaryFile(const std::filesystem::path& path) {
    HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("Cannot open file for reading: " + path.string() +
                                 " (err=" + std::to_string(GetLastError()) + ")");
    }
    struct FileCloser {
        HANDLE h;
        ~FileCloser() { CloseHandle(h); }
    } closer{raw};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(raw, &size) || size.QuadPart < 0) {
        throw std::runtime_error("Cannot size file: " + path.string());
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 65536u));
        DWORD got = 0;
        if (!ReadFile(raw, bytes.data() + offset, chunk, &got, nullptr) || got == 0u) {
            throw std::runtime_error("Cannot read file: " + path.string());
        }
        offset += got;
    }
    return bytes;
}

[[nodiscard]] std::string ReadTextFile(const std::filesystem::path& path) {
    const auto bytes = ReadBinaryFile(path);
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void WriteBinaryFile(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    out.close();
    if (!out) { throw std::runtime_error("Cannot write file: " + path.string()); }
}

void WriteTextFile(const std::filesystem::path& path, std::string_view text) {
    WriteBinaryFile(path,
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

[[nodiscard]] std::string FileSha256Hex(const std::filesystem::path& path) {
    return ToLowerHex(ComputeSha256(ReadBinaryFile(path)));
}

[[nodiscard]] std::string LowerAsciiCopy(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) { out.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch); }
    return out;
}

[[nodiscard]] std::wstring LowerWideCopy(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (const wchar_t ch : text) {
        out.push_back((ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch);
    }
    return out;
}

[[nodiscard]] std::size_t CountAsciiOccurrences(std::span<const std::uint8_t> haystack, std::string_view needle,
                                                bool caseInsensitive) {
    if (needle.empty() || haystack.size() < needle.size()) { return 0u; }
    std::size_t count = 0;
    const auto matchByte = [caseInsensitive](std::uint8_t a, char b) noexcept {
        auto ua = a;
        auto ub = static_cast<std::uint8_t>(b);
        if (caseInsensitive) {
            if (ua >= 'A' && ua <= 'Z') { ua = static_cast<std::uint8_t>(ua + ('a' - 'A')); }
            if (ub >= 'A' && ub <= 'Z') { ub = static_cast<std::uint8_t>(ub + ('a' - 'A')); }
        }
        return ua == ub;
    };
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (!matchByte(haystack[i + j], needle[j])) {
                ok = false;
                break;
            }
        }
        if (ok) { ++count; }
    }
    return count;
}

[[nodiscard]] std::size_t CountUtf16LeOccurrences(std::span<const std::uint8_t> haystack, std::string_view asciiNeedle,
                                                  bool caseInsensitive) {
    const std::size_t needleBytes = asciiNeedle.size() * 2u;
    if (asciiNeedle.empty() || haystack.size() < needleBytes) { return 0u; }
    std::size_t count = 0;
    for (std::size_t i = 0; i + needleBytes <= haystack.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0; j < asciiNeedle.size(); ++j) {
            if (haystack[i + j * 2u + 1u] != 0u) {
                ok = false;
                break;
            }
            auto ua = haystack[i + j * 2u];
            auto ub = static_cast<std::uint8_t>(asciiNeedle[j]);
            if (caseInsensitive) {
                if (ua >= 'A' && ua <= 'Z') { ua = static_cast<std::uint8_t>(ua + ('a' - 'A')); }
                if (ub >= 'A' && ub <= 'Z') { ub = static_cast<std::uint8_t>(ub + ('a' - 'A')); }
            }
            if (ua != ub) {
                ok = false;
                break;
            }
        }
        if (ok) { ++count; }
    }
    return count;
}

[[nodiscard]] std::size_t CountSubstring(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) { return 0u; }
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

[[nodiscard]] bool IntegrationTxnSha256(std::span<const std::uint8_t> data,
                                        std::array<std::uint8_t, 32>& out) noexcept {
    try {
        out = ComputeSha256(data);
        return true;
    } catch (...) { return false; }
}

void Require(bool condition, const std::string& message) {
    if (!condition) { throw std::runtime_error(message); }
}

bool WaitUntil(const std::function<bool()>& predicate, DWORD timeoutMs = 15000u, DWORD pollMs = 20u) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (predicate()) { return true; }
        if (Clock::now() >= deadline) { return false; }
        Sleep(pollMs);
    }
}

// ============================================================================
// RAII Win32 / Job / Environment Helpers
// ============================================================================

class ScopedHandle final {
public:
    explicit ScopedHandle(HANDLE h = nullptr) noexcept : h_(h) {}
    ~ScopedHandle() { Reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : h_(std::exchange(other.h_, nullptr)) {}
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            Reset();
            h_ = std::exchange(other.h_, nullptr);
        }
        return *this;
    }
    void Reset(HANDLE h = nullptr) noexcept {
        if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE) { CloseHandle(h_); }
        h_ = h;
    }
    [[nodiscard]] HANDLE Get() const noexcept { return h_; }
    [[nodiscard]] bool Valid() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_ = nullptr;
};

class WsaGuard final {
public:
    WsaGuard() {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) { throw std::runtime_error("WSAStartup failed"); }
    }
    ~WsaGuard() { WSACleanup(); }
    WsaGuard(const WsaGuard&) = delete;
    WsaGuard& operator=(const WsaGuard&) = delete;
};

class ReadOnlyAttrGuard final {
public:
    explicit ReadOnlyAttrGuard(std::filesystem::path path) : path_(std::move(path)) {
        const DWORD attrs = GetFileAttributesW(path_.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) { throw std::runtime_error("ReadOnlyAttrGuard: file missing"); }
        if (!SetFileAttributesW(path_.c_str(), attrs | FILE_ATTRIBUTE_READONLY)) {
            throw std::runtime_error("ReadOnlyAttrGuard: SetFileAttributesW failed");
        }
        armed_ = true;
    }
    ~ReadOnlyAttrGuard() { Restore(); }
    void Restore() noexcept {
        if (!armed_) { return; }
        const DWORD attrs = GetFileAttributesW(path_.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            (void)SetFileAttributesW(path_.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
        }
        armed_ = false;
    }
    ReadOnlyAttrGuard(const ReadOnlyAttrGuard&) = delete;
    ReadOnlyAttrGuard& operator=(const ReadOnlyAttrGuard&) = delete;

private:
    std::filesystem::path path_;
    bool armed_ = false;
};

[[nodiscard]] std::wstring QuoteArg(std::wstring_view arg) {
    std::wstring out = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++slashes;
        } else if (ch == L'"') {
            out.append(slashes * 2u + 1u, L'\\');
            out.push_back(L'"');
            slashes = 0;
        } else {
            out.append(slashes, L'\\');
            slashes = 0;
            out.push_back(ch);
        }
    }
    out.append(slashes * 2u, L'\\');
    out.push_back(L'"');
    return out;
}

[[nodiscard]] std::vector<wchar_t> BuildEnvironmentBlock(const std::map<std::wstring, std::wstring>& overrides) {
    wchar_t* rawEnv = GetEnvironmentStringsW();
    if (rawEnv == nullptr) { throw std::runtime_error("GetEnvironmentStringsW failed"); }
    struct EnvGuard {
        wchar_t* ptr;
        ~EnvGuard() { FreeEnvironmentStringsW(ptr); }
    } guard{rawEnv};

    std::vector<std::wstring> entries;
    for (const wchar_t* cur = rawEnv; *cur != L'\0';) {
        const std::wstring_view entry(cur);
        const std::size_t eq = entry.find(L'=');
        bool keep = true;
        if (eq != std::wstring_view::npos && eq > 0u) {
            const std::wstring keyUpper = LowerWideCopy(entry.substr(0u, eq));
            if (keyUpper.starts_with(L"vispick_update_test_") || keyUpper.starts_with(L"vispick_fixture_")) {
                keep = false;
            }
            for (const auto& [k, _] : overrides) {
                if (LowerWideCopy(k) == keyUpper) {
                    keep = false;
                    break;
                }
            }
        }
        if (keep) { entries.emplace_back(entry); }
        cur += entry.size() + 1u;
    }
    for (const auto& [k, v] : overrides) {
        if (!v.empty()) { entries.push_back(k + L"=" + v); }
    }
    std::sort(entries.begin(), entries.end(),
              [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });

    std::vector<wchar_t> block;
    for (const auto& e : entries) {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

// ============================================================================
// Loopback Winsock2 HTTP/1.1 Test Server (127.0.0.1:0)
// ============================================================================

struct ReleaseRouteConfig {
    int metadataStatus = 200;
    bool supportEtag304 = true;
    std::string etag = "\"vispick-test-etag-1\"";
    SemVer version{99, 0, 0};
    std::string declaredSha256;
    std::uint64_t declaredSize = 0;
    std::vector<std::uint8_t> payload;
};

[[nodiscard]] std::string BuildReleaseJson(std::uint16_t port, SemVer version, std::uint64_t declaredSize,
                                           std::string_view declaredSha256Lower) {
    const std::string tag = version.FormatTag();
    const std::string exeName = BuildExpectedExeFilename(version);
    const std::string base = "http://127.0.0.1:" + std::to_string(port);
    const std::string downloadUrl = base + "/1031193940/VisPicker/releases/download/" + tag + "/" + exeName;
    const std::string apiAssetUrl = base + "/repos/1031193940/VisPicker/releases/assets/1001";

    // Exact UTF-8 attachment section matching UpdateMetadata.cpp verbatim.
    std::string body = "## \xE6\x9C\xAC\xE6\xAC\xA1\xE5\x8F\x91\xE5\xB8\x83\xE9\x99\x84\xE4\xBB\xB6\\r\\n";
    body += "\xE6\x96\x87\xE4\xBB\xB6\xEF\xBC\x9A`" + exeName + "`\xEF\xBC\x88Windows x64\xEF\xBC\x89\\r\\n";
    body += "\xE5\xA4\xA7\xE5\xB0\x8F\xEF\xBC\x9A" + std::to_string(declaredSize) +
            " \xE5\xAD\x97\xE8\x8A\x82\xE3\x80\x82\\r\\n";
    body += "SHA256\xEF\xBC\x9A`" + std::string(declaredSha256Lower) + "`\\r\\n";

    std::ostringstream js;
    js << "{"
       << "\"tag_name\":\"" << tag << "\","
       << "\"draft\":false,"
       << "\"prerelease\":false,"
       << "\"body\":\"" << body << "\","
       << "\"assets\":[{"
       << "\"id\":1001,"
       << "\"name\":\"" << exeName << "\","
       << "\"size\":" << declaredSize << ","
       << "\"state\":\"uploaded\","
       << "\"url\":\"" << apiAssetUrl << "\","
       << "\"browser_download_url\":\"" << downloadUrl << "\","
       << "\"digest\":\"sha256:" << declaredSha256Lower << "\""
       << "}]}";
    const std::string result = js.str();
    const UrlPolicyOptions policy{true};
    const auto check = ParseLatestReleaseJson(result, policy);
    Require(check.Ok(), "Internal error: generated release JSON rejected: " + check.message);
    return result;
}

class LoopbackHttpServer final {
public:
    LoopbackHttpServer() {
        listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock_ == INVALID_SOCKET) { throw std::runtime_error("socket() failed"); }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listenSock_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
            throw std::runtime_error("bind(127.0.0.1:0) failed");
        }
        int addrLen = sizeof(addr);
        if (getsockname(listenSock_, reinterpret_cast<sockaddr*>(&addr), &addrLen) == SOCKET_ERROR) {
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
            throw std::runtime_error("getsockname() failed");
        }
        port_ = ntohs(addr.sin_port);
        if (listen(listenSock_, SOMAXCONN) == SOCKET_ERROR) {
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
            throw std::runtime_error("listen() failed");
        }
        acceptThread_ = std::thread([this]() { AcceptLoop(); });
    }

    ~LoopbackHttpServer() { Stop(); }
    LoopbackHttpServer(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

    void Stop() noexcept {
        stop_.store(true, std::memory_order_release);
        if (listenSock_ != INVALID_SOCKET) {
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
        }
        if (acceptThread_.joinable()) { acceptThread_.join(); }
    }

    [[nodiscard]] std::uint16_t Port() const noexcept { return port_; }
    [[nodiscard]] std::wstring BaseUrlWide() const { return L"http://127.0.0.1:" + std::to_wstring(port_); }

    void ConfigureRelease(ReleaseRouteConfig cfg) {
        std::lock_guard<std::mutex> lock(mutex_);
        route_ = std::move(cfg);
    }

    void ResetCounters() {
        std::lock_guard<std::mutex> lock(mutex_);
        metadataRequests_ = 0;
        downloadEntryRequests_ = 0;
        cdnDownloadRequests_ = 0;
        totalRequests_ = 0;
    }

    struct Stats {
        std::size_t metadataRequests = 0;
        std::size_t downloadEntryRequests = 0;
        std::size_t cdnDownloadRequests = 0;
        std::size_t totalRequests = 0;
    };

    [[nodiscard]] Stats GetStats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {metadataRequests_, downloadEntryRequests_, cdnDownloadRequests_, totalRequests_};
    }

private:
    static bool SendAll(SOCKET s, const char* data, std::size_t len) noexcept {
        std::size_t sentTotal = 0;
        while (sentTotal < len) {
            const int chunk = static_cast<int>(std::min<std::size_t>(len - sentTotal, 65536u));
            const int sent = send(s, data + sentTotal, chunk, 0);
            if (sent <= 0) { return false; }
            sentTotal += static_cast<std::size_t>(sent);
        }
        return true;
    }

    void HandleClient(SOCKET client) noexcept {
        struct SockCloser {
            SOCKET s;
            ~SockCloser() { closesocket(s); }
        } closer{client};

        const DWORD timeoutMs = 5000u;
        (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

        std::string request;
        request.reserve(1024u);
        std::array<char, 2048> buf{};
        while (request.find("\r\n\r\n") == std::string::npos && request.size() < 16384u) {
            const int got = recv(client, buf.data(), static_cast<int>(buf.size()), 0);
            if (got <= 0) { return; }
            request.append(buf.data(), static_cast<std::size_t>(got));
        }

        const std::size_t firstLineEnd = request.find("\r\n");
        if (firstLineEnd == std::string::npos) { return; }
        const std::string_view reqLine(request.data(), firstLineEnd);
        const std::size_t sp1 = reqLine.find(' ');
        const std::size_t sp2 = (sp1 == std::string_view::npos) ? std::string_view::npos : reqLine.find(' ', sp1 + 1u);
        if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) { return; }
        const std::string_view method = reqLine.substr(0u, sp1);
        const std::string path(reqLine.substr(sp1 + 1u, sp2 - sp1 - 1u));
        if (method != "GET") { return; }

        std::string ifNoneMatch;
        std::size_t pos = firstLineEnd + 2u;
        while (pos < request.size()) {
            const std::size_t end = request.find("\r\n", pos);
            if (end == std::string::npos || end == pos) { break; }
            const std::string_view line(request.data() + pos, end - pos);
            const std::size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                if (LowerAsciiCopy(line.substr(0u, colon)) == "if-none-match") {
                    std::string_view val = line.substr(colon + 1u);
                    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) { val.remove_prefix(1u); }
                    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) { val.remove_suffix(1u); }
                    ifNoneMatch = std::string(val);
                }
            }
            pos = end + 2u;
        }

        ReleaseRouteConfig cfg;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++totalRequests_;
            cfg = route_;
            const std::string expectedEntryPath = "/1031193940/VisPicker/releases/download/" + cfg.version.FormatTag() +
                                                  "/" + BuildExpectedExeFilename(cfg.version);
            const std::string expectedCdnPath = "/cdn/" + BuildExpectedExeFilename(cfg.version) + "?sig=test";
            if (path == "/repos/1031193940/VisPicker/releases/latest") {
                ++metadataRequests_;
            } else if (path == expectedEntryPath) {
                ++downloadEntryRequests_;
            } else if (path == expectedCdnPath) {
                ++cdnDownloadRequests_;
            }
        }

        const std::string expectedEntryPath = "/1031193940/VisPicker/releases/download/" + cfg.version.FormatTag() +
                                              "/" + BuildExpectedExeFilename(cfg.version);
        const std::string expectedCdnPath = "/cdn/" + BuildExpectedExeFilename(cfg.version) + "?sig=test";

        if (path == "/repos/1031193940/VisPicker/releases/latest") {
            if (cfg.metadataStatus != 200) {
                const std::string resp = "HTTP/1.1 " + std::to_string(cfg.metadataStatus) +
                                         " Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                (void)SendAll(client, resp.data(), resp.size());
                return;
            }
            if (cfg.supportEtag304 && !cfg.etag.empty() && ifNoneMatch == cfg.etag) {
                const std::string resp = "HTTP/1.1 304 Not Modified\r\nETag: " + cfg.etag +
                                         "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                (void)SendAll(client, resp.data(), resp.size());
                return;
            }
            std::string body;
            try {
                body = BuildReleaseJson(port_, cfg.version, cfg.declaredSize, cfg.declaredSha256);
            } catch (...) {
                const std::string err =
                    "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                (void)SendAll(client, err.data(), err.size());
                return;
            }
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n";
            if (!cfg.etag.empty()) { hdr += "ETag: " + cfg.etag + "\r\n"; }
            hdr += "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
            (void)SendAll(client, hdr.data(), hdr.size());
            (void)SendAll(client, body.data(), body.size());
            return;
        }

        if (path == expectedEntryPath) {
            const std::string loc = "http://127.0.0.1:" + std::to_string(port_) + expectedCdnPath;
            const std::string resp =
                "HTTP/1.1 302 Found\r\nLocation: " + loc + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            (void)SendAll(client, resp.data(), resp.size());
            return;
        }

        if (path == expectedCdnPath) {
            const std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
                                    std::to_string(cfg.payload.size()) + "\r\nConnection: close\r\n\r\n";
            (void)SendAll(client, hdr.data(), hdr.size());
            if (!cfg.payload.empty()) {
                (void)SendAll(client, reinterpret_cast<const char*>(cfg.payload.data()), cfg.payload.size());
            }
            return;
        }

        const std::string notFound = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        (void)SendAll(client, notFound.data(), notFound.size());
    }

    void AcceptLoop() noexcept {
        while (!stop_.load(std::memory_order_acquire)) {
            SOCKET client = accept(listenSock_, nullptr, nullptr);
            if (client == INVALID_SOCKET) { break; }
            HandleClient(client);
        }
    }

    SOCKET listenSock_ = INVALID_SOCKET;
    std::uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread acceptThread_;
    mutable std::mutex mutex_;
    ReleaseRouteConfig route_;
    std::size_t metadataRequests_ = 0;
    std::size_t downloadEntryRequests_ = 0;
    std::size_t cdnDownloadRequests_ = 0;
    std::size_t totalRequests_ = 0;
};

// ============================================================================
// Scenario Isolation, Process Launching, Marker & Window Utilities
// ============================================================================

struct WindowQuery {
    DWORD pid = 0;
    const wchar_t* className = nullptr;
    bool visibleOnly = false;
    HWND found = nullptr;
};

BOOL CALLBACK EnumWindowByClassAndPid(HWND hwnd, LPARAM lParam) noexcept {
    auto* q = reinterpret_cast<WindowQuery*>(lParam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != q->pid) { return TRUE; }
    if (q->visibleOnly && !IsWindowVisible(hwnd)) { return TRUE; }
    std::array<wchar_t, 128> cls{};
    if (GetClassNameW(hwnd, cls.data(), static_cast<int>(cls.size())) != 0 &&
        std::wstring_view(cls.data()) == q->className) {
        q->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

[[nodiscard]] HWND FindWindowForPid(DWORD pid, const wchar_t* className, bool visibleOnly = false) noexcept {
    WindowQuery q{pid, className, visibleOnly, nullptr};
    EnumWindows(EnumWindowByClassAndPid, reinterpret_cast<LPARAM>(&q));
    return q.found;
}

[[nodiscard]] std::optional<DWORD> FindMainWindowPid(const std::wstring& windowTitle) noexcept {
    const HWND hwnd = FindWindowW(SingleInstance::MainWindowClass, windowTitle.c_str());
    if (hwnd == nullptr) { return std::nullopt; }
    DWORD pid = 0;
    if (GetWindowThreadProcessId(hwnd, &pid) == 0u || pid == 0u) { return std::nullopt; }
    return pid;
}

[[nodiscard]] ForwardResult ForwardCommand(const std::wstring& identity, const LaunchOptions& opts,
                                           DWORD timeoutMs = 15000u) {
    SingleInstance client(identity);
    if (client.IsPrimary()) { return ForwardResult::Unavailable; }
    return client.Forward(opts, timeoutMs);
}

struct MarkerData {
    DWORD pid = 0;
    std::string exePath;
    std::string windowTitle;
    bool takeoverExit = false;
    std::size_t takeoverCount = 0;
    std::vector<std::uint32_t> takeoverCommands;
    std::vector<std::uint32_t> forwardedCommands;
    bool cleanupDone = false;
};

[[nodiscard]] std::vector<std::uint32_t> ParseCommaUintList(std::string_view text) {
    std::vector<std::uint32_t> out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t comma = text.find(',', pos);
        const std::string_view token =
            (comma == std::string_view::npos) ? text.substr(pos) : text.substr(pos, comma - pos);
        if (!token.empty()) { out.push_back(static_cast<std::uint32_t>(std::stoul(std::string(token)))); }
        if (comma == std::string_view::npos) { break; }
        pos = comma + 1u;
    }
    return out;
}

[[nodiscard]] std::optional<MarkerData> TryReadMarker(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) { return std::nullopt; }
    try {
        const std::string text = ReadTextFile(path);
        if (text.find("cleanup_done=") == std::string::npos) { return std::nullopt; }
        MarkerData m;
        std::istringstream iss(text);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') { line.pop_back(); }
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos) { continue; }
            const std::string key = line.substr(0u, eq);
            const std::string val = line.substr(eq + 1u);
            if (key == "pid") {
                m.pid = static_cast<DWORD>(std::stoul(val));
            } else if (key == "exe_path") {
                m.exePath = val;
            } else if (key == "window_title") {
                m.windowTitle = val;
            } else if (key == "takeover_exit") {
                m.takeoverExit = (val == "1");
            } else if (key == "takeover_count") {
                m.takeoverCount = static_cast<std::size_t>(std::stoull(val));
            } else if (key == "takeover_commands") {
                m.takeoverCommands = ParseCommaUintList(val);
            } else if (key == "forwarded_commands") {
                m.forwardedCommands = ParseCommaUintList(val);
            } else if (key == "cleanup_done") {
                m.cleanupDone = (val == "1");
            }
        }
        if (m.pid == 0u) { return std::nullopt; }
        return m;
    } catch (...) { return std::nullopt; }
}

[[nodiscard]] bool IsUpdateArtifactFilename(std::wstring_view filename) {
    const std::wstring lower = LowerWideCopy(filename);
    return lower.find(L".update.txn") != std::wstring::npos || lower.starts_with(L".vispick-upd-") ||
           lower.starts_with(L".vispick-bak-") || lower.starts_with(L".vispick-apply-") || lower.ends_with(L".txn") ||
           lower.ends_with(L".apply") || lower.ends_with(L".staged") || lower.ends_with(L".bak");
}

[[nodiscard]] std::vector<std::wstring> FindUpdateArtifacts(const std::filesystem::path& dir) {
    std::vector<std::wstring> found;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::wstring name = entry.path().filename().native();
        if (IsUpdateArtifactFilename(name)) { found.push_back(name); }
    }
    return found;
}

[[nodiscard]] bool HasStagedUpdateFile(const std::filesystem::path& dir) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::wstring lower = LowerWideCopy(entry.path().filename().native());
        if (lower.starts_with(L".vispick-upd-") && lower.ends_with(L".tmp")) { return true; }
    }
    return false;
}

class ScenarioScope final {
public:
    explicit ScenarioScope(int scenarioIndex) {
        static std::atomic<unsigned> seq{0u};
        const DWORD pid = GetCurrentProcessId();
        const unsigned id = seq.fetch_add(1u);
        identity_ = L"VisPickUpdE2E." + std::to_wstring(pid) + L"." + std::to_wstring(scenarioIndex) + L"." +
                    std::to_wstring(id);
        {
            SingleInstance probe(identity_);
            windowTitle_ = probe.WindowTitle();
        }
        root_ = std::filesystem::temp_directory_path() /
                (L"VisPick-upd-e2e-" + std::to_wstring(pid) + L"-" + std::to_wstring(scenarioIndex) + L"-" +
                 std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(id));
        appDir_ = root_ / L"app";
        metaDir_ = root_ / L"meta";
        std::filesystem::create_directories(appDir_);
        std::filesystem::create_directories(metaDir_);

        job_.Reset(CreateJobObjectW(nullptr, nullptr));
        if (job_.Valid()) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            (void)SetInformationJobObject(job_.Get(), JobObjectExtendedLimitInformation, &info, sizeof(info));
        }
    }

    ~ScenarioScope() {
        // Best-effort graceful close of any still-running main window first.
        const HWND hwnd = FindWindowW(SingleInstance::MainWindowClass, windowTitle_.c_str());
        if (hwnd != nullptr) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            Sleep(150u);
        }
        // Kill any surviving descendants immediately via Job Object.
        job_.Reset();
        Sleep(100u);

        // Normalize attributes and remove our private scratch tree cleanly.
        std::error_code ec;
        for (int attempt = 0; attempt < 25; ++attempt) {
            if (!std::filesystem::exists(root_, ec)) { break; }
            for (auto it = std::filesystem::recursive_directory_iterator(root_, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                (void)SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
            }
            std::filesystem::remove_all(root_, ec);
            if (!ec) { break; }
            Sleep(100u);
        }
    }

    ScenarioScope(const ScenarioScope&) = delete;
    ScenarioScope& operator=(const ScenarioScope&) = delete;

    [[nodiscard]] const std::wstring& Identity() const noexcept { return identity_; }
    [[nodiscard]] const std::wstring& WindowTitle() const noexcept { return windowTitle_; }
    [[nodiscard]] const std::filesystem::path& AppDir() const noexcept { return appDir_; }
    [[nodiscard]] const std::filesystem::path& MetaDir() const noexcept { return metaDir_; }
    [[nodiscard]] std::filesystem::path StatePath() const { return metaDir_ / L"update-state.ini"; }
    [[nodiscard]] std::filesystem::path MarkerPath() const { return metaDir_ / L"fixture-marker.txt"; }

    struct LaunchedProcess {
        ScopedHandle process;
        DWORD pid = 0;
    };

    struct SuspendedProcess {
        ScopedHandle process;
        ScopedHandle thread;
        DWORD pid = 0;
    };

    [[nodiscard]] SuspendedProcess LaunchSuspended(const std::filesystem::path& exePath,
                                                   const std::vector<std::wstring>& args,
                                                   const std::map<std::wstring, std::wstring>& envOverrides) const {
        std::wstring cmdLine = QuoteArg(exePath.native());
        for (const auto& a : args) {
            cmdLine.push_back(L' ');
            cmdLine += QuoteArg(a);
        }
        auto envBlock = BuildEnvironmentBlock(envOverrides);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;

        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exePath.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
                            CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, envBlock.data(),
                            exePath.parent_path().c_str(), &si, &pi)) {
            throw std::runtime_error("CreateProcessW failed: " + std::to_string(GetLastError()));
        }
        ScopedHandle hThread(pi.hThread);
        ScopedHandle hProcess(pi.hProcess);
        if (job_.Valid()) { (void)AssignProcessToJobObject(job_.Get(), hProcess.Get()); }
        return {std::move(hProcess), std::move(hThread), pi.dwProcessId};
    }

    [[nodiscard]] LaunchedProcess Launch(const std::filesystem::path& exePath, const std::vector<std::wstring>& args,
                                         const std::map<std::wstring, std::wstring>& envOverrides) const {
        auto suspended = LaunchSuspended(exePath, args, envOverrides);
        if (ResumeThread(suspended.thread.Get()) == static_cast<DWORD>(-1)) {
            (void)TerminateProcess(suspended.process.Get(), 1u);
            throw std::runtime_error("ResumeThread failed");
        }
        return {std::move(suspended.process), suspended.pid};
    }

private:
    std::wstring identity_;
    std::wstring windowTitle_;
    std::filesystem::path root_;
    std::filesystem::path appDir_;
    std::filesystem::path metaDir_;
    ScopedHandle job_;
};

[[nodiscard]] std::string MakeIsolatedIni(bool autoUpdate, bool logging = false, std::string_view notify = "none") {
    return "[Hotkeys]\r\nScreenshot=\r\nGif=\r\nPinClipboard=\r\nTogglePins=\r\n"
           "[General]\r\nLanguage=en\r\nNotify=" +
           std::string(notify) + "\r\nLog=" + std::string(logging ? "true" : "false") +
           "\r\nAutoUpdate=" + (autoUpdate ? "true" : "false") + "\r\n";
}

// ============================================================================
// Direct --internal-update-fetch Runner (exact pipe protocol from UpdateRunner)
// ============================================================================

[[nodiscard]] bool WriteExactPipe(HANDLE h, std::span<const std::uint8_t> data) noexcept {
    std::size_t off = 0;
    while (off < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - off, 65536u));
        DWORD written = 0;
        if (!WriteFile(h, data.data() + off, chunk, &written, nullptr) || written == 0u) { return false; }
        off += written;
    }
    return true;
}

[[nodiscard]] bool ReadExactPipe(HANDLE h, std::span<std::uint8_t> out) noexcept {
    std::size_t off = 0;
    while (off < out.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(out.size() - off, 65536u));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + off, chunk, &got, nullptr) || got == 0u) { return false; }
        off += got;
    }
    return true;
}

[[nodiscard]] FetchResultPayload InvokeDirectFetch(const std::filesystem::path& fetchExe,
                                                   const FetchRequestPayload& req,
                                                   const std::map<std::wstring, std::wstring>& envOverrides) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    HANDLE rawToRead = nullptr, rawToWrite = nullptr;
    HANDLE rawFromRead = nullptr, rawFromWrite = nullptr;
    if (!CreatePipe(&rawToRead, &rawToWrite, &sa, 0) || !CreatePipe(&rawFromRead, &rawFromWrite, &sa, 0)) {
        if (rawToRead) { CloseHandle(rawToRead); }
        if (rawToWrite) { CloseHandle(rawToWrite); }
        if (rawFromRead) { CloseHandle(rawFromRead); }
        if (rawFromWrite) { CloseHandle(rawFromWrite); }
        throw std::runtime_error("CreatePipe failed for direct Fetch");
    }
    ScopedHandle toRead(rawToRead);
    ScopedHandle toWrite(rawToWrite);
    ScopedHandle fromRead(rawFromRead);
    ScopedHandle fromWrite(rawFromWrite);

    if (!SetHandleInformation(toRead.Get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
        !SetHandleInformation(fromWrite.Get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
        throw std::runtime_error("SetHandleInformation failed for direct Fetch pipes");
    }

    std::array<HANDLE, 2> childHandles{toRead.Get(), fromWrite.Get()};
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    if (attrSize == 0u) { throw std::runtime_error("InitializeProcThreadAttributeList size failed"); }
    std::vector<std::uint8_t> attrBuf(attrSize);
    auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize)) {
        throw std::runtime_error("InitializeProcThreadAttributeList failed");
    }
    struct AttrGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttrGuard() { DeleteProcThreadAttributeList(list); }
    } attrGuard{attrList};

    if (!UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, childHandles.data(),
                                   childHandles.size() * sizeof(HANDLE), nullptr, nullptr)) {
        throw std::runtime_error("UpdateProcThreadAttribute failed");
    }

    std::wstring cmdLine = QuoteArg(fetchExe.native()) + L" --internal-update-fetch " +
                           QuoteArg(FormatHandleHex(toRead.Get())) + L" " + QuoteArg(FormatHandleHex(fromWrite.Get()));
    auto envBlock = BuildEnvironmentBlock(envOverrides);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrList;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(fetchExe.c_str(), cmdLine.data(), nullptr, nullptr, TRUE,
                        EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, envBlock.data(),
                        fetchExe.parent_path().c_str(), &si.StartupInfo, &pi)) {
        throw std::runtime_error("Spawn direct Fetch failed: " + std::to_string(GetLastError()));
    }
    ScopedHandle hThread(pi.hThread);
    ScopedHandle hProc(pi.hProcess);
    toRead.Reset();
    fromWrite.Reset();

    const auto nonce = MakeTestNonce();
    const auto encodedReq = EncodeFetchRequest(req);
    Require(encodedReq.has_value(), "EncodeFetchRequest failed");

    FetchFrameHeader reqHdr{};
    reqHdr.magic = kFetchFrameMagic;
    reqHdr.version = kFetchFrameVersion;
    reqHdr.type = static_cast<std::uint16_t>(FetchFrameType::Request);
    reqHdr.payloadBytes = static_cast<std::uint32_t>(encodedReq->size());
    reqHdr.sequence = 1u;
    reqHdr.nonce = nonce;
    std::array<std::uint8_t, sizeof(reqHdr)> rawReqHdr{};
    std::memcpy(rawReqHdr.data(), &reqHdr, sizeof(reqHdr));
    Require(WriteExactPipe(toWrite.Get(), rawReqHdr) && WriteExactPipe(toWrite.Get(), *encodedReq),
            "Writing Fetch request frame failed");

    std::array<std::uint8_t, sizeof(FetchFrameHeader)> rawResHdr{};
    Require(ReadExactPipe(fromRead.Get(), rawResHdr), "Reading Fetch result header failed");
    FetchFrameHeader resHdr{};
    std::memcpy(&resHdr, rawResHdr.data(), sizeof(resHdr));
    Require(ValidateFetchFrameHeader(resHdr, FetchFrameType::Result, 2u, &nonce), "Invalid Fetch result header");

    std::vector<std::uint8_t> resPayload(resHdr.payloadBytes);
    if (!resPayload.empty()) { Require(ReadExactPipe(fromRead.Get(), resPayload), "Reading Fetch result body failed"); }
    toWrite.Reset();
    fromRead.Reset();

    Require(WaitForSingleObject(hProc.Get(), 10000u) == WAIT_OBJECT_0, "Direct Fetch child did not exit cleanly");
    DWORD exitCode = 1;
    Require(GetExitCodeProcess(hProc.Get(), &exitCode) && exitCode == 0u,
            "Direct Fetch child exited with non-zero code: " + std::to_string(exitCode));

    const auto decoded = DecodeFetchResult(resPayload);
    Require(decoded.has_value(), "DecodeFetchResult failed");
    return *decoded;
}

// ============================================================================
// Idle CPU & Private Working Set Measurement (matches AppIntegration.cpp)
// ============================================================================

[[nodiscard]] std::uint64_t ProcessCpu100ns(HANDLE process) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) {
        throw std::runtime_error("GetProcessTimes failed");
    }
    const auto toU64 = [](FILETIME ft) noexcept {
        return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32u) | ft.dwLowDateTime;
    };
    return toU64(kernel) + toU64(user);
}

[[nodiscard]] std::uint64_t PrivateWorkingSetBytes(HANDLE process) {
    std::vector<ULONG_PTR> storage(4097u);
    while (!QueryWorkingSet(process, storage.data(), static_cast<DWORD>(storage.size() * sizeof(ULONG_PTR)))) {
        if (GetLastError() != ERROR_BAD_LENGTH || storage.size() >= 1048576u) {
            throw std::runtime_error("QueryWorkingSet failed");
        }
        storage.resize(storage.size() * 2u);
    }
    const auto* info = reinterpret_cast<const PSAPI_WORKING_SET_INFORMATION*>(storage.data());
    if (info->NumberOfEntries >= storage.size()) { throw std::runtime_error("Invalid QueryWorkingSet entry count"); }
    SYSTEM_INFO sys{};
    GetSystemInfo(&sys);
    std::uint64_t privatePages = 0;
    for (ULONG_PTR i = 0; i < info->NumberOfEntries; ++i) {
        if (!info->WorkingSetInfo[i].Shared) { ++privatePages; }
    }
    return privatePages * static_cast<std::uint64_t>(sys.dwPageSize);
}

void AssertNoUpdateSystemDllsLoaded(HANDLE proc) {
    std::vector<HMODULE> mods(256u);
    for (DWORD needed = 0;;) {
        Require(EnumProcessModules(proc, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed) !=
                    FALSE,
                "EnumProcessModules failed");
        const std::size_t count = needed / sizeof(HMODULE);
        const bool fit = count <= mods.size();
        mods.resize(count);
        if (fit) { break; }
    }
    Require(!mods.empty(), "EnumProcessModules returned zero modules");
    for (HMODULE mod : mods) {
        std::array<wchar_t, MAX_PATH> name{};
        if (const DWORD len = GetModuleBaseNameW(proc, mod, name.data(), static_cast<DWORD>(name.size())); len > 0u) {
            const std::wstring lower = LowerWideCopy(std::wstring_view(name.data(), len));
            Require(lower != L"winhttp.dll" && lower != L"bcrypt.dll", "Resident loaded winhttp.dll or bcrypt.dll");
        }
    }
}

// ============================================================================
// 8 Live E2E Scenarios
// ============================================================================

void Scenario1_ZeroBackdoorProductionBinary(const CliPaths& paths) {
    const auto bytes = ReadBinaryFile(paths.product);
    Require(!bytes.empty() && bytes.size() <= 2u * 1024u * 1024u,
            "Production VisPick.exe exceeds 2 MiB budget: " + std::to_string(bytes.size()));
    Require(CountAsciiOccurrences(bytes, "VISPICK_UPDATE_TEST_", false) == 0u,
            "Production VisPick.exe contains ASCII VISPICK_UPDATE_TEST_");
    Require(CountUtf16LeOccurrences(bytes, "VISPICK_UPDATE_TEST_", false) == 0u,
            "Production VisPick.exe contains UTF-16 VISPICK_UPDATE_TEST_");
    Require(CountAsciiOccurrences(bytes, "ws2_32.dll", true) == 0u,
            "Production VisPick.exe references ASCII ws2_32.dll");
    Require(CountUtf16LeOccurrences(bytes, "ws2_32.dll", true) == 0u,
            "Production VisPick.exe references UTF-16 ws2_32.dll");

    if (!paths.x86Product.empty()) {
        const auto x86Bytes = ReadBinaryFile(paths.x86Product);
        Require(!x86Bytes.empty() && x86Bytes.size() <= 2u * 1024u * 1024u, "Production VisPick-x86.exe exceeds 2 MiB");
        Require(CountAsciiOccurrences(x86Bytes, "VISPICK_UPDATE_TEST_", false) == 0u &&
                    CountUtf16LeOccurrences(x86Bytes, "VISPICK_UPDATE_TEST_", false) == 0u,
                "Production VisPick-x86.exe contains VISPICK_UPDATE_TEST_");
        Require(CountAsciiOccurrences(x86Bytes, "ws2_32.dll", true) == 0u &&
                    CountUtf16LeOccurrences(x86Bytes, "ws2_32.dll", true) == 0u,
                "Production VisPick-x86.exe references ws2_32.dll");
    }
}

void Scenario2_InplaceUpgradePreservesCustomFilename(const CliPaths& paths, const std::vector<std::uint8_t>& fix9900,
                                                     const std::string& sha9900) {
    ScenarioScope sc(2);
    LoopbackHttpServer server;
    server.ConfigureRelease({200, true, "\"etag-9900-s2\"", {99, 0, 0}, sha9900, fix9900.size(), fix9900});

    const auto targetExe = sc.AppDir() / L"VisPick_0.9.1.exe";
    const auto iniPath = sc.AppDir() / L"VisPick.ini";
    std::filesystem::copy_file(paths.testApp, targetExe);
    const std::string initialIni = MakeIsolatedIni(true, false);
    WriteTextFile(iniPath, initialIni);

    // Drop decoy DLLs in the same directory to verify child DLL search-order lockdown!
    WriteTextFile(sc.AppDir() / L"winhttp.dll", "DECOY INVALID DLL - MUST NEVER BE LOADED");
    WriteTextFile(sc.AppDir() / L"bcrypt.dll", "DECOY INVALID DLL - MUST NEVER BE LOADED");

    const std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
        {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
        {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
        {L"VISPICK_UPDATE_TEST_IDLE_DELAY_MS", L"200"},
        {L"VISPICK_FIXTURE_MARKER_PATH", sc.MarkerPath().native()},
    };

    auto oldProc = sc.Launch(targetExe, {L"--config", iniPath.native()}, env);

    Require(WaitForSingleObject(oldProc.process.Get(), 20000u) == WAIT_OBJECT_0,
            "P_old did not exit for in-place upgrade");

    std::optional<MarkerData> marker;
    Require(WaitUntil(
                [&]() {
                    marker = TryReadMarker(sc.MarkerPath());
                    return marker.has_value() && marker->cleanupDone;
                },
                20000u),
            "P_new did not complete takeover and post-update cleanup");

    const auto stats = server.GetStats();
    Require(stats.metadataRequests >= 1u && stats.downloadEntryRequests >= 1u && stats.cdnDownloadRequests >= 1u,
            "Expected metadata + 302 entry + CDN download requests");
    Require(std::filesystem::is_regular_file(targetExe), "Custom filename VisPick_0.9.1.exe disappeared");
    Require(FileSha256Hex(targetExe) == sha9900, "VisPick_0.9.1.exe SHA-256 does not match 99.0.0 fixture");
    Require(ReadTextFile(iniPath) == initialIni, "VisPick.ini was modified or corrupted during upgrade");
    Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Leftover update artifacts remain after committed upgrade");

    // Verify P_new answers --reload and --exit over SingleInstance IPC.
    LaunchOptions reloadOpts;
    reloadOpts.command = AppCommand::Reload;
    reloadOpts.configPath = iniPath;
    Require(ForwardCommand(sc.Identity(), reloadOpts) == ForwardResult::Delivered, "P_new did not accept --reload");
    Require(WaitUntil(
                [&]() {
                    marker = TryReadMarker(sc.MarkerPath());
                    return marker.has_value() &&
                           std::find(marker->forwardedCommands.begin(), marker->forwardedCommands.end(),
                                     static_cast<std::uint32_t>(AppCommand::Reload)) != marker->forwardedCommands.end();
                },
                5000u),
            "P_new did not record forwarded --reload");

    ScopedHandle hNew(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, marker->pid));
    Require(hNew.Valid(), "Cannot open P_new process handle");

    LaunchOptions exitOpts;
    exitOpts.command = AppCommand::Exit;
    exitOpts.configPath = iniPath;
    Require(ForwardCommand(sc.Identity(), exitOpts) == ForwardResult::Delivered, "P_new did not accept --exit");
    Require(WaitForSingleObject(hNew.Get(), 10000u) == WAIT_OBJECT_0, "P_new did not exit after --exit");
    DWORD newExitCode = 1;
    Require(GetExitCodeProcess(hNew.Get(), &newExitCode) && newExitCode == 0u,
            "P_new exited with non-zero code: " + std::to_string(newExitCode));
    Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Leftover update artifacts found after P_new exit");
}

void Scenario3_SchemeABlocksWhilePinOpenThenSwitches(const CliPaths& paths, const std::vector<std::uint8_t>& fix9900,
                                                     const std::string& sha9900) {
    ScenarioScope sc(3);
    LoopbackHttpServer server;
    server.ConfigureRelease({200, true, "\"etag-9900-s3\"", {99, 0, 0}, sha9900, fix9900.size(), fix9900});

    const auto targetExe = sc.AppDir() / L"VisPick_0.9.1.exe";
    const auto iniPath = sc.AppDir() / L"VisPick.ini";
    const auto pngPath = sc.MetaDir() / L"pin-sample.png";
    std::filesystem::copy_file(paths.testApp, targetExe);
    const std::string origSha = FileSha256Hex(targetExe);
    WriteTextFile(iniPath, MakeIsolatedIni(true, false));

    Bitmap bmp(32, 32);
    std::fill(bmp.Pixels().begin(), bmp.Pixels().end(), 0xFF3388DDu);
    SaveImage(pngPath, bmp.View(), SaveFormat::Png);
    Require(std::filesystem::is_regular_file(pngPath), "Failed creating pin PNG image");

    const std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
        {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
        {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
        {L"VISPICK_UPDATE_TEST_IDLE_DELAY_MS", L"200"},
        {L"VISPICK_FIXTURE_MARKER_PATH", sc.MarkerPath().native()},
    };

    auto oldProc = sc.Launch(targetExe, {L"--pin-file", pngPath.native(), L"--config", iniPath.native()}, env);

    HWND pinHwnd = nullptr;
    Require(WaitUntil(
                [&]() {
                    pinHwnd = FindWindowForPid(oldProc.pid, L"VisPick.Pin", true);
                    return pinHwnd != nullptr && server.GetStats().cdnDownloadRequests >= 1u &&
                           HasStagedUpdateFile(sc.AppDir());
                },
                20000u),
            "Expected visible VisPick.Pin and staged 99.0.0 file");

    // Hold 800ms while pin is open: P_old MUST stay alive and binary MUST NOT be replaced.
    for (int i = 0; i < 8; ++i) {
        Sleep(100u);
        Require(WaitForSingleObject(oldProc.process.Get(), 0) == WAIT_TIMEOUT,
                "Scheme A violation: P_old exited while pin window was open");
        Require(FileSha256Hex(targetExe) == origSha, "Scheme A violation: executable replaced while pin was open");
        Require(!std::filesystem::exists(sc.MarkerPath()), "Scheme A violation: P_new launched while pin was open");
    }

    // Close the pin window and verify automatic switchover to 99.0.0.
    Require(PostMessageW(pinHwnd, WM_CLOSE, 0, 0) != FALSE, "PostMessageW(WM_CLOSE) to VisPick.Pin failed");
    Require(WaitForSingleObject(oldProc.process.Get(), 20000u) == WAIT_OBJECT_0,
            "P_old did not switch over after closing pin");

    std::optional<MarkerData> marker;
    const bool tookOver = WaitUntil(
        [&]() {
            marker = TryReadMarker(sc.MarkerPath());
            return marker.has_value() && marker->cleanupDone;
        },
        20000u);
    if (!tookOver) {
        DWORD oldExit = STILL_ACTIVE;
        (void)GetExitCodeProcess(oldProc.process.Get(), &oldExit);
        std::string diag = "P_new did not complete takeover after pin closed (oldExit=" + std::to_string(oldExit) +
                           ", markerExists=" + std::to_string(std::filesystem::exists(sc.MarkerPath()) ? 1 : 0) +
                           ", markerParsed=" + std::to_string(marker.has_value() ? 1 : 0) +
                           ", cleanupDone=" + std::to_string(marker.has_value() && marker->cleanupDone ? 1 : 0) +
                           ", shaMatches9900=" + std::to_string(FileSha256Hex(targetExe) == sha9900 ? 1 : 0) +
                           ", artifacts=" + std::to_string(FindUpdateArtifacts(sc.AppDir()).size()) + ")";
        Require(false, diag);
    }
    Require(FileSha256Hex(targetExe) == sha9900, "Binary was not updated to 99.0.0 after pin closed");
    Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Leftover update artifacts after pin-deferred switchover");

    ScopedHandle hNew(OpenProcess(SYNCHRONIZE, FALSE, marker->pid));
    LaunchOptions exitOpts;
    exitOpts.command = AppCommand::Exit;
    exitOpts.configPath = iniPath;
    Require(ForwardCommand(sc.Identity(), exitOpts) == ForwardResult::Delivered, "Failed exiting P_new in Scenario 3");
    if (hNew.Valid()) { Require(WaitForSingleObject(hNew.Get(), 10000u) == WAIT_OBJECT_0, "P_new did not exit"); }

    // Manual replacement while WaitingIdle (pin open): closing pin must refuse to overwrite manual binary.
    {
        ScenarioScope scManual(31);
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {99, 0, 0}, sha9900, fix9900.size(), fix9900});
        const auto manualTarget = scManual.AppDir() / L"VisPick_0.9.1.exe";
        const auto renamedRunning = scManual.AppDir() / L"VisPick_0.9.1.old.exe";
        const auto manualIni = scManual.AppDir() / L"VisPick.ini";
        const auto manualLog = scManual.AppDir() / L"VisPick.log";
        std::filesystem::copy_file(paths.testApp, manualTarget);
        WriteTextFile(manualIni, MakeIsolatedIni(true, true));
        const std::map<std::wstring, std::wstring> manualEnv{
            {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
            {L"VISPICK_UPDATE_TEST_IDENTITY", scManual.Identity()},
            {L"VISPICK_UPDATE_TEST_STATE_PATH", scManual.StatePath().native()},
            {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
            {L"VISPICK_UPDATE_TEST_IDLE_DELAY_MS", L"200"},
            {L"VISPICK_FIXTURE_MARKER_PATH", scManual.MarkerPath().native()},
        };
        auto proc2 = scManual.Launch(manualTarget, {L"--pin-file", pngPath.native(), L"--config", manualIni.native()},
                                     manualEnv);
        HWND pin2 = nullptr;
        Require(WaitUntil(
                    [&]() {
                        pin2 = FindWindowForPid(proc2.pid, L"VisPick.Pin", true);
                        return pin2 != nullptr && server.GetStats().cdnDownloadRequests >= 1u &&
                               HasStagedUpdateFile(scManual.AppDir());
                    },
                    20000u),
                "Expected visible VisPick.Pin and staged 99.0.0 file in manual-replace check");
        Require(MoveFileExW(manualTarget.c_str(), renamedRunning.c_str(), 0) != FALSE,
                "Failed renaming running executable during WaitingIdle");
        std::filesystem::copy_file(paths.fixture9901, manualTarget);
        const std::string manualSha = FileSha256Hex(manualTarget);
        Require(PostMessageW(pin2, WM_CLOSE, 0, 0) != FALSE, "PostMessageW(WM_CLOSE) failed in manual-replace check");
        Require(WaitUntil(
                    [&]() {
                        try {
                            return std::filesystem::exists(manualLog) &&
                                   ReadTextFile(manualLog).find("Executable changed on disk since startup") !=
                                       std::string::npos &&
                                   FindUpdateArtifacts(scManual.AppDir()).empty();
                        } catch (...) { return false; }
                    },
                    15000u),
                "Resident did not refuse handoff or clean staged file after manual exe replacement");
        Require(WaitForSingleObject(proc2.process.Get(), 0) == WAIT_TIMEOUT &&
                    FileSha256Hex(manualTarget) == manualSha && !std::filesystem::exists(scManual.MarkerPath()),
                "Manually placed binary was overwritten or P_old/P_new misbehaved after manual replacement");
        LaunchOptions exit2;
        exit2.command = AppCommand::Exit;
        exit2.configPath = manualIni;
        Require(ForwardCommand(scManual.Identity(), exit2, 10000u) == ForwardResult::Delivered &&
                    WaitForSingleObject(proc2.process.Get(), 10000u) == WAIT_OBJECT_0,
                "Failed cleanly exiting Resident after manual-replace refusal");
    }

    // Runtime config reload failure while WaitingIdle (pin open) must fail-closed and discard staged update.
    {
        ScenarioScope scReload(32);
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {99, 0, 0}, sha9900, fix9900.size(), fix9900});
        const auto rfTarget = scReload.AppDir() / L"VisPick_0.9.1.exe", rfIni = scReload.AppDir() / L"VisPick.ini",
                   rfLog = scReload.AppDir() / L"VisPick.log";
        std::filesystem::copy_file(paths.testApp, rfTarget);
        const std::string rfOrigSha = FileSha256Hex(rfTarget), disabledIni = MakeIsolatedIni(false, true);
        WriteTextFile(rfIni, MakeIsolatedIni(true, true));
        const std::map<std::wstring, std::wstring> rfEnv{
            {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
            {L"VISPICK_UPDATE_TEST_IDENTITY", scReload.Identity()},
            {L"VISPICK_UPDATE_TEST_STATE_PATH", scReload.StatePath().native()},
            {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
            {L"VISPICK_UPDATE_TEST_IDLE_DELAY_MS", L"200"},
            {L"VISPICK_FIXTURE_MARKER_PATH", scReload.MarkerPath().native()}};
        auto proc3 = scReload.Launch(rfTarget, {L"--pin-file", pngPath.native(), L"--config", rfIni.native()}, rfEnv);
        HWND pin3 = nullptr;
        Require(WaitUntil(
                    [&]() {
                        pin3 = FindWindowForPid(proc3.pid, L"VisPick.Pin", true);
                        return pin3 != nullptr && server.GetStats().cdnDownloadRequests >= 1u &&
                               HasStagedUpdateFile(scReload.AppDir());
                    },
                    20000u),
                "Expected VisPick.Pin and staged 99.0.0 in reload-fail check");
        ScopedHandle iniLock(CreateFileW(rfIni.c_str(), GENERIC_READ | GENERIC_WRITE,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL, nullptr));
        OVERLAPPED ov{};
        DWORD written = 0;
        Require(iniLock.Valid() &&
                    LockFileEx(iniLock.Get(), LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ov) != FALSE &&
                    WriteFile(iniLock.Get(), disabledIni.data(), static_cast<DWORD>(disabledIni.size()), &written,
                              nullptr) != FALSE &&
                    written == disabledIni.size() && SetEndOfFile(iniLock.Get()) != FALSE &&
                    FlushFileBuffers(iniLock.Get()) != FALSE,
                "Failed locking/editing VisPick.ini in reload-fail check");
        Require(WaitUntil(
                    [&]() {
                        try {
                            return std::filesystem::exists(rfLog) &&
                                   ReadTextFile(rfLog).find("config_reload accepted=0") != std::string::npos &&
                                   FindUpdateArtifacts(scReload.AppDir()).empty();
                        } catch (...) { return false; }
                    },
                    10000u),
                "Reload failure did not fail-closed and discard staged update while locked");
        Require(UnlockFileEx(iniLock.Get(), 0, MAXDWORD, MAXDWORD, &ov) != FALSE, "UnlockFileEx failed");
        iniLock.Reset();
        Require(PostMessageW(pin3, WM_CLOSE, 0, 0) != FALSE, "PostMessageW(WM_CLOSE) failed in reload-fail check");
        Sleep(500u);
        Require(WaitForSingleObject(proc3.process.Get(), 0) == WAIT_TIMEOUT && FileSha256Hex(rfTarget) == rfOrigSha &&
                    !std::filesystem::exists(scReload.MarkerPath()),
                "Resident applied staged update after reload failure");
        LaunchOptions exit3;
        exit3.command = AppCommand::Exit;
        exit3.configPath = rfIni;
        Require(ForwardCommand(scReload.Identity(), exit3, 10000u) == ForwardResult::Delivered &&
                    WaitForSingleObject(proc3.process.Get(), 10000u) == WAIT_OBJECT_0,
                "Failed exiting Resident in reload-fail check");
    }
}

void Scenario4_ConcurrentIpcAndConfigConflictDuringHandoff(const CliPaths& paths,
                                                           const std::vector<std::uint8_t>& fix9900,
                                                           const std::string& sha9900) {
    ScenarioScope sc(4);
    LoopbackHttpServer server;
    server.ConfigureRelease({200, true, "\"etag-9900-s4\"", {99, 0, 0}, sha9900, fix9900.size(), fix9900});

    const auto targetExe = sc.AppDir() / L"VisPick_0.9.1.exe";
    const auto iniPath = sc.AppDir() / L"VisPick.ini";
    const auto logPath = sc.AppDir() / L"VisPick.log";
    const auto otherIni = sc.MetaDir() / L"mismatched-other.ini";
    std::filesystem::copy_file(paths.testApp, targetExe);
    WriteTextFile(iniPath, MakeIsolatedIni(true, true));

    const std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
        {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
        {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
        {L"VISPICK_UPDATE_TEST_IDLE_DELAY_MS", L"80"},
        {L"VISPICK_FIXTURE_MARKER_PATH", sc.MarkerPath().native()},
    };

    auto oldProc = sc.Launch(targetExe, {L"--config", iniPath.native()}, env);

    Require(WaitUntil(
                [&]() {
                    return FindMainWindowPid(sc.WindowTitle()).has_value() &&
                           server.GetStats().cdnDownloadRequests >= 1u;
                },
                20000u),
            "P_old did not reach download stage in Scenario 4");

    LaunchOptions matchingReload;
    matchingReload.command = AppCommand::Reload;
    matchingReload.configPath = iniPath;

    LaunchOptions conflictReload;
    conflictReload.command = AppCommand::Reload;
    conflictReload.configPath = otherIni;

    std::size_t deliveredCount = 0;
    std::size_t failedCount = 0;
    std::size_t conflictCount = 0;
    bool testedConflict = false;
    int postTakeoverCommands = 0;
    std::optional<MarkerData> marker;

    const auto deadline = Clock::now() + std::chrono::seconds(20);
    while (Clock::now() < deadline) {
        const auto res = ForwardCommand(sc.Identity(), matchingReload, 15000u);
        if (res == ForwardResult::Delivered) {
            ++deliveredCount;
        } else {
            ++failedCount;
            break;
        }

        if (!testedConflict && (deliveredCount % 4u == 0u)) {
            const auto conflictRes = ForwardCommand(sc.Identity(), conflictReload, 15000u);
            Require(conflictRes == ForwardResult::ConfigConflict,
                    "Expected ConfigConflict for mismatched --config during handoff");
            ++conflictCount;
            testedConflict = true;
        }

        marker = TryReadMarker(sc.MarkerPath());
        if (marker.has_value() && marker->cleanupDone) {
            ++postTakeoverCommands;
            if (postTakeoverCommands >= 5) { break; }
        }
        Sleep(15u);
    }

    Require(failedCount == 0u, "One or more matching --reload commands failed delivery across handoff");
    Require(deliveredCount >= 5u, "Too few matching --reload commands delivered");
    Require(marker.has_value() && marker->cleanupDone, "P_new did not take over cleanly during concurrent IPC");
    Require(FileSha256Hex(targetExe) == sha9900, "Target exe not updated to 99.0.0 in Scenario 4");

    // Also confirm mismatched config is rejected by P_new directly after takeover.
    Require(ForwardCommand(sc.Identity(), conflictReload, 5000u) == ForwardResult::ConfigConflict,
            "P_new did not return ConfigConflict for mismatched config");
    ++conflictCount;
    Require(conflictCount >= 2u, "ConfigConflict was not verified");

    Require(WaitForSingleObject(oldProc.process.Get(), 5000u) == WAIT_OBJECT_0, "P_old still running after handoff");
    Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Leftover update artifacts in Scenario 4");

    ScopedHandle hNew(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, marker->pid));
    Require(hNew.Valid(), "Cannot open P_new process in Scenario 4");

    LaunchOptions exitOpts;
    exitOpts.command = AppCommand::Exit;
    exitOpts.configPath = iniPath;
    Require(ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered,
            "Failed delivering --exit to P_new in Scenario 4");
    Require(WaitForSingleObject(hNew.Get(), 10000u) == WAIT_OBJECT_0, "P_new did not exit in Scenario 4");
    DWORD newExit = 1;
    Require(GetExitCodeProcess(hNew.Get(), &newExit) && newExit == 0u, "P_new non-zero exit in Scenario 4");

    // Verify EVERY delivered --reload command was actually executed (never silently dropped!).
    const auto finalMarker = TryReadMarker(sc.MarkerPath());
    Require(finalMarker.has_value(), "Final fixture-marker.txt unreadable in Scenario 4");
    const std::string logText = std::filesystem::exists(logPath) ? ReadTextFile(logPath) : std::string{};
    const std::size_t oldCommandReloads = CountSubstring(logText, "command=reload");
    const std::size_t oldConfigReloads = CountSubstring(logText, "config_reload");
    const auto reloadCode = static_cast<std::uint32_t>(AppCommand::Reload);
    const std::size_t takeoverReloads = static_cast<std::size_t>(
        std::count(finalMarker->takeoverCommands.begin(), finalMarker->takeoverCommands.end(), reloadCode));
    const std::size_t forwardedReloads = static_cast<std::size_t>(
        std::count(finalMarker->forwardedCommands.begin(), finalMarker->forwardedCommands.end(), reloadCode));
    const std::size_t totalExecutedCommands = oldCommandReloads + takeoverReloads + forwardedReloads;
    const std::size_t totalConfigAndNew = oldConfigReloads + takeoverReloads + forwardedReloads;
    Require(totalExecutedCommands >= deliveredCount && totalConfigAndNew >= deliveredCount,
            "Delivered --reload commands were lost across handoff (delivered=" + std::to_string(deliveredCount) +
                ", oldCmdReloads=" + std::to_string(oldCommandReloads) + ", oldConfigReloads=" +
                std::to_string(oldConfigReloads) + ", takeoverReloads=" + std::to_string(takeoverReloads) +
                ", forwardedReloads=" + std::to_string(forwardedReloads) + ")");
}

void RunRollbackSubcase(const CliPaths& paths, const std::vector<std::uint8_t>& fix9901, const std::string& sha9901,
                        int scenarioIndex, const std::wstring& fixtureMode, const std::wstring& readyTimeoutMs) {
    ScenarioScope sc(scenarioIndex);
    LoopbackHttpServer server;
    server.ConfigureRelease({200,
                             true,
                             "\"etag-9901-" + std::to_string(scenarioIndex) + "\"",
                             {99, 0, 1},
                             sha9901,
                             fix9901.size(),
                             fix9901});

    const auto targetExe = sc.AppDir() / L"VisPick_0.9.1.exe";
    const auto iniPath = sc.AppDir() / L"VisPick.ini";
    std::filesystem::copy_file(paths.testApp, targetExe);
    const std::string origSha = FileSha256Hex(targetExe);
    WriteTextFile(iniPath, MakeIsolatedIni(true, false));

    std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
        {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
        {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
        {L"VISPICK_UPDATE_TEST_INTERVAL_SEC", L"2"},
        {L"VISPICK_UPDATE_TEST_IDLE_DELAY_MS", L"200"},
        {L"VISPICK_FIXTURE_MODE", fixtureMode},
    };
    if (!readyTimeoutMs.empty()) { env[L"VISPICK_UPDATE_TEST_READY_TIMEOUT_MS"] = readyTimeoutMs; }

    auto oldProc = sc.Launch(targetExe, {L"--config", iniPath.native()}, env);
    Require(WaitForSingleObject(oldProc.process.Get(), 20000u) == WAIT_OBJECT_0,
            "P_old did not exit to start Apply in rollback subcase");

    // Wait for Apply rollback -> blocklist persisted + recovered 0.9.1 silently relaunched.
    std::optional<UpdateStateData> blockedState;
    std::optional<DWORD> recoveredPid;
    Require(WaitUntil(
                [&]() {
                    std::error_code ec;
                    if (!std::filesystem::is_regular_file(sc.StatePath(), ec)) { return false; }
                    try {
                        blockedState = ParseUpdateState(ReadTextFile(sc.StatePath()));
                    } catch (...) { return false; }
                    if (!blockedState.has_value() || blockedState->blockedVersion != "99.0.1") { return false; }
                    recoveredPid = FindMainWindowPid(sc.WindowTitle());
                    return recoveredPid.has_value() && *recoveredPid != oldProc.pid;
                },
                25000u),
            "Rollback did not record blocked_version=99.0.1 and relaunch recovered 0.9.1");

    Require(blockedState->blockedSha256 == sha9901, "blocked_sha256 does not match failed 99.0.1 binary");
    Require(FileSha256Hex(targetExe) == origSha, "VisPick_0.9.1.exe was not rolled back to exact original 0.9.1");
    Require(WaitUntil([&]() { return FindUpdateArtifacts(sc.AppDir()).empty(); }, 10000u),
            "Leftover update artifacts (.vispick-apply-*.exe/.txn/.bak/.staged) remain after rollback");

    // Wait for recovered 0.9.1 to perform a subsequent check cycle and verify anti-loop (no re-download!).
    Require(WaitUntil([&]() { return server.GetStats().metadataRequests >= 2u; }, 12000u),
            "Recovered 0.9.1 did not run subsequent update check cycle");
    Sleep(300u);
    const auto stats = server.GetStats();
    Require(stats.downloadEntryRequests == 1u && stats.cdnDownloadRequests == 1u,
            "Anti-loop violated: blocked version 99.0.1 was re-downloaded");

    // Cleanly exit recovered 0.9.1.
    ScopedHandle hRecovered(OpenProcess(SYNCHRONIZE, FALSE, *recoveredPid));
    LaunchOptions exitOpts;
    exitOpts.command = AppCommand::Exit;
    exitOpts.configPath = iniPath;
    Require(ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered,
            "Recovered 0.9.1 did not accept --exit");
    if (hRecovered.Valid()) {
        Require(WaitForSingleObject(hRecovered.Get(), 10000u) == WAIT_OBJECT_0, "Recovered 0.9.1 did not exit");
    }
    Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Leftover update artifacts remain after recovered 0.9.1 exit");
}

void RunRollbackHangAfterReadyWithIpcSubcase(const CliPaths& paths, const std::vector<std::uint8_t>& fix9901,
                                             const std::string& sha9901) {
    ScenarioScope sc(53);
    LoopbackHttpServer server;
    server.ConfigureRelease({200, true, "\"etag-9901-53\"", {99, 0, 1}, sha9901, fix9901.size(), fix9901});

    const auto targetExe = sc.AppDir() / L"VisPick_0.9.1.exe";
    const auto iniPath = sc.AppDir() / L"VisPick.ini";
    const auto logPath = sc.AppDir() / L"VisPick.log";
    std::filesystem::copy_file(paths.testApp, targetExe);
    const std::string origSha = FileSha256Hex(targetExe);
    WriteTextFile(iniPath, MakeIsolatedIni(true, true, "all") + "UnknownInvalidOption=123\r\n");

    const std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
        {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
        {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
        {L"VISPICK_UPDATE_TEST_INTERVAL_SEC", L"2"},
        {L"VISPICK_UPDATE_TEST_IDLE_DELAY_MS", L"200"},
        {L"VISPICK_FIXTURE_MODE", L"hang_after_ready"},
    };

    auto oldProc = sc.Launch(targetExe, {L"--config", iniPath.native()}, env);
    Require(WaitForSingleObject(oldProc.process.Get(), 20000u) == WAIT_OBJECT_0,
            "P_old did not exit to start Apply in hang_after_ready rollback subcase");

    // Capture VisPick.log offset immediately after P_old exits (before recovered 0.9.1 exists).
    Require(std::filesystem::is_regular_file(logPath), "Expected VisPick.log from P_old in hang_after_ready subcase");
    const std::size_t logLenAfterOldExit = ReadTextFile(logPath).size();
    Require(logLenAfterOldExit > 0u, "VisPick.log was unexpectedly empty after P_old exit");

    struct ThreadJoiner {
        std::thread& t;
        ~ThreadJoiner() {
            if (t.joinable()) { t.join(); }
        }
    };

    // Send two --reload commands during handoff / hang_after_ready rollback window, and also spawn
    // a real secondary process from targetExe during the post-READY hang window so targetExe stays
    // mapped across the old 3s retry window before releasing (testing extended >5s rollback retry).
    LaunchOptions reloadOpts;
    reloadOpts.command = AppCommand::Reload;
    reloadOpts.configPath = iniPath;
    std::atomic<ForwardResult> firstReloadRes{ForwardResult::Unavailable};
    std::thread firstReloadThread(
        [&]() { firstReloadRes.store(ForwardCommand(sc.Identity(), reloadOpts, 5000u), std::memory_order_release); });
    ThreadJoiner joinFirst{firstReloadThread};

    Require(WaitUntil(
                [&]() {
                    if (FindMainWindowPid(sc.WindowTitle()).has_value()) { return false; }
                    std::error_code ec;
                    if (std::filesystem::file_size(targetExe, ec) != fix9901.size() || ec) { return false; }
                    try {
                        return FileSha256Hex(targetExe) == sha9901;
                    } catch (...) { return false; }
                },
                15000u, 10u),
            "Did not observe post-READY hang window with targetExe replaced by 99.0.1");

    const auto secondaryStart = Clock::now();
    std::atomic<bool> stopBackupLock{false};
    std::atomic<bool> backupLocked{false};
    std::atomic<bool> backupLockReleased{false};
    std::thread backupLockThread([&]() {
        std::filesystem::path bakPath;
        const auto findDeadline = Clock::now() + std::chrono::seconds(5);
        while (!stopBackupLock.load(std::memory_order_acquire) && Clock::now() < findDeadline && bakPath.empty()) {
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(sc.AppDir(), ec)) {
                const std::wstring lower = LowerWideCopy(entry.path().filename().native());
                if (lower.starts_with(L".vispick-bak-") && lower.ends_with(L".tmp")) {
                    bakPath = entry.path();
                    break;
                }
            }
            if (bakPath.empty()) { Sleep(10u); }
        }
        if (bakPath.empty()) { return; }
        ScopedHandle hBak(CreateFileW(bakPath.c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!hBak.Valid()) { return; }
        backupLocked.store(true, std::memory_order_release);
        const auto resumeDeadline = Clock::now() + std::chrono::seconds(5);
        while (!stopBackupLock.load(std::memory_order_acquire) && Clock::now() < resumeDeadline &&
               !FindMainWindowPid(sc.WindowTitle()).has_value()) {
            Sleep(10u);
        }
        const auto holdUntil = Clock::now() + std::chrono::milliseconds(3000);
        while (!stopBackupLock.load(std::memory_order_acquire) && Clock::now() < holdUntil) { Sleep(25u); }
        hBak.Reset();
        backupLockReleased.store(true, std::memory_order_release);
    });
    struct BackupLockGuard {
        std::atomic<bool>& stop;
        std::thread& t;
        ~BackupLockGuard() {
            stop.store(true, std::memory_order_release);
            if (t.joinable()) { t.join(); }
        }
    } joinBackupLock{stopBackupLock, backupLockThread};
    Require(WaitUntil([&]() { return backupLocked.load(std::memory_order_acquire); }, 5000u, 10u),
            "Failed acquiring 3.0s FILE_SHARE_DELETE lock on .vispick-bak-*.tmp before rollback");

    auto mappedSecondary = sc.LaunchSuspended(targetExe, {L"--reload", L"--config", iniPath.native()}, env);

    std::atomic<ForwardResult> secondReloadRes{ForwardResult::Unavailable};
    std::thread secondReloadThread(
        [&]() { secondReloadRes.store(ForwardCommand(sc.Identity(), reloadOpts, 5000u), std::memory_order_release); });
    ThreadJoiner joinSecond{secondReloadThread};

    // Wait for rollback blocklist, immediate NTFS rename-displacement restore, and recovered 0.9.1
    // WHILE mappedSecondary is still alive for 4+ seconds holding the displaced 99.0.1 image!
    std::optional<UpdateStateData> blockedState;
    std::optional<DWORD> recoveredPid;
    Require(WaitUntil(
                [&]() {
                    if (!backupLockReleased.load(std::memory_order_acquire)) { return false; }
                    if (WaitForSingleObject(mappedSecondary.process.Get(), 0) != WAIT_TIMEOUT) { return false; }
                    std::error_code ec;
                    if (!std::filesystem::is_regular_file(sc.StatePath(), ec)) { return false; }
                    try {
                        blockedState = ParseUpdateState(ReadTextFile(sc.StatePath()));
                        if (!blockedState.has_value() || blockedState->blockedVersion != "99.0.1" ||
                            FileSha256Hex(targetExe) != origSha) {
                            return false;
                        }
                    } catch (...) { return false; }
                    recoveredPid = FindMainWindowPid(sc.WindowTitle());
                    return recoveredPid.has_value() && *recoveredPid != oldProc.pid;
                },
                15000u),
            "hang_after_ready rollback did not restore targetExe after 3s backup lock while secondary mapped it");

    while (Clock::now() < secondaryStart + std::chrono::milliseconds(4000)) { Sleep(100u); }
    Require(WaitForSingleObject(mappedSecondary.process.Get(), 0) == WAIT_TIMEOUT &&
                FileSha256Hex(targetExe) == origSha && HasStagedUpdateFile(sc.AppDir()) &&
                std::filesystem::is_regular_file(sc.AppDir() / TxnFilenameForExecutable(targetExe.filename().native())),
            "Expected mappedSecondary alive 4.0s with targetExe restored and displaced stagedPath+.txn tracked");
    Require(ResumeThread(mappedSecondary.thread.Get()) != static_cast<DWORD>(-1),
            "Failed resuming mapped secondary process");
    Require(WaitForSingleObject(mappedSecondary.process.Get(), 5000u) == WAIT_OBJECT_0,
            "Mapped secondary process did not exit after resume");

    firstReloadThread.join();
    secondReloadThread.join();
    Require(firstReloadRes.load(std::memory_order_acquire) == ForwardResult::Delivered,
            "First --reload failed during hang_after_ready handoff/rollback");
    Require(secondReloadRes.load(std::memory_order_acquire) == ForwardResult::Delivered,
            "Second --reload failed during hang_after_ready rollback window");
    Require(WaitUntil([&]() { return FindUpdateArtifacts(sc.AppDir()).empty(); }, 10000u),
            "Displaced stagedPath and .txn were not cleaned after mapped secondary exited");

    Require(blockedState->blockedSha256 == sha9901, "blocked_sha256 mismatch in hang_after_ready subcase");
    Require(FileSha256Hex(targetExe) == origSha, "Target binary not rolled back to 0.9.1 in hang_after_ready subcase");

    // Verify recovered 0.9.1 executed BOTH queued/forwarded --reload commands, logged the invalid
    // config line during silent startup init WITHOUT triggering init-phase Report()/balloon, and
    // restored normal Report() behavior after startup init completed.
    std::string logAfterRollback;
    Require(WaitUntil(
                [&]() {
                    if (!std::filesystem::exists(logPath)) { return false; }
                    const std::string full = ReadTextFile(logPath);
                    if (full.size() <= logLenAfterOldExit) { return false; }
                    logAfterRollback = full.substr(logLenAfterOldExit);
                    return CountSubstring(logAfterRollback, "ready config=") >= 1u &&
                           CountSubstring(logAfterRollback, "command=reload") >= 2u &&
                           CountSubstring(logAfterRollback, "config_reload") >= 3u;
                },
                10000u),
            "Recovered 0.9.1 did not execute queued/forwarded --reload commands after hang_after_ready rollback");

    const std::size_t readyPos = logAfterRollback.find("ready config=");
    Require(readyPos != std::string::npos, "Missing ready marker in recovered 0.9.1 log");
    const std::string_view initLog(logAfterRollback.data(), readyPos);
    const std::string_view postReadyLog(logAfterRollback.data() + readyPos, logAfterRollback.size() - readyPos);
    Require(CountSubstring(initLog, "Configuration line ") >= 1u,
            "Recovered 0.9.1 did not log invalid config line during silent startup init");
    Require(CountSubstring(initLog, "Invalid values retain") == 0u,
            "Recovered 0.9.1 unexpectedly called Report() during silent startup init");
    Require(CountSubstring(postReadyLog, "Invalid values retain") >= 1u,
            "Recovered 0.9.1 did not restore normal post-startup Report() handling");
    Require(CountSubstring(logAfterRollback, "started.") == 0u &&
                CountSubstring(logAfterRollback, "Right-click its system tray icon") == 0u,
            "Recovered 0.9.1 unexpectedly triggered startup notification/balloon after rollback");

    // Verify anti-loop on subsequent scheduled check.
    Require(WaitUntil([&]() { return server.GetStats().metadataRequests >= 2u; }, 12000u),
            "Recovered 0.9.1 did not run subsequent update check in hang_after_ready subcase");
    Sleep(300u);
    const auto stats = server.GetStats();
    Require(stats.downloadEntryRequests == 1u && stats.cdnDownloadRequests == 1u,
            "Anti-loop violated in hang_after_ready subcase");

    recoveredPid = FindMainWindowPid(sc.WindowTitle());
    ScopedHandle hRecovered(
        recoveredPid ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, *recoveredPid)
                     : nullptr);
    Require(hRecovered.Valid(), "Cannot open recovered 0.9.1 process in hang_after_ready subcase");
    AssertNoUpdateSystemDllsLoaded(hRecovered.Get());
    LaunchOptions exitOpts;
    exitOpts.command = AppCommand::Exit;
    exitOpts.configPath = iniPath;
    Require(ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered,
            "Recovered 0.9.1 did not accept --exit in hang_after_ready subcase");
    if (hRecovered.Valid()) {
        Require(WaitForSingleObject(hRecovered.Get(), 10000u) == WAIT_OBJECT_0,
                "Recovered 0.9.1 did not exit in hang_after_ready subcase");
    }
    Require(FindUpdateArtifacts(sc.AppDir()).empty(),
            "Leftover update artifacts remain after hang_after_ready rollback exit");
}

void Scenario5_RollbackOnCrashAndHangWithAntiLoop(const CliPaths& paths, const std::vector<std::uint8_t>& fix9901,
                                                  const std::string& sha9901) {
    RunRollbackSubcase(paths, fix9901, sha9901, 51, L"crash_before_ready", L"");
    RunRollbackSubcase(paths, fix9901, sha9901, 52, L"hang_before_ready", L"1500");
    RunRollbackHangAfterReadyWithIpcSubcase(paths, fix9901, sha9901);
}

void Scenario6_SecurityRejectionsFailClosed(const CliPaths& paths, const std::vector<std::uint8_t>& fix9900,
                                            const std::string& sha9900) {
    ScenarioScope sc(6);
    LoopbackHttpServer server;
    const auto targetExe = sc.AppDir() / L"VisPick_0.9.1.exe";
    std::filesystem::copy_file(paths.testApp, targetExe);

    const std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
    };

    auto makeReq = [&](const std::wstring& stateName) {
        FetchRequestPayload req;
        req.currentVersion = {0, 9, 1};
        req.executablePath = targetExe.native();
        req.stateFilePath = (sc.MetaDir() / stateName).native();
        req.downloadAllowed = true;
        req.manualTrigger = true;
        return req;
    };

    // 6a) SHA-256 tampered download -> HashMismatch, 0 staged files.
    {
        auto tampered = fix9900;
        Require(tampered.size() > 128u, "Fixture 9900 unexpectedly small");
        tampered[tampered.size() / 2u] ^= 0x5Au;
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {99, 0, 0}, sha9900, tampered.size(), tampered});
        const auto res = InvokeDirectFetch(paths.testApp, makeReq(L"state-tamper.ini"), env);
        Require(res.status == FetchStatus::HashMismatch, "Expected HashMismatch for tampered payload");
        Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Staged file left behind after HashMismatch");
    }

    // 6b) x86 PE download with matching SHA-256 and size -> PeVerifyFailed, 0 staged files.
    {
        std::vector<std::uint8_t> x86Payload;
        if (!paths.x86Product.empty()) {
            x86Payload = ReadBinaryFile(paths.x86Product);
        } else {
            // Fallback minimal x86 MZ/PE header if --x86-product wasn't passed on CLI.
            x86Payload.assign(512u, 0u);
            x86Payload[0] = 'M';
            x86Payload[1] = 'Z';
            x86Payload[0x3Cu] = 0x80u;
            x86Payload[0x80u] = 'P';
            x86Payload[0x81u] = 'E';
            x86Payload[0x84u] = 0x4Cu;
            x86Payload[0x85u] = 0x01u;
        }
        const std::string x86Sha = ToLowerHex(ComputeSha256(x86Payload));
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {99, 0, 0}, x86Sha, x86Payload.size(), x86Payload});
        const auto res = InvokeDirectFetch(paths.testApp, makeReq(L"state-x86.ini"), env);
        Require(res.status == FetchStatus::PeVerifyFailed, "Expected PeVerifyFailed for x86 PE");
        Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Staged file left behind after PeVerifyFailed");
    }

    // 6c) Downgrade (0.9.0 < 0.9.1) -> UpToDate, 0 download requests.
    {
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {0, 9, 0}, sha9900, fix9900.size(), fix9900});
        const auto res = InvokeDirectFetch(paths.testApp, makeReq(L"state-downgrade.ini"), env);
        const auto stats = server.GetStats();
        Require(res.status == FetchStatus::UpToDate, "Expected UpToDate for downgrade 0.9.0");
        Require(stats.metadataRequests == 1u && stats.downloadEntryRequests == 0u && stats.cdnDownloadRequests == 0u,
                "Downgrade triggered unexpected download request");
        Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Unexpected staged artifact on downgrade");
    }

    // 6d) Read-only target executable -> TargetNotWritable, 0 download requests, clean restore.
    {
        ReadOnlyAttrGuard roGuard(targetExe);
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {99, 0, 0}, sha9900, fix9900.size(), fix9900});
        const auto res = InvokeDirectFetch(paths.testApp, makeReq(L"state-readonly.ini"), env);
        const auto stats = server.GetStats();
        roGuard.Restore();
        Require(res.status == FetchStatus::TargetNotWritable, "Expected TargetNotWritable for read-only target");
        Require(stats.downloadEntryRequests == 0u && stats.cdnDownloadRequests == 0u,
                "Read-only target should fail before downloading payload");
        Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Unexpected staged artifact on TargetNotWritable");
    }

    // 6e) Unwritable update-state.ini (read-only state file & blocked state parent) while exe dir IS writable
    //     -> TargetNotWritable, 0 download requests, 0 staged files, RAII attribute restore.
    {
        const auto roStatePath = sc.MetaDir() / L"state-readonly-file.ini";
        WriteTextFile(roStatePath, "[UpdateState]\nfail_count=0\n");
        ReadOnlyAttrGuard roStateGuard(roStatePath);
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {99, 0, 0}, sha9900, fix9900.size(), fix9900});
        const auto res = InvokeDirectFetch(paths.testApp, makeReq(L"state-readonly-file.ini"), env);
        const auto stats = server.GetStats();
        roStateGuard.Restore();
        Require(res.status == FetchStatus::TargetNotWritable,
                "Expected TargetNotWritable for read-only update-state.ini");
        Require(stats.metadataRequests == 1u && stats.downloadEntryRequests == 0u && stats.cdnDownloadRequests == 0u,
                "Read-only update-state.ini must fail closed before downloading payload");
        Require(FindUpdateArtifacts(sc.AppDir()).empty(),
                "Unexpected staged artifact when update-state.ini is read-only");
    }
    {
        const auto blockingParent = sc.MetaDir() / L"state-parent-is-file.txt";
        WriteTextFile(blockingParent, "blocking-file");
        FetchRequestPayload req = makeReq(L"ignored.ini");
        req.stateFilePath = (blockingParent / L"update-state.ini").native();
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {99, 0, 0}, sha9900, fix9900.size(), fix9900});
        const auto res = InvokeDirectFetch(paths.testApp, req, env);
        const auto stats = server.GetStats();
        Require(res.status == FetchStatus::TargetNotWritable,
                "Expected TargetNotWritable when update-state.ini parent is unwritable");
        Require(stats.metadataRequests == 1u && stats.downloadEntryRequests == 0u && stats.cdnDownloadRequests == 0u,
                "Unwritable state parent must fail closed before downloading payload");
        Require(FindUpdateArtifacts(sc.AppDir()).empty(),
                "Unexpected staged artifact when update-state.ini parent is unwritable");
    }

    // 6f) Temporarily unreadable update-state.ini (FILE_SHARE_DELETE only) -> fail-closed, preserve blocked_version.
    {
        const auto lockedStatePath = sc.MetaDir() / L"state-locked.ini";
        WriteTextFile(lockedStatePath, "[UpdateState]\nblocked_version=99.0.1\n");
        ScopedHandle stateLock(CreateFileW(lockedStatePath.c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr,
                                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        Require(stateLock.Valid(), "Failed acquiring FILE_SHARE_DELETE lock on update-state.ini");
        server.ResetCounters();
        server.ConfigureRelease({200, false, {}, {99, 0, 1}, sha9900, fix9900.size(), fix9900});
        const auto res = InvokeDirectFetch(paths.testApp, makeReq(L"state-locked.ini"), env);
        const auto stats = server.GetStats();
        stateLock.Reset();
        const auto preserved = ParseUpdateState(ReadTextFile(lockedStatePath));
        Require(res.status == FetchStatus::TargetNotWritable && stats.downloadEntryRequests == 0u &&
                    stats.cdnDownloadRequests == 0u && preserved.has_value() && preserved->blockedVersion == "99.0.1" &&
                    FindUpdateArtifacts(sc.AppDir()).empty(),
                "Locked unreadable update-state.ini must fail closed with 0 downloads and preserve blocked_version");
    }
}

void Scenario7_AutoUpdateDisabledNeverDownloads(const CliPaths& paths, const std::vector<std::uint8_t>& fix9900,
                                                const std::string& sha9900) {
    ScenarioScope sc(7);
    LoopbackHttpServer server;
    server.ConfigureRelease({200, false, {}, {99, 0, 0}, sha9900, fix9900.size(), fix9900});

    const auto targetExe = sc.AppDir() / L"VisPick_0.9.1.exe";
    const auto iniPath = sc.AppDir() / L"VisPick.ini";
    std::filesystem::copy_file(paths.testApp, targetExe);
    WriteTextFile(iniPath, MakeIsolatedIni(false, false));

    const std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
        {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
        {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
        {L"VISPICK_UPDATE_TEST_INTERVAL_SEC", L"1"},
    };

    // Part A: Live resident with AutoUpdate=false must make 0 HTTP requests over 1.6s.
    auto proc = sc.Launch(targetExe, {L"--config", iniPath.native()}, env);
    Require(WaitUntil([&]() { return FindMainWindowPid(sc.WindowTitle()).has_value(); }, 10000u),
            "Resident process did not start in Scenario 7");
    Sleep(1600u);
    Require(WaitForSingleObject(proc.process.Get(), 0) == WAIT_TIMEOUT, "Resident exited unexpectedly in Scenario 7");
    Require(server.GetStats().totalRequests == 0u, "AutoUpdate=false resident sent unexpected HTTP requests");

    LaunchOptions exitOpts;
    exitOpts.command = AppCommand::Exit;
    exitOpts.configPath = iniPath;
    Require(ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered,
            "Failed exiting AutoUpdate=false resident");
    Require(WaitForSingleObject(proc.process.Get(), 10000u) == WAIT_OBJECT_0, "AutoUpdate=false resident did not exit");

    // Part B: Direct manual Fetch with downloadAllowed=false reports UpdateAvailableNoAuto without downloading.
    server.ResetCounters();
    FetchRequestPayload req;
    req.currentVersion = {0, 9, 1};
    req.executablePath = targetExe.native();
    req.stateFilePath = (sc.MetaDir() / L"state-manual-noauto.ini").native();
    req.downloadAllowed = false;
    req.manualTrigger = true;
    const auto res = InvokeDirectFetch(paths.testApp, req, env);
    const auto stats = server.GetStats();
    Require(res.status == FetchStatus::UpdateAvailableNoAuto, "Expected UpdateAvailableNoAuto status");
    Require(res.latestVersion == SemVer{99, 0, 0}, "Expected latestVersion == 99.0.0");
    Require(stats.metadataRequests == 1u && stats.downloadEntryRequests == 0u && stats.cdnDownloadRequests == 0u,
            "downloadAllowed=false performed unexpected download");
    Require(FindUpdateArtifacts(sc.AppDir()).empty(), "Staged files created when downloadAllowed=false");

    // Part C: Byte-range exclusive lock on VisPick.ini (AutoUpdate=false) lasting 600ms across
    // startup (>300ms retry window), then unlocked without modifying mtime -> 0 HTTP requests.
    {
        server.ResetCounters();
        ScopedHandle iniLock(CreateFileW(iniPath.c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL, nullptr));
        Require(iniLock.Valid(), "Failed opening VisPick.ini for LockFileEx in Scenario 7");
        OVERLAPPED ov{};
        Require(LockFileEx(iniLock.Get(), LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ov) != FALSE,
                "LockFileEx failed on VisPick.ini in Scenario 7");
        auto lockedProc = sc.Launch(targetExe, {L"--config", iniPath.native()}, env);
        Require(WaitUntil([&]() { return FindMainWindowPid(sc.WindowTitle()).has_value(); }, 10000u),
                "Resident did not start while VisPick.ini was byte-range locked");
        Sleep(600u);
        Require(UnlockFileEx(iniLock.Get(), 0, MAXDWORD, MAXDWORD, &ov) != FALSE,
                "UnlockFileEx failed on VisPick.ini in Scenario 7");
        iniLock.Reset();
        Sleep(2000u);
        Require(WaitForSingleObject(lockedProc.process.Get(), 0) == WAIT_TIMEOUT &&
                    server.GetStats().totalRequests == 0u,
                "Fail-closed violated: resident auto-updated on fallback defaults after locked VisPick.ini startup");
        Require(ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered &&
                    WaitForSingleObject(lockedProc.process.Get(), 10000u) == WAIT_OBJECT_0,
                "Failed exiting locked-config resident in Scenario 7");
    }
}

void Scenario8_IdleResourceAndLogRegressionAfterUpdateCheck(const CliPaths& paths) {
    ScenarioScope sc(8);
    LoopbackHttpServer server;

    const auto targetExe = sc.AppDir() / L"VisPick.exe";
    const auto iniPath = sc.AppDir() / L"VisPick.ini";
    const auto logPath = sc.AppDir() / L"VisPick.log";
    std::filesystem::copy_file(paths.testApp, targetExe);
    const auto exeBytes = ReadBinaryFile(targetExe);
    const std::string exeSha = ToLowerHex(ComputeSha256(exeBytes));
    WriteTextFile(iniPath, MakeIsolatedIni(true, false));

    // Serve 0.9.1 -> Fetch returns UpToDate cleanly.
    server.ConfigureRelease({200, true, "\"etag-091-s8\"", {0, 9, 1}, exeSha, exeBytes.size(), exeBytes});

    const std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
        {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
        {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"1"},
    };

    auto proc = sc.Launch(targetExe, {L"--config", iniPath.native()}, env);
    Require(WaitUntil(
                [&]() {
                    std::error_code ec;
                    return FindMainWindowPid(sc.WindowTitle()).has_value() &&
                           server.GetStats().metadataRequests >= 1u &&
                           std::filesystem::is_regular_file(sc.StatePath(), ec);
                },
                15000u),
            "Resident did not complete startup update check in Scenario 8");

    // Allow Fetch child to exit and OnFetchCompleted to join cleanly before measuring idle.
    Sleep(400u);

    // Verify neither winhttp.dll nor bcrypt.dll is loaded in the Resident process after Fetch check.
    AssertNoUpdateSystemDllsLoaded(proc.process.Get());

    const std::uint64_t cpuBefore = ProcessCpu100ns(proc.process.Get());
    const auto start = Clock::now();
    std::uint64_t maxPrivateWorkingSet = PrivateWorkingSetBytes(proc.process.Get());
    while (Clock::now() - start < std::chrono::seconds(3)) {
        Require(WaitForSingleObject(proc.process.Get(), 500u) == WAIT_TIMEOUT,
                "Resident process exited during idle measurement");
        maxPrivateWorkingSet = std::max(maxPrivateWorkingSet, PrivateWorkingSetBytes(proc.process.Get()));
    }
    const std::uint64_t cpuAfter = ProcessCpu100ns(proc.process.Get());
    const double wallSec = std::chrono::duration<double>(Clock::now() - start).count();
    const double cpuPercent = static_cast<double>(cpuAfter - cpuBefore) / 100000.0 / wallSec;

    std::cout << std::fixed << std::setprecision(4) << "INFO idle_wall_seconds=" << wallSec
              << " idle_cpu_percent=" << cpuPercent << " idle_max_private_working_set_bytes=" << maxPrivateWorkingSet
              << '\n';

    Require(cpuPercent < 0.1, "Idle CPU exceeded 0.1%: " + std::to_string(cpuPercent));
    Require(maxPrivateWorkingSet <= 5ULL * 1024u * 1024u,
            "Idle private working set exceeded 5 MiB: " + std::to_string(maxPrivateWorkingSet));
    Require(!std::filesystem::exists(logPath), "VisPick.log was unexpectedly created when Log=false");

    LaunchOptions exitOpts;
    exitOpts.command = AppCommand::Exit;
    exitOpts.configPath = iniPath;
    Require(ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered,
            "Failed exiting resident after idle measurement");
    Require(WaitForSingleObject(proc.process.Get(), 10000u) == WAIT_OBJECT_0,
            "Resident did not exit cleanly in Scenario 8");
}

void Scenario9_ColdStartRollingBackPreservesBackupUntilHealthyInit(const CliPaths& paths,
                                                                   const std::vector<std::uint8_t>& fix9900,
                                                                   const std::string& sha9900) {
    ScenarioScope sc(9);

    const std::wstring targetName = L"VisPick_0.9.1.exe";
    const auto targetExe = sc.AppDir() / targetName;
    std::filesystem::copy_file(paths.testApp, targetExe);
    const auto newBytes = ReadBinaryFile(targetExe);
    const auto newSha = ComputeSha256(newBytes);

    const std::wstring backupName = L".vispick-bak-0123456789abcdef.tmp";
    const std::wstring stagedName = L".vispick-upd-0123456789abcdef.tmp";
    const std::wstring applyCopyName = L".vispick-apply-0123456789abcdef.exe";
    const auto backupPath = sc.AppDir() / backupName;
    const auto stagedPath = sc.AppDir() / stagedName;
    const auto applyCopyPath = sc.AppDir() / applyCopyName;
    const auto txnPath = sc.AppDir() / TxnFilenameForExecutable(targetName);

    const std::string backupPayload = "VISPICK_OLD_VERSION_BACKUP_IMAGE_SENTINEL";
    WriteTextFile(backupPath, backupPayload);
    const auto oldSha = ComputeSha256(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(backupPayload.data()), backupPayload.size()));
    Require(oldSha != newSha, "Backup SHA-256 must differ from target SHA-256");
    WriteTextFile(stagedPath, "stale-staged-artifact");
    WriteTextFile(applyCopyPath, "stale-apply-copy");

    UpdateTxnRecord rec{};
    rec.phase = static_cast<std::uint32_t>(TxnPhase::RollingBack);
    rec.sequence = 4u;
    rec.sessionNonce = MakeTestNonce();
    rec.createdUtcSec = CurrentUtcSeconds();
    rec.updatedUtcSec = rec.createdUtcSec;
    rec.oldExeSha256 = oldSha;
    rec.newExeSha256 = newSha;
    Require(SetFixedAscii(rec.oldVersion, "0.9.0"), "SetFixedAscii oldVersion failed");
    Require(SetFixedAscii(rec.targetVersion, "0.9.1"), "SetFixedAscii targetVersion failed");
    Require(SetFixedBareFilename(rec.targetName, targetName), "SetFixedBareFilename targetName failed");
    Require(SetFixedBareFilename(rec.stagedName, stagedName), "SetFixedBareFilename stagedName failed");
    Require(SetFixedBareFilename(rec.backupName, backupName), "SetFixedBareFilename backupName failed");
    Require(SetFixedBareFilename(rec.applyCopyName, applyCopyName), "SetFixedBareFilename applyCopyName failed");
    Require(FinalizeTxnRecord(rec, &IntegrationTxnSha256), "FinalizeTxnRecord failed");
    Require(ValidateTxnRecord(rec, &IntegrationTxnSha256, targetName), "ValidateTxnRecord failed");

    std::array<std::uint8_t, kTxnRecordBytes> rawTxn{};
    std::memcpy(rawTxn.data(), &rec, sizeof(rec));
    WriteBinaryFile(txnPath, rawTxn);

    const std::map<std::wstring, std::wstring> env{
        {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
        {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
    };

    // Part 0: Holding a temporary non-shared lock (dwShareMode = FILE_SHARE_DELETE) on .txn
    // during startup causes a sharing violation on read; RecoverOrCleanUpdateTxnOnStartup must
    // treat that as a transient IoError and MUST NOT delete .txn or backup!
    const auto blockingParent = sc.MetaDir() / L"blocked-config-parent.txt";
    WriteTextFile(blockingParent, "not-a-directory");
    const auto badConfigPath = blockingParent / L"VisPick.ini";
    {
        ScopedHandle txnLock(CreateFileW(txnPath.c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL, nullptr));
        Require(txnLock.Valid(), "Failed acquiring FILE_SHARE_DELETE lock on .txn in Scenario 9");
        auto lockedProc = sc.Launch(targetExe, {L"--config", badConfigPath.native()}, env);
        Require(WaitForSingleObject(lockedProc.process.Get(), 10000u) == WAIT_OBJECT_0,
                "Locked-.txn cold start did not exit");
        txnLock.Reset();
        Require(std::filesystem::is_regular_file(txnPath),
                "RecoverOrCleanUpdateTxnOnStartup deleted .txn on transient sharing violation!");
        Require(ReadBinaryFile(txnPath).size() == kTxnRecordBytes,
                "Locked .txn size changed unexpectedly after transient sharing violation");
        Require(std::filesystem::is_regular_file(backupPath),
                "RecoverOrCleanUpdateTxnOnStartup deleted backup on transient sharing violation!");
        Require(ComputeSha256(ReadBinaryFile(backupPath)) == oldSha,
                "Backup file was modified during locked-.txn startup");
    }

    // Part 0b: Non-deletable lock on applyCopyPath (active cross-session Apply) skips touching staged/backup/.txn.
    {
        ScopedHandle applyLock(CreateFileW(applyCopyPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL, nullptr));
        Require(applyLock.Valid(), "Failed locking applyCopyPath in Scenario 9");
        auto activeApplyProc = sc.Launch(targetExe, {L"--config", badConfigPath.native()}, env);
        Require(WaitForSingleObject(activeApplyProc.process.Get(), 10000u) == WAIT_OBJECT_0,
                "Active-apply cold start did not exit");
        applyLock.Reset();
        Require(std::filesystem::is_regular_file(applyCopyPath) && std::filesystem::is_regular_file(stagedPath) &&
                    std::filesystem::is_regular_file(backupPath) && std::filesystem::is_regular_file(txnPath),
                "RecoverOrCleanUpdateTxnOnStartup modified artifacts while applyCopyPath was locked");
    }

    // Part 1: Launch with a blocked --config parent so RecoverOrCleanUpdateTxnOnStartup runs,
    // then App::Run fails early BEFORE healthy initialization completes.
    auto earlyFailProc = sc.Launch(targetExe, {L"--config", badConfigPath.native()}, env);
    Require(WaitForSingleObject(earlyFailProc.process.Get(), 10000u) == WAIT_OBJECT_0,
            "Early-failure cold start did not exit");
    DWORD earlyExitCode = 0;
    Require(GetExitCodeProcess(earlyFailProc.process.Get(), &earlyExitCode) && earlyExitCode != 0u,
            "Expected non-zero exit code when --config parent is blocked");

    // Staged & apply copy were cleaned, while BOTH backup AND .txn MUST remain preserved intact!
    Require(!std::filesystem::exists(stagedPath), "Stale staged file was not cleaned on cold start");
    Require(!std::filesystem::exists(applyCopyPath), "Stale apply copy was not cleaned on cold start");
    Require(std::filesystem::is_regular_file(backupPath),
            "Backup file was prematurely deleted before healthy app initialization!");
    Require(ComputeSha256(ReadBinaryFile(backupPath)) == oldSha, "Preserved backup file was modified!");
    Require(std::filesystem::is_regular_file(txnPath),
            "Transaction record (.txn) was prematurely deleted before healthy app initialization!");
    Require(ReadBinaryFile(txnPath).size() == kTxnRecordBytes, "Preserved .txn file size corrupted");

    // Part 2: Launch cleanly with valid --config; healthy App::Run startup invokes
    // ConfirmHealthyColdStartUpdateTxn and cleanly deletes BOTH backup AND .txn!
    const auto validIniPath = sc.AppDir() / L"VisPick.ini";
    WriteTextFile(validIniPath, MakeIsolatedIni(false, false));

    auto healthyProc = sc.Launch(targetExe, {L"--config", validIniPath.native()}, env);
    Require(WaitUntil(
                [&]() {
                    return FindMainWindowPid(sc.WindowTitle()).has_value() && FindUpdateArtifacts(sc.AppDir()).empty();
                },
                15000u),
            "ConfirmHealthyColdStartUpdateTxn did not clean backup and .txn after healthy initialization");

    Require(!std::filesystem::exists(backupPath), "Backup file remained after healthy cold start");
    Require(!std::filesystem::exists(txnPath), ".txn remained after healthy cold start");
    Require(FileSha256Hex(targetExe) == ToLowerHex(newSha), "Target binary changed unexpectedly");
    AssertNoUpdateSystemDllsLoaded(healthyProc.process.Get());

    LaunchOptions exitOpts;
    exitOpts.command = AppCommand::Exit;
    exitOpts.configPath = validIniPath;
    Require(ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered,
            "Failed exiting healthy resident in Scenario 9");
    Require(WaitForSingleObject(healthyProc.process.Get(), 10000u) == WAIT_OBJECT_0,
            "Healthy resident did not exit in Scenario 9");
    DWORD healthyExitCode = 1;
    Require(GetExitCodeProcess(healthyProc.process.Get(), &healthyExitCode) && healthyExitCode == 0u,
            "Healthy resident exited with non-zero code in Scenario 9");

    // Part 3: TxnPhase::Prepared with T == newExeSha256 and backup == oldExeSha256 preserves backup + .txn on
    // failed startup and cleans both once healthy startup completes.
    WriteTextFile(backupPath, backupPayload);
    WriteTextFile(stagedPath, "stale-staged-prepared");
    WriteTextFile(applyCopyPath, "stale-apply-prepared");
    rec.phase = static_cast<std::uint32_t>(TxnPhase::Prepared);
    rec.sequence = 1u;
    Require(FinalizeTxnRecord(rec, &IntegrationTxnSha256), "FinalizeTxnRecord Prepared failed");
    std::memcpy(rawTxn.data(), &rec, sizeof(rec));
    WriteBinaryFile(txnPath, rawTxn);

    auto prepFailProc = sc.Launch(targetExe, {L"--config", badConfigPath.native()}, env);
    Require(WaitForSingleObject(prepFailProc.process.Get(), 10000u) == WAIT_OBJECT_0,
            "Prepared early-failure cold start did not exit");
    Require(!std::filesystem::exists(stagedPath) && !std::filesystem::exists(applyCopyPath) &&
                std::filesystem::is_regular_file(backupPath) && ComputeSha256(ReadBinaryFile(backupPath)) == oldSha &&
                std::filesystem::is_regular_file(txnPath),
            "Prepared cold start must clean staged/apply while preserving backup and .txn");

    auto prepHealthyProc = sc.Launch(targetExe, {L"--config", validIniPath.native()}, env);
    Require(WaitUntil(
                [&]() {
                    return FindMainWindowPid(sc.WindowTitle()).has_value() && FindUpdateArtifacts(sc.AppDir()).empty();
                },
                15000u),
            "ConfirmHealthyColdStartUpdateTxn did not clean Prepared backup and .txn");
    Require(ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered &&
                WaitForSingleObject(prepHealthyProc.process.Get(), 10000u) == WAIT_OBJECT_0,
            "Prepared healthy resident did not exit cleanly");

    // Part 4: Healthy startup skips FILE_SHARE_DELETE-locked .txn; once unlocked, a subsequent
    // real auto-update cleans the unlocked prior .txn + backup and upgrades cleanly to 99.0.0.
    {
        WriteTextFile(backupPath, backupPayload);
        WriteTextFile(stagedPath, "stale-staged-part4");
        WriteTextFile(applyCopyPath, "stale-apply-part4");
        rec.phase = static_cast<std::uint32_t>(TxnPhase::RollingBack);
        rec.sequence = 5u;
        Require(FinalizeTxnRecord(rec, &IntegrationTxnSha256), "FinalizeTxnRecord Part 4 failed");
        std::memcpy(rawTxn.data(), &rec, sizeof(rec));
        WriteBinaryFile(txnPath, rawTxn);

        LoopbackHttpServer server;
        server.ConfigureRelease({200, true, "\"etag-9900-s9\"", {99, 0, 0}, sha9900, fix9900.size(), fix9900});
        const auto logPath = sc.AppDir() / L"VisPick.log";
        WriteTextFile(validIniPath, MakeIsolatedIni(true, true));
        const std::map<std::wstring, std::wstring> autoEnv{
            {L"VISPICK_UPDATE_TEST_API_BASE", server.BaseUrlWide()},
            {L"VISPICK_UPDATE_TEST_IDENTITY", sc.Identity()},
            {L"VISPICK_UPDATE_TEST_STATE_PATH", sc.StatePath().native()},
            {L"VISPICK_UPDATE_TEST_STARTUP_DELAY_SEC", L"2"},
            {L"VISPICK_UPDATE_TEST_IDLE_DELAY_MS", L"200"},
            {L"VISPICK_FIXTURE_MARKER_PATH", sc.MarkerPath().native()},
        };

        ScopedHandle txnLock(CreateFileW(txnPath.c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL, nullptr));
        Require(txnLock.Valid(), "Failed acquiring FILE_SHARE_DELETE lock on .txn in Scenario 9 Part 4");
        auto updProc = sc.Launch(targetExe, {L"--config", validIniPath.native()}, autoEnv);
        Require(WaitUntil(
                    [&]() {
                        try {
                            return std::filesystem::exists(logPath) &&
                                   ReadTextFile(logPath).find("ready config=") != std::string::npos;
                        } catch (...) { return false; }
                    },
                    15000u),
                "Healthy resident did not reach ready state while .txn was locked in Scenario 9 Part 4");
        Require(std::filesystem::is_regular_file(txnPath) && std::filesystem::is_regular_file(backupPath),
                "Healthy startup deleted locked .txn or backup in Scenario 9 Part 4");
        txnLock.Reset();

        Require(WaitForSingleObject(updProc.process.Get(), 20000u) == WAIT_OBJECT_0,
                "Resident did not exit for subsequent auto-update in Scenario 9 Part 4");
        std::optional<MarkerData> marker;
        Require(WaitUntil(
                    [&]() {
                        marker = TryReadMarker(sc.MarkerPath());
                        return marker.has_value() && marker->cleanupDone;
                    },
                    20000u),
                "Subsequent auto-update did not clean unlocked prior .txn + backup and upgrade cleanly");
        Require(FileSha256Hex(targetExe) == sha9900 && FindUpdateArtifacts(sc.AppDir()).empty(),
                "Target binary not upgraded to 99.0.0 or leftover artifacts remain in Scenario 9 Part 4");
        ScopedHandle hNew(OpenProcess(SYNCHRONIZE, FALSE, marker->pid));
        Require(hNew.Valid() && ForwardCommand(sc.Identity(), exitOpts, 10000u) == ForwardResult::Delivered &&
                    WaitForSingleObject(hNew.Get(), 10000u) == WAIT_OBJECT_0,
                "Upgraded 99.0.0 resident did not exit cleanly in Scenario 9 Part 4");
    }
}

[[nodiscard]] CliPaths ParseCli(const std::vector<std::wstring>& args) {
    CliPaths p;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        auto nextPath = [&](std::filesystem::path& dst) {
            if (i + 1u >= args.size()) { throw std::invalid_argument("Missing value for option"); }
            dst = std::filesystem::absolute(std::filesystem::path(args[++i]));
        };
        if (a == L"--product") {
            nextPath(p.product);
        } else if (a == L"--test-app") {
            nextPath(p.testApp);
        } else if (a == L"--fixture-9900") {
            nextPath(p.fixture9900);
        } else if (a == L"--fixture-9901") {
            nextPath(p.fixture9901);
        } else if (a == L"--x86-product") {
            nextPath(p.x86Product);
        } else {
            throw std::invalid_argument(
                "Usage: VisPickUpdateIntegration --product <exe> --test-app <exe> --fixture-9900 <exe> "
                "--fixture-9901 <exe> [--x86-product <exe>]");
        }
    }
    Require(!p.product.empty() && std::filesystem::is_regular_file(p.product), "--product file missing");
    Require(!p.testApp.empty() && std::filesystem::is_regular_file(p.testApp), "--test-app file missing");
    Require(!p.fixture9900.empty() && std::filesystem::is_regular_file(p.fixture9900), "--fixture-9900 file missing");
    Require(!p.fixture9901.empty() && std::filesystem::is_regular_file(p.fixture9901), "--fixture-9901 file missing");
    if (!p.x86Product.empty()) {
        Require(std::filesystem::is_regular_file(p.x86Product), "--x86-product file missing");
    }
    return p;
}

} // namespace

int wmain() {
    int passed = 0;
    int failed = 0;
    try {
        WsaGuard wsa;
        const CliPaths paths = ParseCli(ProcessArguments());
        const auto fix9900 = ReadBinaryFile(paths.fixture9900);
        const auto fix9901 = ReadBinaryFile(paths.fixture9901);
        const std::string sha9900 = ToLowerHex(ComputeSha256(fix9900));
        const std::string sha9901 = ToLowerHex(ComputeSha256(fix9901));

        const std::array<std::pair<const char*, std::function<void()>>, 9> scenarios{{
            {"zero_backdoor_production_binary", [&]() { Scenario1_ZeroBackdoorProductionBinary(paths); }},
            {"inplace_upgrade_preserves_custom_filename",
             [&]() { Scenario2_InplaceUpgradePreservesCustomFilename(paths, fix9900, sha9900); }},
            {"scheme_a_blocks_while_pin_open_then_switches",
             [&]() { Scenario3_SchemeABlocksWhilePinOpenThenSwitches(paths, fix9900, sha9900); }},
            {"concurrent_ipc_and_config_conflict_during_handoff",
             [&]() { Scenario4_ConcurrentIpcAndConfigConflictDuringHandoff(paths, fix9900, sha9900); }},
            {"rollback_on_new_version_crash_and_hang_with_anti_loop",
             [&]() { Scenario5_RollbackOnCrashAndHangWithAntiLoop(paths, fix9901, sha9901); }},
            {"security_rejections_fail_closed",
             [&]() { Scenario6_SecurityRejectionsFailClosed(paths, fix9900, sha9900); }},
            {"auto_update_disabled_never_downloads",
             [&]() { Scenario7_AutoUpdateDisabledNeverDownloads(paths, fix9900, sha9900); }},
            {"idle_resource_and_log_regression_after_update_check",
             [&]() { Scenario8_IdleResourceAndLogRegressionAfterUpdateCheck(paths); }},
            {"cold_start_rolling_back_preserves_backup_until_healthy_init",
             [&]() { Scenario9_ColdStartRollingBackPreservesBackupUntilHealthyInit(paths, fix9900, sha9900); }},
        }};

        for (const auto& [name, fn] : scenarios) {
            try {
                fn();
                ++passed;
                std::cout << "PASS " << name << '\n' << std::flush;
            } catch (const std::exception& err) {
                ++failed;
                std::cerr << "FAIL " << name << ": " << err.what() << '\n' << std::flush;
            }
        }
        std::cout << "VisPickUpdateIntegration: " << passed << " passed, " << failed << " failed\n" << std::flush;
        return failed == 0 ? 0 : 1;
    } catch (const std::exception& err) {
        std::cerr << "FAIL setup: " << err.what() << '\n';
        return 1;
    }
}
