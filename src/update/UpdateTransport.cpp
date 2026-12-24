#include "update/UpdateTransport.h"

#include "VisPickVersion.h"
#include "platform/Compat.h"
#include "platform/FileCommit.h"

#include <objbase.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

namespace vispick::update {
namespace {

constexpr DWORD kLoadLibrarySearchSystem32 = 0x00000800u;
constexpr DWORD kWinHttpAccessTypeAutomaticProxy = 4u;
constexpr DWORD kWinHttpSecureProtocolTls12 = 0x00000800u;
constexpr DWORD kWinHttpSecureProtocolTls13 = 0x00002000u;
constexpr DWORD kWinHttpOptionSecureProtocols = 84u;
constexpr DWORD kWinHttpOptionEnableFeature = 79u;
constexpr DWORD kWinHttpEnableSslRevocation = 0x00000001u;
constexpr DWORD kWinHttpOptionDisableFeature = 63u;
constexpr DWORD kWinHttpDisableCookies = 0x00000001u;
constexpr DWORD kWinHttpDisableRedirects = 0x00000002u;
constexpr DWORD kWinHttpDisableAuthentication = 0x00000004u;
constexpr DWORD kWinHttpOptionRedirectPolicy = 88u;
constexpr DWORD kWinHttpOptionRedirectPolicyNever = 0u;
constexpr std::size_t kDownloadChunkBytes = 64u * 1024u;

using NtStatus = LONG;
using BcryptAlgHandle = PVOID;
using BcryptHashHandle = PVOID;

constexpr DWORD kBcryptUseSystemPreferredRng = 0x00000002u;
constexpr wchar_t kBcryptSha256Algorithm[] = L"SHA256";
constexpr wchar_t kBcryptObjectLength[] = L"ObjectLength";

template <typename Fn> [[nodiscard]] Fn ResolveProc(HMODULE module, const char* name) noexcept {
    if (module == nullptr) { return nullptr; }
    const FARPROC proc = GetProcAddress(module, name);
    static_assert(sizeof(Fn) == sizeof(proc));
    Fn fn = nullptr;
    std::memcpy(&fn, &proc, sizeof(fn));
    return fn;
}

[[nodiscard]] HMODULE LoadSystem32Library(const wchar_t* dllName, DWORD* outError = nullptr) noexcept {
    wchar_t sysDir[MAX_PATH]{};
    const UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len == 0u || len >= MAX_PATH) {
        if (outError != nullptr) { *outError = GetLastError(); }
        return nullptr;
    }
    std::wstring path(sysDir, len);
    if (!path.empty() && path.back() != L'\\') { path.push_back(L'\\'); }
    path += dllName;
    HMODULE mod = LoadLibraryExW(path.c_str(), nullptr, kLoadLibrarySearchSystem32);
    if (mod == nullptr && outError != nullptr) { *outError = GetLastError(); }
    return mod;
}

struct BcryptApi {
    using OpenAlgorithmProviderFn = NtStatus(WINAPI*)(BcryptAlgHandle*, LPCWSTR, LPCWSTR, ULONG);
    using CloseAlgorithmProviderFn = NtStatus(WINAPI*)(BcryptAlgHandle, ULONG);
    using GetPropertyFn = NtStatus(WINAPI*)(PVOID, LPCWSTR, PUCHAR, ULONG, ULONG*, ULONG);
    using CreateHashFn = NtStatus(WINAPI*)(BcryptAlgHandle, BcryptHashHandle*, PUCHAR, ULONG, PUCHAR, ULONG, ULONG);
    using HashDataFn = NtStatus(WINAPI*)(BcryptHashHandle, PUCHAR, ULONG, ULONG);
    using FinishHashFn = NtStatus(WINAPI*)(BcryptHashHandle, PUCHAR, ULONG, ULONG);
    using DestroyHashFn = NtStatus(WINAPI*)(BcryptHashHandle);
    using GenRandomFn = NtStatus(WINAPI*)(BcryptAlgHandle, PUCHAR, ULONG, ULONG);

    HMODULE module = nullptr;
    BcryptAlgHandle sha256Alg = nullptr;
    ULONG hashObjectLength = 0;

    OpenAlgorithmProviderFn openAlgorithmProvider = nullptr;
    CloseAlgorithmProviderFn closeAlgorithmProvider = nullptr;
    GetPropertyFn getProperty = nullptr;
    CreateHashFn createHash = nullptr;
    HashDataFn hashData = nullptr;
    FinishHashFn finishHash = nullptr;
    DestroyHashFn destroyHash = nullptr;
    GenRandomFn genRandom = nullptr;
    bool initialized = false;

    ~BcryptApi() {
        if (sha256Alg != nullptr && closeAlgorithmProvider != nullptr) { closeAlgorithmProvider(sha256Alg, 0); }
        if (module != nullptr) { FreeLibrary(module); }
    }

    [[nodiscard]] bool EnsureLoaded() noexcept {
        if (initialized) { return sha256Alg != nullptr; }
        initialized = true;
        module = LoadSystem32Library(L"bcrypt.dll");
        if (module == nullptr) { return false; }

        openAlgorithmProvider = ResolveProc<OpenAlgorithmProviderFn>(module, "BCryptOpenAlgorithmProvider");
        closeAlgorithmProvider = ResolveProc<CloseAlgorithmProviderFn>(module, "BCryptCloseAlgorithmProvider");
        getProperty = ResolveProc<GetPropertyFn>(module, "BCryptGetProperty");
        createHash = ResolveProc<CreateHashFn>(module, "BCryptCreateHash");
        hashData = ResolveProc<HashDataFn>(module, "BCryptHashData");
        finishHash = ResolveProc<FinishHashFn>(module, "BCryptFinishHash");
        destroyHash = ResolveProc<DestroyHashFn>(module, "BCryptDestroyHash");
        genRandom = ResolveProc<GenRandomFn>(module, "BCryptGenRandom"); // Optional; CoCreateGuid x2 fallback.

        if (!openAlgorithmProvider || !closeAlgorithmProvider || !getProperty || !createHash || !hashData ||
            !finishHash || !destroyHash) {
            return false;
        }
        BcryptAlgHandle alg = nullptr;
        if (openAlgorithmProvider(&alg, kBcryptSha256Algorithm, nullptr, 0) < 0 || alg == nullptr) { return false; }
        ULONG objLen = 0;
        ULONG resultLen = 0;
        if (getProperty(alg, kBcryptObjectLength, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &resultLen, 0) <
                0 ||
            resultLen != sizeof(objLen) || objLen == 0u || objLen > 1024u * 1024u) {
            closeAlgorithmProvider(alg, 0);
            return false;
        }
        sha256Alg = alg;
        hashObjectLength = objLen;
        return true;
    }
};

[[nodiscard]] BcryptApi& GetBcryptApi() noexcept {
    static std::mutex mutex;
    static BcryptApi api;
    std::lock_guard<std::mutex> lock(mutex);
    (void)api.EnsureLoaded();
    return api;
}

struct WinHttpApi {
    using OpenFn = HINTERNET(WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
    using CloseHandleFn = BOOL(WINAPI*)(HINTERNET);
    using SetTimeoutsFn = BOOL(WINAPI*)(HINTERNET, int, int, int, int);
    using SetOptionFn = BOOL(WINAPI*)(HINTERNET, DWORD, LPVOID, DWORD);
    using ConnectFn = HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
    using OpenRequestFn = HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
    using AddRequestHeadersFn = BOOL(WINAPI*)(HINTERNET, LPCWSTR, DWORD, DWORD);
    using SendRequestFn = BOOL(WINAPI*)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
    using ReceiveResponseFn = BOOL(WINAPI*)(HINTERNET, LPVOID);
    using QueryHeadersFn = BOOL(WINAPI*)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
    using QueryDataAvailableFn = BOOL(WINAPI*)(HINTERNET, LPDWORD);
    using ReadDataFn = BOOL(WINAPI*)(HINTERNET, LPVOID, DWORD, LPDWORD);
    using GetIEProxyConfigFn = BOOL(WINAPI*)(WINHTTP_CURRENT_USER_IE_PROXY_CONFIG*);
    using GetProxyForUrlFn = BOOL(WINAPI*)(HINTERNET, LPCWSTR, WINHTTP_AUTOPROXY_OPTIONS*, WINHTTP_PROXY_INFO*);

    HMODULE module = nullptr;
    OpenFn open = nullptr;
    CloseHandleFn closeHandle = nullptr;
    SetTimeoutsFn setTimeouts = nullptr;
    SetOptionFn setOption = nullptr;
    ConnectFn connect = nullptr;
    OpenRequestFn openRequest = nullptr;
    AddRequestHeadersFn addRequestHeaders = nullptr;
    SendRequestFn sendRequest = nullptr;
    ReceiveResponseFn receiveResponse = nullptr;
    QueryHeadersFn queryHeaders = nullptr;
    QueryDataAvailableFn queryDataAvailable = nullptr;
    ReadDataFn readData = nullptr;
    GetIEProxyConfigFn getIEProxyConfig = nullptr;
    GetProxyForUrlFn getProxyForUrl = nullptr;
    bool loaded = false;
    bool ok = false;
    DWORD lastError = ERROR_SUCCESS;

    ~WinHttpApi() {
        if (module != nullptr) { FreeLibrary(module); }
    }

    [[nodiscard]] bool EnsureLoaded() noexcept {
        if (loaded) { return ok; }
        loaded = true;
        module = LoadSystem32Library(L"winhttp.dll", &lastError);
        if (module == nullptr) { return false; }

        open = ResolveProc<OpenFn>(module, "WinHttpOpen");
        closeHandle = ResolveProc<CloseHandleFn>(module, "WinHttpCloseHandle");
        setTimeouts = ResolveProc<SetTimeoutsFn>(module, "WinHttpSetTimeouts");
        setOption = ResolveProc<SetOptionFn>(module, "WinHttpSetOption");
        connect = ResolveProc<ConnectFn>(module, "WinHttpConnect");
        openRequest = ResolveProc<OpenRequestFn>(module, "WinHttpOpenRequest");
        addRequestHeaders = ResolveProc<AddRequestHeadersFn>(module, "WinHttpAddRequestHeaders");
        sendRequest = ResolveProc<SendRequestFn>(module, "WinHttpSendRequest");
        receiveResponse = ResolveProc<ReceiveResponseFn>(module, "WinHttpReceiveResponse");
        queryHeaders = ResolveProc<QueryHeadersFn>(module, "WinHttpQueryHeaders");
        queryDataAvailable = ResolveProc<QueryDataAvailableFn>(module, "WinHttpQueryDataAvailable");
        readData = ResolveProc<ReadDataFn>(module, "WinHttpReadData");
        getIEProxyConfig = ResolveProc<GetIEProxyConfigFn>(module, "WinHttpGetIEProxyConfigForCurrentUser");
        getProxyForUrl = ResolveProc<GetProxyForUrlFn>(module, "WinHttpGetProxyForUrl");

        ok = open && closeHandle && setTimeouts && setOption && connect && openRequest && addRequestHeaders &&
             sendRequest && receiveResponse && queryHeaders && queryDataAvailable && readData && getIEProxyConfig &&
             getProxyForUrl;
        if (!ok) { lastError = ERROR_PROC_NOT_FOUND; }
        return ok;
    }
};

[[nodiscard]] WinHttpApi& GetWinHttpApi() noexcept {
    static std::mutex mutex;
    static WinHttpApi api;
    std::lock_guard<std::mutex> lock(mutex);
    (void)api.EnsureLoaded();
    return api;
}

class WinHttpHandle final {
public:
    WinHttpHandle(const WinHttpApi& api, HINTERNET handle) noexcept : api_(api), handle_(handle) {}
    ~WinHttpHandle() { Reset(); }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;

    void Reset(HINTERNET handle = nullptr) noexcept {
        if (handle_ != nullptr) { api_.closeHandle(handle_); }
        handle_ = handle;
    }
    [[nodiscard]] HINTERNET Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    const WinHttpApi& api_;
    HINTERNET handle_ = nullptr;
};

[[nodiscard]] constexpr int AsciiHexNibble(unsigned char ch) noexcept {
    if (ch >= '0' && ch <= '9') { return static_cast<int>(ch - '0'); }
    if (ch >= 'a' && ch <= 'f') { return 10 + static_cast<int>(ch - 'a'); }
    if (ch >= 'A' && ch <= 'F') { return 10 + static_cast<int>(ch - 'A'); }
    return -1;
}

[[nodiscard]] std::wstring AsciiToWide(std::string_view ascii) {
    std::wstring out;
    out.reserve(ascii.size());
    for (const char ch : ascii) { out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch))); }
    return out;
}

[[nodiscard]] std::optional<std::string> WideToStrictAscii(std::wstring_view wide) {
    std::string out;
    out.reserve(wide.size());
    for (const wchar_t ch : wide) {
        if (ch == 0u || ch > 0x7Fu) { return std::nullopt; }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

[[nodiscard]] std::optional<std::uint64_t> ParseStrictAsciiUint64(std::string_view text) noexcept {
    if (text.empty()) { return std::nullopt; }
    std::uint64_t value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') { return std::nullopt; }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u) { return std::nullopt; }
        value = value * 10u + digit;
    }
    return value;
}

[[nodiscard]] std::string TrimAsciiSpaces(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) { ++begin; }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1u] == ' ' || text[end - 1u] == '\t')) { --end; }
    return std::string(text.substr(begin, end - begin));
}

[[nodiscard]] std::optional<std::wstring> QueryHeaderString(const WinHttpApi& api, HINTERNET request, DWORD infoLevel,
                                                            LPCWSTR name = WINHTTP_HEADER_NAME_BY_INDEX) {
    DWORD bytes = 0;
    if (!api.queryHeaders(request, infoLevel, name, WINHTTP_NO_OUTPUT_BUFFER, &bytes, WINHTTP_NO_HEADER_INDEX)) {
        const DWORD err = GetLastError();
        if (err != ERROR_INSUFFICIENT_BUFFER || bytes == 0u || bytes > 16384u) { return std::nullopt; }
    }
    std::wstring buf(bytes / sizeof(wchar_t) + 1u, L'\0');
    DWORD outBytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (!api.queryHeaders(request, infoLevel, name, buf.data(), &outBytes, WINHTTP_NO_HEADER_INDEX)) {
        return std::nullopt;
    }
    std::size_t chars = outBytes / sizeof(wchar_t);
    while (chars > 0u && buf[chars - 1u] == L'\0') { --chars; }
    buf.resize(chars);
    return buf;
}

[[nodiscard]] bool IsRedirectStatus(int status) noexcept {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

[[nodiscard]] bool SameOrigin(const ParsedUrl& a, const ParsedUrl& b) noexcept {
    return a.isHttps == b.isHttps && a.port == b.port && a.host == b.host;
}

[[nodiscard]] std::wstring BuildFullUrlWide(const ParsedUrl& url) {
    std::string full = url.isHttps ? "https://" : "http://";
    full += url.host;
    if ((url.isHttps && url.port != 443u) || (!url.isHttps && url.port != 80u)) {
        full += ":" + std::to_string(url.port);
    }
    full += url.pathAndQuery;
    return AsciiToWide(full);
}

void ApplyWin7ProxyForRequest(const WinHttpApi& api, HINTERNET session, HINTERNET request,
                              const ParsedUrl& url) noexcept {
    // Never send loopback test traffic through an external system proxy.
    if (!url.isHttps) { return; }

    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ieConfig{};
    if (!api.getIEProxyConfig(&ieConfig)) { return; }
    struct IeConfigGuard {
        WINHTTP_CURRENT_USER_IE_PROXY_CONFIG& cfg;
        ~IeConfigGuard() {
            if (cfg.lpszAutoConfigUrl != nullptr) { GlobalFree(cfg.lpszAutoConfigUrl); }
            if (cfg.lpszProxy != nullptr) { GlobalFree(cfg.lpszProxy); }
            if (cfg.lpszProxyBypass != nullptr) { GlobalFree(cfg.lpszProxyBypass); }
        }
    } guard{ieConfig};

    if (ieConfig.fAutoDetect || ieConfig.lpszAutoConfigUrl != nullptr) {
        WINHTTP_AUTOPROXY_OPTIONS autoOpts{};
        if (ieConfig.fAutoDetect) {
            autoOpts.dwFlags |= WINHTTP_AUTOPROXY_AUTO_DETECT;
            autoOpts.dwAutoDetectFlags = WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A;
        }
        if (ieConfig.lpszAutoConfigUrl != nullptr) {
            autoOpts.dwFlags |= WINHTTP_AUTOPROXY_CONFIG_URL;
            autoOpts.lpszAutoConfigUrl = ieConfig.lpszAutoConfigUrl;
        }
        autoOpts.fAutoLogonIfChallenged = FALSE;

        WINHTTP_PROXY_INFO proxyInfo{};
        const std::wstring fullUrl = BuildFullUrlWide(url);
        if (api.getProxyForUrl(session, fullUrl.c_str(), &autoOpts, &proxyInfo)) {
            if (proxyInfo.lpszProxy != nullptr) {
                (void)api.setOption(request, WINHTTP_OPTION_PROXY, &proxyInfo, sizeof(proxyInfo));
                GlobalFree(proxyInfo.lpszProxy);
            }
            if (proxyInfo.lpszProxyBypass != nullptr) { GlobalFree(proxyInfo.lpszProxyBypass); }
            return;
        }
    }

    if (ieConfig.lpszProxy != nullptr) {
        WINHTTP_PROXY_INFO proxyInfo{};
        proxyInfo.dwAccessType = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
        proxyInfo.lpszProxy = ieConfig.lpszProxy;
        proxyInfo.lpszProxyBypass = ieConfig.lpszProxyBypass;
        (void)api.setOption(request, WINHTTP_OPTION_PROXY, &proxyInfo, sizeof(proxyInfo));
    }
}

[[nodiscard]] UrlPolicyOptions BuildUrlPolicy(const TransportOptions& options) noexcept {
    UrlPolicyOptions policy;
#ifdef VISPICK_UPDATE_TEST_HOOKS
    policy.allowLoopbackHttp = options.allowLoopbackHttp;
#else
    (void)options;
    policy.allowLoopbackHttp = false;
#endif
    return policy;
}

[[nodiscard]] std::wstring EffectiveUserAgent(const TransportOptions& options) {
    if (!options.userAgent.empty()) { return options.userAgent; }
    return L"VisPick/" VISPICK_PRODUCT_VERSION_W;
}

[[nodiscard]] bool WriteAllToFile(HANDLE fileHandle, const void* data, DWORD length, DWORD& outError) noexcept {
    const auto* cursor = static_cast<const std::uint8_t*>(data);
    DWORD remaining = length;
    while (remaining > 0u) {
        DWORD written = 0;
        if (!WriteFile(fileHandle, cursor, remaining, &written, nullptr) || written == 0u) {
            outError = GetLastError();
            if (outError == ERROR_SUCCESS) { outError = ERROR_WRITE_FAULT; }
            return false;
        }
        cursor += written;
        remaining -= written;
    }
    return true;
}

template <typename SinkFn>
[[nodiscard]] HttpResponseMeta
ExecuteHttpGet(const TransportOptions& options, UrlStage initialStage, const ParsedUrl& initialUrl,
               std::wstring_view initialExtraHeaders, DWORD wallTimeoutMs, std::uint64_t maxBodyBytes,
               std::optional<std::uint64_t> exactExpectedSize, const std::atomic<bool>& cancelFlag, SinkFn&& onChunk) {
    HttpResponseMeta meta;
    if (cancelFlag.load(std::memory_order_acquire)) {
        meta.error = HttpErrorKind::Cancelled;
        meta.detail = "Cancelled before request start";
        return meta;
    }

    const WinHttpApi& api = GetWinHttpApi();
    if (!api.ok) {
        meta.error = HttpErrorKind::DllLoadFailed;
        meta.win32Error = api.lastError;
        meta.detail = "Failed loading System32\\winhttp.dll";
        return meta;
    }

    const ULONGLONG startTick = GetTickCount64();
    const ULONGLONG deadlineTick = startTick + static_cast<ULONGLONG>(wallTimeoutMs);
    auto checkBudget = [&]() -> bool {
        if (cancelFlag.load(std::memory_order_acquire)) {
            meta.error = HttpErrorKind::Cancelled;
            meta.detail = "Cancelled";
            return false;
        }
        if (GetTickCount64() >= deadlineTick) {
            meta.error = HttpErrorKind::Timeout;
            meta.detail = "Wall-clock timeout exceeded";
            return false;
        }
        return true;
    };

    const auto osVer = GetWindowsVersion();
    const bool useAutoProxy = (osVer.major > 6u) || (osVer.major == 6u && osVer.minor >= 3u);
    const std::wstring ua = EffectiveUserAgent(options);

    bool win7ManualProxy = !useAutoProxy;
    HINTERNET rawSession = nullptr;
    if (useAutoProxy) {
        rawSession =
            api.open(ua.c_str(), kWinHttpAccessTypeAutomaticProxy, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (rawSession == nullptr && GetLastError() == ERROR_INVALID_PARAMETER) { win7ManualProxy = true; }
    }
    if (rawSession == nullptr) {
        rawSession =
            api.open(ua.c_str(), WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        win7ManualProxy = true;
    }
    if (rawSession == nullptr) {
        meta.error = HttpErrorKind::NetworkError;
        meta.win32Error = GetLastError();
        meta.detail = "WinHttpOpen failed";
        return meta;
    }
    WinHttpHandle session(api, rawSession);

    if (!api.setTimeouts(session.Get(), static_cast<int>(options.resolveTimeoutMs),
                         static_cast<int>(options.connectTimeoutMs), static_cast<int>(options.sendTimeoutMs),
                         static_cast<int>(options.receiveTimeoutMs))) {
        meta.error = HttpErrorKind::NetworkError;
        meta.win32Error = GetLastError();
        meta.detail = "WinHttpSetTimeouts failed";
        return meta;
    }

    // Require TLS 1.2 | TLS 1.3 (fallback TLS 1.2 only). Fail-Closed if TLS 1.2 cannot be enabled.
    if (initialUrl.isHttps) {
        DWORD protocols = kWinHttpSecureProtocolTls12 | kWinHttpSecureProtocolTls13;
        if (!api.setOption(session.Get(), kWinHttpOptionSecureProtocols, &protocols, sizeof(protocols))) {
            protocols = kWinHttpSecureProtocolTls12;
            if (!api.setOption(session.Get(), kWinHttpOptionSecureProtocols, &protocols, sizeof(protocols))) {
                meta.error = HttpErrorKind::TlsSetupFailed;
                meta.win32Error = GetLastError();
                meta.detail = "Failed enabling TLS 1.2";
                return meta;
            }
        }
    }

    const UrlPolicyOptions urlPolicy = BuildUrlPolicy(options);
    UrlStage currentStage = initialStage;
    ParsedUrl currentUrl = initialUrl;
    std::size_t redirectsCompleted = 0;

    for (;;) {
        if (!checkBudget()) { return meta; }

        const std::wstring hostW = AsciiToWide(currentUrl.host);
        const std::wstring pathW = AsciiToWide(currentUrl.pathAndQuery);
        WinHttpHandle connection(
            api, api.connect(session.Get(), hostW.c_str(), static_cast<INTERNET_PORT>(currentUrl.port), 0));
        if (!connection) {
            meta.error = HttpErrorKind::NetworkError;
            meta.win32Error = GetLastError();
            meta.detail = "WinHttpConnect failed";
            return meta;
        }

        DWORD requestFlags = WINHTTP_FLAG_REFRESH;
        if (currentUrl.isHttps) { requestFlags |= WINHTTP_FLAG_SECURE; }
        WinHttpHandle request(api, api.openRequest(connection.Get(), L"GET", pathW.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                   WINHTTP_DEFAULT_ACCEPT_TYPES, requestFlags));
        if (!request) {
            meta.error = HttpErrorKind::NetworkError;
            meta.win32Error = GetLastError();
            meta.detail = "WinHttpOpenRequest failed";
            return meta;
        }

        DWORD disableFlags = kWinHttpDisableRedirects | kWinHttpDisableCookies | kWinHttpDisableAuthentication;
        if (!api.setOption(request.Get(), kWinHttpOptionDisableFeature, &disableFlags, sizeof(disableFlags))) {
            meta.error = HttpErrorKind::TlsSetupFailed;
            meta.win32Error = GetLastError();
            meta.detail = "Failed disabling WinHTTP redirects/cookies/auth";
            return meta;
        }
        DWORD redirectPolicy = kWinHttpOptionRedirectPolicyNever;
        if (!api.setOption(request.Get(), kWinHttpOptionRedirectPolicy, &redirectPolicy, sizeof(redirectPolicy))) {
            meta.error = HttpErrorKind::TlsSetupFailed;
            meta.win32Error = GetLastError();
            meta.detail = "Failed setting WinHTTP redirect policy";
            return meta;
        }
        if (currentUrl.isHttps) {
            DWORD enableFeature = kWinHttpEnableSslRevocation;
            if (!api.setOption(request.Get(), kWinHttpOptionEnableFeature, &enableFeature, sizeof(enableFeature))) {
                meta.error = HttpErrorKind::TlsSetupFailed;
                meta.win32Error = GetLastError();
                meta.detail = "Failed enabling SSL revocation check";
                return meta;
            }
        }

        if (win7ManualProxy) { ApplyWin7ProxyForRequest(api, session.Get(), request.Get(), currentUrl); }

        // Attach extra headers ONLY when still on the original origin; cross-origin hops strip
        // Accept, Authorization, and X-GitHub-Api-Version. Never send Accept-Encoding: gzip.
        if (redirectsCompleted == 0u && !initialExtraHeaders.empty()) {
            const std::wstring headers(initialExtraHeaders);
            if (!api.addRequestHeaders(request.Get(), headers.c_str(), static_cast<DWORD>(headers.size()),
                                       WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
                meta.error = HttpErrorKind::NetworkError;
                meta.win32Error = GetLastError();
                meta.detail = "WinHttpAddRequestHeaders failed";
                return meta;
            }
        }

        if (!checkBudget()) { return meta; }
        if (!api.sendRequest(request.Get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
            meta.win32Error = GetLastError();
            meta.error =
                (meta.win32Error == ERROR_WINHTTP_TIMEOUT) ? HttpErrorKind::Timeout : HttpErrorKind::NetworkError;
            meta.detail = "WinHttpSendRequest failed";
            return meta;
        }
        if (!checkBudget()) { return meta; }
        if (!api.receiveResponse(request.Get(), nullptr)) {
            meta.win32Error = GetLastError();
            meta.error =
                (meta.win32Error == ERROR_WINHTTP_TIMEOUT) ? HttpErrorKind::Timeout : HttpErrorKind::NetworkError;
            meta.detail = "WinHttpReceiveResponse failed";
            return meta;
        }

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        if (!api.queryHeaders(request.Get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
            meta.error = HttpErrorKind::InvalidResponse;
            meta.win32Error = GetLastError();
            meta.detail = "Failed reading HTTP status code";
            return meta;
        }
        meta.httpStatus = static_cast<int>(statusCode);

        if (IsRedirectStatus(meta.httpStatus)) {
            const auto locationW = QueryHeaderString(api, request.Get(), WINHTTP_QUERY_LOCATION);
            if (!locationW.has_value()) {
                meta.error = HttpErrorKind::RedirectRejected;
                meta.detail = "Redirect missing Location header";
                return meta;
            }
            const auto locationAscii = WideToStrictAscii(*locationW);
            if (!locationAscii.has_value()) {
                meta.error = HttpErrorKind::RedirectRejected;
                meta.detail = "Redirect Location is not valid ASCII";
                return meta;
            }
            const auto nextUrl = ValidateRedirect(currentStage, redirectsCompleted, *locationAscii, urlPolicy);
            if (!nextUrl.has_value()) {
                meta.error = HttpErrorKind::RedirectRejected;
                meta.detail = "Redirect blocked by URL policy or hop limit";
                return meta;
            }
            // If cross-origin (or any CDN hop), initialExtraHeaders will not be sent on the next iteration.
            (void)SameOrigin(currentUrl, *nextUrl);
            currentUrl = *nextUrl;
            currentStage = UrlStage::CdnRedirect;
            ++redirectsCompleted;
            continue;
        }

        // Extract response headers of interest.
        if (const auto etagW = QueryHeaderString(api, request.Get(), WINHTTP_QUERY_ETAG)) {
            if (const auto etagAscii = WideToStrictAscii(*etagW)) {
                const std::string trimmed = TrimAsciiSpaces(*etagAscii);
                if (IsValidEtag(trimmed)) { meta.etag = trimmed; }
            }
        }
        if (const auto retryAfterW = QueryHeaderString(api, request.Get(), WINHTTP_QUERY_RETRY_AFTER)) {
            if (const auto retryAscii = WideToStrictAscii(*retryAfterW)) {
                const std::string trimmed = TrimAsciiSpaces(*retryAscii);
                if (const auto parsed = ParseStrictAsciiUint64(trimmed);
                    parsed.has_value() &&
                    *parsed <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    meta.retryAfterSec = static_cast<std::int64_t>(*parsed);
                }
            }
        }
        if (const auto resetW = QueryHeaderString(api, request.Get(), WINHTTP_QUERY_CUSTOM, L"X-RateLimit-Reset")) {
            if (const auto resetAscii = WideToStrictAscii(*resetW)) {
                const std::string trimmed = TrimAsciiSpaces(*resetAscii);
                if (const auto parsed = ParseStrictAsciiUint64(trimmed);
                    parsed.has_value() &&
                    *parsed <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    meta.rateLimitResetUtcSec = static_cast<std::int64_t>(*parsed);
                }
            }
        }
        if (const auto clW = QueryHeaderString(api, request.Get(), WINHTTP_QUERY_CONTENT_LENGTH)) {
            if (const auto clAscii = WideToStrictAscii(*clW)) {
                const std::string trimmed = TrimAsciiSpaces(*clAscii);
                if (const auto parsed = ParseStrictAsciiUint64(trimmed)) { meta.contentLength = *parsed; }
            }
        }

        if (meta.httpStatus == 304) { return meta; }
        if (meta.httpStatus != 200) { return meta; }

        if (meta.contentLength.has_value()) {
            if (*meta.contentLength > maxBodyBytes) {
                meta.error = HttpErrorKind::SizeLimitExceeded;
                meta.detail = "Content-Length exceeds maximum allowed size";
                return meta;
            }
            if (exactExpectedSize.has_value() && *meta.contentLength != *exactExpectedSize) {
                meta.error = HttpErrorKind::SizeLimitExceeded;
                meta.detail = "Content-Length mismatches declared asset size";
                return meta;
            }
        }

        std::vector<std::uint8_t> chunk(kDownloadChunkBytes);
        for (;;) {
            if (!checkBudget()) { return meta; }
            DWORD available = 0;
            if (!api.queryDataAvailable(request.Get(), &available)) {
                meta.win32Error = GetLastError();
                meta.error =
                    (meta.win32Error == ERROR_WINHTTP_TIMEOUT) ? HttpErrorKind::Timeout : HttpErrorKind::NetworkError;
                meta.detail = "WinHttpQueryDataAvailable failed";
                return meta;
            }
            if (available == 0u) { break; }

            while (available > 0u) {
                if (!checkBudget()) { return meta; }
                const DWORD toRead = static_cast<DWORD>(std::min<std::size_t>(available, chunk.size()));
                DWORD bytesRead = 0;
                if (!api.readData(request.Get(), chunk.data(), toRead, &bytesRead)) {
                    meta.win32Error = GetLastError();
                    meta.error = (meta.win32Error == ERROR_WINHTTP_TIMEOUT) ? HttpErrorKind::Timeout
                                                                            : HttpErrorKind::NetworkError;
                    meta.detail = "WinHttpReadData failed";
                    return meta;
                }
                if (bytesRead == 0u) {
                    available = 0u;
                    break;
                }
                if (bytesRead > maxBodyBytes - meta.bytesReceived) {
                    meta.error = HttpErrorKind::SizeLimitExceeded;
                    meta.detail = "Response body exceeds maximum allowed size";
                    return meta;
                }
                if (!onChunk(std::span<const std::uint8_t>(chunk.data(), bytesRead), meta)) { return meta; }
                meta.bytesReceived += bytesRead;
                if (bytesRead >= available) {
                    available = 0u;
                } else {
                    available -= bytesRead;
                }
            }
        }

        if (exactExpectedSize.has_value() && meta.bytesReceived != *exactExpectedSize) {
            meta.error = HttpErrorKind::SizeLimitExceeded;
            meta.detail = "Downloaded byte count mismatches declared asset size";
            return meta;
        }
        return meta;
    }
}

} // namespace

bool EnableChildSystemDllLockdown(DWORD* outError) noexcept {
    if (outError != nullptr) { *outError = ERROR_SUCCESS; }
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 == nullptr) {
        if (outError != nullptr) { *outError = GetLastError(); }
        return false;
    }
    using SetDefaultDllDirectoriesFn = BOOL(WINAPI*)(DWORD);
    const auto setDefault = ResolveProc<SetDefaultDllDirectoriesFn>(kernel32, "SetDefaultDllDirectories");
    if (setDefault == nullptr) {
        if (outError != nullptr) { *outError = ERROR_PROC_NOT_FOUND; }
        return false;
    }
    if (!setDefault(kLoadLibrarySearchSystem32)) {
        if (outError != nullptr) { *outError = GetLastError(); }
        return false;
    }
    return true;
}

struct Sha256Hasher::Impl {
    BcryptHashHandle hashHandle = nullptr;
    std::vector<std::uint8_t> objectBuffer;
    bool finalized = false;

    ~Impl() { Destroy(); }

    void Destroy() noexcept {
        if (hashHandle != nullptr) {
            BcryptApi& api = GetBcryptApi();
            if (api.destroyHash != nullptr) { api.destroyHash(hashHandle); }
            hashHandle = nullptr;
        }
        finalized = false;
    }
};

Sha256Hasher::Sha256Hasher() noexcept = default;
Sha256Hasher::~Sha256Hasher() = default;
Sha256Hasher::Sha256Hasher(Sha256Hasher&& other) noexcept = default;
Sha256Hasher& Sha256Hasher::operator=(Sha256Hasher&& other) noexcept = default;

bool Sha256Hasher::Init() noexcept {
    BcryptApi& api = GetBcryptApi();
    if (api.sha256Alg == nullptr || api.hashObjectLength == 0u) { return false; }
    try {
        if (!impl_) { impl_ = std::make_unique<Impl>(); }
        impl_->Destroy();
        impl_->objectBuffer.assign(api.hashObjectLength, 0u);
    } catch (...) { return false; }

    BcryptHashHandle handle = nullptr;
    // Flags = 0: strictly forbid BCRYPT_HASH_REUSABLE_FLAG for Win7 SP1 compatibility.
    const NtStatus status = api.createHash(api.sha256Alg, &handle, impl_->objectBuffer.data(),
                                           static_cast<ULONG>(impl_->objectBuffer.size()), nullptr, 0, 0);
    if (status < 0 || handle == nullptr) { return false; }
    impl_->hashHandle = handle;
    impl_->finalized = false;
    return true;
}

bool Sha256Hasher::Update(std::span<const std::uint8_t> data) noexcept {
    if (!impl_ || impl_->hashHandle == nullptr || impl_->finalized) { return false; }
    if (data.empty()) { return true; }
    BcryptApi& api = GetBcryptApi();
    if (api.hashData == nullptr) { return false; }

    std::size_t offset = 0;
    while (offset < data.size()) {
        const std::size_t remaining = data.size() - offset;
        const ULONG chunk = static_cast<ULONG>(
            std::min<std::size_t>(remaining, static_cast<std::size_t>(std::numeric_limits<ULONG>::max())));
        // BCryptHashData takes non-const PUCHAR in its C prototype but does not mutate input bytes.
        const NtStatus status = api.hashData(impl_->hashHandle, const_cast<PUCHAR>(data.data() + offset), chunk, 0);
        if (status < 0) { return false; }
        offset += chunk;
    }
    return true;
}

bool Sha256Hasher::Finalize(std::array<std::uint8_t, 32>& outDigest) noexcept {
    outDigest.fill(0u);
    if (!impl_ || impl_->hashHandle == nullptr || impl_->finalized) { return false; }
    BcryptApi& api = GetBcryptApi();
    if (api.finishHash == nullptr) { return false; }
    const NtStatus status =
        api.finishHash(impl_->hashHandle, outDigest.data(), static_cast<ULONG>(outDigest.size()), 0);
    impl_->finalized = true;
    impl_->Destroy();
    if (status < 0) {
        outDigest.fill(0u);
        return false;
    }
    return true;
}

bool ComputeBufferSha256(std::span<const std::uint8_t> data, std::array<std::uint8_t, 32>& outDigest) noexcept {
    outDigest.fill(0u);
    Sha256Hasher hasher;
    return hasher.Init() && hasher.Update(data) && hasher.Finalize(outDigest);
}

bool ComputeHandleSha256(HANDLE fileHandle, std::array<std::uint8_t, 32>& outDigest, std::uint64_t* outSize) noexcept {
    outDigest.fill(0u);
    if (outSize != nullptr) { *outSize = 0u; }
    if (fileHandle == nullptr || fileHandle == INVALID_HANDLE_VALUE) { return false; }

    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(fileHandle, zero, nullptr, FILE_BEGIN)) { return false; }

    Sha256Hasher hasher;
    if (!hasher.Init()) { return false; }

    std::array<std::uint8_t, 8192> buffer{};
    std::uint64_t total = 0;
    for (;;) {
        DWORD bytesRead = 0;
        if (!ReadFile(fileHandle, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr)) {
            return false;
        }
        if (bytesRead == 0u) { break; }
        if (!hasher.Update(std::span<const std::uint8_t>(buffer.data(), bytesRead))) { return false; }
        total += bytesRead;
    }
    if (!hasher.Finalize(outDigest)) { return false; }
    if (outSize != nullptr) { *outSize = total; }
    return true;
}

bool ComputeFileSha256(const std::filesystem::path& path, std::array<std::uint8_t, 32>& outDigest,
                       std::uint64_t* outSize) noexcept {
    outDigest.fill(0u);
    if (outSize != nullptr) { *outSize = 0u; }
    std::filesystem::path extPath;
    try {
        extPath = ExtendedFilePath(path);
    } catch (...) { return false; }

    HANDLE hFile = CreateFileW(extPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) { return false; }
    struct HandleCloser {
        HANDLE h;
        ~HandleCloser() { CloseHandle(h); }
    } closer{hFile};

    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(hFile, &info)) { return false; }
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0u) { return false; }
    return ComputeHandleSha256(hFile, outDigest, outSize);
}

std::string BytesToLowerHex(std::span<const std::uint8_t> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2u);
    for (const std::uint8_t b : bytes) {
        out.push_back(kHex[b >> 4u]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

bool HexToBytes32(std::string_view hex64, std::array<std::uint8_t, 32>& outBytes) noexcept {
    outBytes.fill(0u);
    if (hex64.size() != 64u) { return false; }
    for (std::size_t i = 0; i < 32u; ++i) {
        const int hi = AsciiHexNibble(static_cast<unsigned char>(hex64[i * 2u]));
        const int lo = AsciiHexNibble(static_cast<unsigned char>(hex64[i * 2u + 1u]));
        if (hi < 0 || lo < 0) {
            outBytes.fill(0u);
            return false;
        }
        outBytes[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool ConstantTimeBytesEqual(std::span<const std::uint8_t> lhs, std::span<const std::uint8_t> rhs) noexcept {
    if (lhs.size() != rhs.size()) { return false; }
    volatile std::uint8_t diff = 0u;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        diff = static_cast<std::uint8_t>(diff | static_cast<std::uint8_t>(lhs[i] ^ rhs[i]));
    }
    return diff == 0u;
}

bool ConstantTimeHexEqual(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size() || lhs.empty()) { return false; }
    volatile unsigned int invalidOrDiff = 0u;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        const int a = AsciiHexNibble(static_cast<unsigned char>(lhs[i]));
        const int b = AsciiHexNibble(static_cast<unsigned char>(rhs[i]));
        const unsigned int invalid = (a < 0 || b < 0) ? 1u : 0u;
        const unsigned int delta = static_cast<unsigned int>(a ^ b);
        invalidOrDiff = invalidOrDiff | invalid | delta;
    }
    return invalidOrDiff == 0u;
}

bool GenerateNonce16(std::array<std::uint8_t, 16>& outNonce) noexcept {
    outNonce.fill(0u);
    BcryptApi& api = GetBcryptApi();
    if (api.genRandom != nullptr) {
        if (api.genRandom(nullptr, outNonce.data(), static_cast<ULONG>(outNonce.size()),
                          kBcryptUseSystemPreferredRng) >= 0) {
            const bool anyNonZero =
                std::any_of(outNonce.begin(), outNonce.end(), [](std::uint8_t b) { return b != 0u; });
            if (anyNonZero) { return true; }
        }
    }

    // Fallback: CoCreateGuid() x 2 hashed (or XOR-folded if BCrypt SHA-256 unavailable).
    GUID g1{};
    GUID g2{};
    if (FAILED(CoCreateGuid(&g1)) || FAILED(CoCreateGuid(&g2))) {
        outNonce.fill(0u);
        return false;
    }
    std::array<std::uint8_t, 32> combined{};
    std::memcpy(combined.data(), &g1, 16u);
    std::memcpy(combined.data() + 16u, &g2, 16u);
    std::array<std::uint8_t, 32> digest{};
    if (ComputeBufferSha256(combined, digest)) {
        std::memcpy(outNonce.data(), digest.data(), 16u);
        return true;
    }
    for (std::size_t i = 0; i < 16u; ++i) { outNonce[i] = static_cast<std::uint8_t>(combined[i] ^ combined[i + 16u]); }
    return true;
}

HttpBufferResponse FetchReleaseMetadata(const TransportOptions& options, std::string_view ifNoneMatch,
                                        const std::atomic<bool>& cancelFlag) {
    HttpBufferResponse response;
    std::string url = BuildApiMetadataUrl();
#ifdef VISPICK_UPDATE_TEST_HOOKS
    if (options.allowLoopbackHttp && !options.apiBaseUrlOverride.empty()) {
        std::string base = options.apiBaseUrlOverride;
        while (!base.empty() && base.back() == '/') { base.pop_back(); }
        url = base + "/repos/1031193940/VisPicker/releases/latest";
    }
#endif
    const auto parsed = ParseApiMetadataUrl(url, BuildUrlPolicy(options));
    if (!parsed.has_value()) {
        response.meta.error = HttpErrorKind::PolicyRejected;
        response.meta.detail = "API metadata URL rejected by policy";
        return response;
    }

    std::wstring headers = L"Accept: application/vnd.github+json\r\n"
                           L"X-GitHub-Api-Version: 2022-11-28\r\n";
    if (!ifNoneMatch.empty() && IsValidEtag(ifNoneMatch)) {
        headers += L"If-None-Match: " + AsciiToWide(ifNoneMatch) + L"\r\n";
    }

    response.meta = ExecuteHttpGet(options, UrlStage::ApiMetadata, *parsed, headers, options.metadataWallTimeoutMs,
                                   kMaxReleaseJsonBytes, std::nullopt, cancelFlag,
                                   [&](std::span<const std::uint8_t> chunk, HttpResponseMeta&) -> bool {
                                       response.body.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
                                       return true;
                                   });
    if (!response.meta.Ok()) { response.body.clear(); }
    return response;
}

HttpBufferResponse FetchCompanionSha256(const TransportOptions& options, SemVer version, std::string_view assetUrl,
                                        const std::atomic<bool>& cancelFlag) {
    HttpBufferResponse response;
    const auto parsed = ParseCompanionSha256Url(assetUrl, version, BuildUrlPolicy(options));
    if (!parsed.has_value()) {
        response.meta.error = HttpErrorKind::PolicyRejected;
        response.meta.detail = "Companion SHA256 URL rejected by Stage 2 policy";
        return response;
    }

    response.meta =
        ExecuteHttpGet(options, UrlStage::AssetEntry, *parsed, L"", options.metadataWallTimeoutMs, kMaxSha256AssetBytes,
                       std::nullopt, cancelFlag, [&](std::span<const std::uint8_t> chunk, HttpResponseMeta&) -> bool {
                           response.body.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
                           return true;
                       });
    if (!response.meta.Ok()) { response.body.clear(); }
    return response;
}

HttpResponseMeta DownloadExecutableToHandle(const TransportOptions& options, SemVer version, std::string_view assetUrl,
                                            std::uint64_t expectedSize, HANDLE outputFile,
                                            const std::atomic<bool>& cancelFlag) {
    HttpResponseMeta meta;
    if (outputFile == nullptr || outputFile == INVALID_HANDLE_VALUE) {
        meta.error = HttpErrorKind::FileWriteError;
        meta.detail = "Invalid output file handle";
        return meta;
    }
    if (expectedSize == 0u || expectedSize > kMaxDownloadExeBytes) {
        meta.error = HttpErrorKind::SizeLimitExceeded;
        meta.detail = "Expected executable size out of range";
        return meta;
    }

    const auto parsed = ParseAssetEntryUrl(assetUrl, version, BuildUrlPolicy(options));
    if (!parsed.has_value()) {
        meta.error = HttpErrorKind::PolicyRejected;
        meta.detail = "Executable download URL rejected by Stage 2 policy";
        return meta;
    }

    std::wstring extraHeaders;
    if (parsed->host == "api.github.com") { extraHeaders = L"Accept: application/octet-stream\r\n"; }

    return ExecuteHttpGet(
        options, UrlStage::AssetEntry, *parsed, extraHeaders, options.downloadWallTimeoutMs, expectedSize, expectedSize,
        cancelFlag, [&](std::span<const std::uint8_t> chunk, HttpResponseMeta& outMeta) -> bool {
            DWORD writeErr = ERROR_SUCCESS;
            if (!WriteAllToFile(outputFile, chunk.data(), static_cast<DWORD>(chunk.size()), writeErr)) {
                outMeta.error = HttpErrorKind::FileWriteError;
                outMeta.win32Error = writeErr;
                outMeta.detail = "WriteFile failed during executable download";
                return false;
            }
            return true;
        });
}

} // namespace vispick::update
