#include "update/UpdateMetadata.h"

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

namespace vispick::update {
namespace {

constexpr std::string_view kApiHost = "api.github.com";
constexpr std::string_view kWebHost = "github.com";
constexpr std::string_view kApiLatestPath = "/repos/1031193940/VisPicker/releases/latest";
constexpr std::string_view kApiAssetPathPrefix = "/repos/1031193940/VisPicker/releases/assets/";
constexpr std::array<std::string_view, 3> kAllowedCdnHosts = {
    "objects.githubusercontent.com",
    "release-assets.githubusercontent.com",
    "github-releases.githubusercontent.com",
};
constexpr std::size_t kMaxStateFileBytes = 16u * 1024u;
constexpr std::size_t kMaxEtagBytes = 256u;

[[nodiscard]] constexpr bool IsAsciiDigit(unsigned char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

[[nodiscard]] constexpr int AsciiHexValue(unsigned char ch) noexcept {
    if (ch >= '0' && ch <= '9') { return static_cast<int>(ch - '0'); }
    if (ch >= 'a' && ch <= 'f') { return 10 + static_cast<int>(ch - 'a'); }
    if (ch >= 'A' && ch <= 'F') { return 10 + static_cast<int>(ch - 'A'); }
    return -1;
}

[[nodiscard]] constexpr char LowerHexDigit(int nibble) noexcept {
    return nibble < 10 ? static_cast<char>('0' + nibble) : static_cast<char>('a' + (nibble - 10));
}

[[nodiscard]] std::optional<std::string> NormalizeHex64(std::string_view text) {
    if (text.size() != 64u) { return std::nullopt; }
    std::string out;
    out.reserve(64u);
    for (const char ch : text) {
        const int value = AsciiHexValue(static_cast<unsigned char>(ch));
        if (value < 0) { return std::nullopt; }
        out.push_back(LowerHexDigit(value));
    }
    return out;
}

[[nodiscard]] std::optional<std::uint64_t> ParseStrictUint64(std::string_view text, bool allowZero) noexcept {
    if (text.empty()) { return std::nullopt; }
    if (text.size() > 1u && text.front() == '0') { return std::nullopt; }
    std::uint64_t value = 0;
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        if (!IsAsciiDigit(byte)) { return std::nullopt; }
        const auto digit = static_cast<std::uint64_t>(byte - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u) { return std::nullopt; }
        value = value * 10u + digit;
    }
    if (!allowZero && value == 0u) { return std::nullopt; }
    return value;
}

[[nodiscard]] std::optional<std::uint16_t> ParseSemVerPart(std::string_view text) noexcept {
    const auto parsed = ParseStrictUint64(text, true);
    if (!parsed.has_value() || *parsed > std::numeric_limits<std::uint16_t>::max()) { return std::nullopt; }
    return static_cast<std::uint16_t>(*parsed);
}

[[nodiscard]] bool IsIpv4OrNumericHost(std::string_view host) noexcept {
    if (host.empty()) { return true; }
    bool allDigitsOrHexPrefix = true;
    std::size_t dotCount = 0;
    bool allLabelsNumeric = true;
    std::size_t pos = 0;
    while (pos < host.size()) {
        const std::size_t dot = host.find('.', pos);
        const std::string_view label = (dot == std::string_view::npos) ? host.substr(pos) : host.substr(pos, dot - pos);
        if (label.empty()) { return true; }
        bool labelAllDigits = true;
        bool labelHex = label.size() > 2u && label[0] == '0' && label[1] == 'x';
        for (std::size_t i = 0; i < label.size(); ++i) {
            const auto ch = static_cast<unsigned char>(label[i]);
            if (!IsAsciiDigit(ch)) { labelAllDigits = false; }
            if (labelHex && i >= 2u && AsciiHexValue(ch) < 0) { labelHex = false; }
        }
        if (!labelAllDigits && !labelHex) { allLabelsNumeric = false; }
        if (dot == std::string_view::npos) { break; }
        ++dotCount;
        pos = dot + 1u;
    }
    if (allLabelsNumeric) { return true; }
    if (dotCount == 0u) {
        for (const char ch : host) {
            if (!IsAsciiDigit(static_cast<unsigned char>(ch))) {
                allDigitsOrHexPrefix = false;
                break;
            }
        }
        if (allDigitsOrHexPrefix) { return true; }
    }
    return false;
}

[[nodiscard]] bool IsValidLowercaseDomainHost(std::string_view host) noexcept {
    if (host.empty() || host.size() > 253u || host.front() == '.' || host.back() == '.') { return false; }
    std::size_t pos = 0;
    while (pos < host.size()) {
        const std::size_t dot = host.find('.', pos);
        const std::string_view label = (dot == std::string_view::npos) ? host.substr(pos) : host.substr(pos, dot - pos);
        if (label.empty() || label.size() > 63u || label.front() == '-' || label.back() == '-') { return false; }
        for (const char ch : label) {
            const auto byte = static_cast<unsigned char>(ch);
            const bool ok = (byte >= 'a' && byte <= 'z') || IsAsciiDigit(byte) || byte == '-';
            if (!ok) { return false; }
        }
        if (dot == std::string_view::npos) { break; }
        pos = dot + 1u;
    }
    return !IsIpv4OrNumericHost(host);
}

[[nodiscard]] bool HasPathTraversalSegment(std::string_view path) noexcept {
    std::size_t pos = 0;
    while (pos < path.size()) {
        const std::size_t slash = path.find('/', pos);
        const std::string_view segment =
            (slash == std::string_view::npos) ? path.substr(pos) : path.substr(pos, slash - pos);
        if (segment == "..") { return true; }
        if (slash == std::string_view::npos) { break; }
        pos = slash + 1u;
    }
    return false;
}

struct SplitUrl {
    ParsedUrl parsed;
    std::string_view path;
    bool hasQuery = false;
};

[[nodiscard]] std::optional<SplitUrl> ParseBaseUrl(std::string_view url, const UrlPolicyOptions& options) {
    if (url.empty() || url.size() > kMaxUrlLength) { return std::nullopt; }
    for (const char ch : url) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20u || byte >= 0x7Fu || byte == '\\' || byte == '#') { return std::nullopt; }
    }

    bool isHttps = true;
    std::size_t authorityStart = 0;
    if (url.starts_with("https://")) {
        isHttps = true;
        authorityStart = 8u;
    } else if (options.allowLoopbackHttp && url.starts_with("http://")) {
        isHttps = false;
        authorityStart = 7u;
    } else {
        return std::nullopt;
    }

    const std::size_t pathStart = url.find('/', authorityStart);
    const std::size_t earlyQuery = url.find('?', authorityStart);
    if (pathStart == std::string_view::npos || (earlyQuery != std::string_view::npos && earlyQuery < pathStart)) {
        return std::nullopt;
    }
    const std::string_view authority = url.substr(authorityStart, pathStart - authorityStart);
    if (authority.empty() || authority.find('@') != std::string_view::npos ||
        authority.find('%') != std::string_view::npos) {
        return std::nullopt;
    }

    const std::size_t colon = authority.find(':');
    std::string_view host = authority;
    std::uint16_t port = isHttps ? 443u : 80u;
    if (colon != std::string_view::npos) {
        if (authority.find(':', colon + 1u) != std::string_view::npos) { return std::nullopt; }
        host = authority.substr(0u, colon);
        const std::string_view portText = authority.substr(colon + 1u);
        const auto parsedPort = ParseStrictUint64(portText, false);
        if (!parsedPort.has_value() || *parsedPort > 65535u) { return std::nullopt; }
        port = static_cast<std::uint16_t>(*parsedPort);
    }

    if (isHttps) {
        if (port != 443u || !IsValidLowercaseDomainHost(host)) { return std::nullopt; }
    } else {
        if (host != "127.0.0.1" && host != "localhost") { return std::nullopt; }
    }

    const std::string_view pathAndQuery = url.substr(pathStart);
    const std::size_t queryPos = pathAndQuery.find('?');
    const std::string_view path =
        (queryPos == std::string_view::npos) ? pathAndQuery : pathAndQuery.substr(0u, queryPos);
    if (path.empty() || path.front() != '/' || HasPathTraversalSegment(path)) { return std::nullopt; }

    SplitUrl result;
    result.parsed.host = std::string(host);
    result.parsed.pathAndQuery = std::string(pathAndQuery);
    result.parsed.port = port;
    result.parsed.isHttps = isHttps;
    result.path = path;
    result.hasQuery = (queryPos != std::string_view::npos);
    return result;
}

[[nodiscard]] bool IsApiAssetPath(std::string_view path, std::uint64_t* assetIdOut = nullptr) noexcept {
    if (!path.starts_with(kApiAssetPathPrefix)) { return false; }
    const std::string_view idPart = path.substr(kApiAssetPathPrefix.size());
    const auto id = ParseStrictUint64(idPart, false);
    if (!id.has_value()) { return false; }
    if (assetIdOut != nullptr) { *assetIdOut = *id; }
    return true;
}

[[nodiscard]] bool IsAllowedCdnHost(std::string_view host) noexcept {
    return std::any_of(kAllowedCdnHosts.begin(), kAllowedCdnHosts.end(),
                       [host](std::string_view allowed) { return host == allowed; });
}

[[nodiscard]] std::optional<ParsedUrl> ParseStage2AssetUrlImpl(std::string_view url, std::string_view expectedWebPath,
                                                               const UrlPolicyOptions& options) {
    const auto split = ParseBaseUrl(url, options);
    if (!split.has_value() || split->hasQuery) { return std::nullopt; }
    if (!split->parsed.isHttps) {
        if (split->path == expectedWebPath || IsApiAssetPath(split->path)) { return split->parsed; }
        return std::nullopt;
    }
    if (split->parsed.host == kWebHost && split->path == expectedWebPath) { return split->parsed; }
    if (split->parsed.host == kApiHost && IsApiAssetPath(split->path)) { return split->parsed; }
    return std::nullopt;
}

[[nodiscard]] bool AppendUtf8CodePoint(std::string* out, std::uint32_t codePoint, std::size_t maxBytes) {
    if (codePoint == 0u || codePoint > 0x10FFFFu || (codePoint >= 0xD800u && codePoint <= 0xDFFFu)) { return false; }
    std::array<char, 4> encoded{};
    std::size_t length = 0;
    if (codePoint <= 0x7Fu) {
        encoded[0] = static_cast<char>(codePoint);
        length = 1u;
    } else if (codePoint <= 0x7FFu) {
        encoded[0] = static_cast<char>(0xC0u | (codePoint >> 6u));
        encoded[1] = static_cast<char>(0x80u | (codePoint & 0x3Fu));
        length = 2u;
    } else if (codePoint <= 0xFFFFu) {
        encoded[0] = static_cast<char>(0xE0u | (codePoint >> 12u));
        encoded[1] = static_cast<char>(0x80u | ((codePoint >> 6u) & 0x3Fu));
        encoded[2] = static_cast<char>(0x80u | (codePoint & 0x3Fu));
        length = 3u;
    } else {
        encoded[0] = static_cast<char>(0xF0u | (codePoint >> 18u));
        encoded[1] = static_cast<char>(0x80u | ((codePoint >> 12u) & 0x3Fu));
        encoded[2] = static_cast<char>(0x80u | ((codePoint >> 6u) & 0x3Fu));
        encoded[3] = static_cast<char>(0x80u | (codePoint & 0x3Fu));
        length = 4u;
    }
    if (out != nullptr) {
        if (out->size() > maxBytes || length > maxBytes - out->size()) { return false; }
        out->append(encoded.data(), length);
    }
    return true;
}

[[nodiscard]] bool DecodeUtf8Sequence(std::string_view input, std::size_t& pos, std::string* out,
                                      std::size_t maxBytes) {
    const auto b0 = static_cast<unsigned char>(input[pos]);
    std::size_t length = 0;
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        length = 2u;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
        length = 3u;
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
        length = 4u;
    } else {
        return false;
    }
    if (length > input.size() - pos) { return false; }
    const auto b1 = static_cast<unsigned char>(input[pos + 1u]);
    if ((b1 & 0xC0u) != 0x80u) { return false; }
    if (b0 == 0xE0u && b1 < 0xA0u) { return false; }
    if (b0 == 0xEDu && b1 > 0x9Fu) { return false; }
    if (b0 == 0xF0u && b1 < 0x90u) { return false; }
    if (b0 == 0xF4u && b1 > 0x8Fu) { return false; }
    if (length >= 3u) {
        const auto b2 = static_cast<unsigned char>(input[pos + 2u]);
        if ((b2 & 0xC0u) != 0x80u) { return false; }
    }
    if (length == 4u) {
        const auto b3 = static_cast<unsigned char>(input[pos + 3u]);
        if ((b3 & 0xC0u) != 0x80u) { return false; }
    }
    if (out != nullptr) {
        if (out->size() > maxBytes || length > maxBytes - out->size()) { return false; }
        out->append(input.data() + pos, length);
    }
    pos += length;
    return true;
}

struct ParsedAssetRaw {
    std::uint32_t seenMask = 0;
    std::uint64_t id = 0;
    std::string name;
    std::uint64_t size = 0;
    std::string state;
    std::string url;
    std::string browserDownloadUrl;
    std::optional<std::string> digest;
};

struct ParsedReleaseRaw {
    std::uint32_t seenMask = 0;
    std::string tagName;
    bool draft = false;
    bool prerelease = false;
    std::string body;
    std::vector<ParsedAssetRaw> assets;
};

constexpr std::uint32_t kRootTagNameBit = 1u << 0u;
constexpr std::uint32_t kRootDraftBit = 1u << 1u;
constexpr std::uint32_t kRootPrereleaseBit = 1u << 2u;
constexpr std::uint32_t kRootBodyBit = 1u << 3u;
constexpr std::uint32_t kRootAssetsBit = 1u << 4u;

constexpr std::uint32_t kAssetIdBit = 1u << 0u;
constexpr std::uint32_t kAssetNameBit = 1u << 1u;
constexpr std::uint32_t kAssetSizeBit = 1u << 2u;
constexpr std::uint32_t kAssetStateBit = 1u << 3u;
constexpr std::uint32_t kAssetUrlBit = 1u << 4u;
constexpr std::uint32_t kAssetBrowserUrlBit = 1u << 5u;
constexpr std::uint32_t kAssetDigestBit = 1u << 6u;

class RestrictedJsonParser {
public:
    explicit RestrictedJsonParser(std::string_view input) : input_(input) {}

    [[nodiscard]] ReleaseParseError Error() const noexcept { return error_; }
    [[nodiscard]] const std::string& Message() const noexcept { return message_; }

    [[nodiscard]] bool ParseRoot(ParsedReleaseRaw& out) {
        if (input_.size() > kMaxReleaseJsonBytes) { return Fail(ReleaseParseError::PayloadTooLarge, "JSON > 2 MiB"); }
        SkipWs();
        if (!Consume('{')) { return Fail(ReleaseParseError::InvalidJson, "Expected root JSON object"); }
        SkipWs();
        if (Consume('}')) {
            SkipWs();
            return pos_ == input_.size() ? true : Fail(ReleaseParseError::InvalidJson, "Trailing bytes after JSON");
        }
        while (true) {
            std::string key;
            if (!ParseString(&key, 256u, ReleaseParseError::InvalidJson)) { return false; }
            SkipWs();
            if (!Consume(':')) { return Fail(ReleaseParseError::InvalidJson, "Expected ':' after object key"); }
            SkipWs();
            if (!ParseRootField(key, out)) { return false; }
            SkipWs();
            if (Consume(',')) {
                SkipWs();
                continue;
            }
            if (Consume('}')) { break; }
            return Fail(ReleaseParseError::InvalidJson, "Expected ',' or '}' in root object");
        }
        SkipWs();
        if (pos_ != input_.size()) { return Fail(ReleaseParseError::InvalidJson, "Trailing non-whitespace bytes"); }
        return true;
    }

private:
    bool Fail(ReleaseParseError code, std::string_view msg) {
        if (error_ == ReleaseParseError::None) {
            error_ = code;
            message_ = std::string(msg);
        }
        return false;
    }

    void SkipWs() noexcept {
        while (pos_ < input_.size()) {
            const char ch = input_[pos_];
            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    [[nodiscard]] bool Consume(char expected) noexcept {
        if (pos_ < input_.size() && input_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ConsumeLiteral(std::string_view literal) noexcept {
        if (literal.size() <= input_.size() - pos_ && input_.substr(pos_, literal.size()) == literal) {
            pos_ += literal.size();
            return true;
        }
        return false;
    }

    [[nodiscard]] std::optional<std::uint16_t> ParseHex4() noexcept {
        if (4u > input_.size() - pos_) { return std::nullopt; }
        std::uint16_t value = 0;
        for (std::size_t i = 0; i < 4u; ++i) {
            const int digit = AsciiHexValue(static_cast<unsigned char>(input_[pos_ + i]));
            if (digit < 0) { return std::nullopt; }
            value = static_cast<std::uint16_t>((value << 4u) | static_cast<std::uint16_t>(digit));
        }
        pos_ += 4u;
        return value;
    }

    [[nodiscard]] bool ParseString(std::string* out, std::size_t maxBytes, ReleaseParseError lengthError) {
        if (!Consume('"')) { return Fail(ReleaseParseError::InvalidJson, "Expected JSON string"); }
        if (out != nullptr) { out->clear(); }
        while (pos_ < input_.size()) {
            const auto byte = static_cast<unsigned char>(input_[pos_]);
            if (byte == '"') {
                ++pos_;
                return true;
            }
            if (byte < 0x20u) { return Fail(ReleaseParseError::InvalidJson, "Unescaped control char in JSON string"); }
            if (byte == '\\') {
                ++pos_;
                if (pos_ >= input_.size()) { return Fail(ReleaseParseError::InvalidJson, "Truncated escape"); }
                const char esc = input_[pos_++];
                char decoded = 0;
                switch (esc) {
                case '"':
                    decoded = '"';
                    break;
                case '\\':
                    decoded = '\\';
                    break;
                case '/':
                    decoded = '/';
                    break;
                case 'b':
                    decoded = '\b';
                    break;
                case 'f':
                    decoded = '\f';
                    break;
                case 'n':
                    decoded = '\n';
                    break;
                case 'r':
                    decoded = '\r';
                    break;
                case 't':
                    decoded = '\t';
                    break;
                case 'u': {
                    const auto first = ParseHex4();
                    if (!first.has_value()) { return Fail(ReleaseParseError::InvalidJson, "Invalid \\uXXXX escape"); }
                    if (*first == 0u) { return Fail(ReleaseParseError::InvalidJson, "\\u0000 is forbidden"); }
                    std::uint32_t codePoint = *first;
                    if (*first >= 0xDC00u && *first <= 0xDFFFu) {
                        return Fail(ReleaseParseError::InvalidJson, "Lone low surrogate");
                    }
                    if (*first >= 0xD800u && *first <= 0xDBFFu) {
                        if (!ConsumeLiteral("\\u")) {
                            return Fail(ReleaseParseError::InvalidJson, "Lone high surrogate");
                        }
                        const auto second = ParseHex4();
                        if (!second.has_value() || *second < 0xDC00u || *second > 0xDFFFu) {
                            return Fail(ReleaseParseError::InvalidJson, "Invalid surrogate pair");
                        }
                        codePoint = 0x10000u + (static_cast<std::uint32_t>(*first - 0xD800u) << 10u) +
                                    static_cast<std::uint32_t>(*second - 0xDC00u);
                    }
                    if (!AppendUtf8CodePoint(out, codePoint, maxBytes)) {
                        return Fail(lengthError, "String exceeds maximum allowed size");
                    }
                    continue;
                }
                default:
                    return Fail(ReleaseParseError::InvalidJson, "Unknown JSON escape");
                }
                if (out != nullptr) {
                    if (out->size() >= maxBytes) { return Fail(lengthError, "String exceeds maximum allowed size"); }
                    out->push_back(decoded);
                }
                continue;
            }
            if (byte < 0x80u) {
                ++pos_;
                if (out != nullptr) {
                    if (out->size() >= maxBytes) { return Fail(lengthError, "String exceeds maximum allowed size"); }
                    out->push_back(static_cast<char>(byte));
                }
            } else {
                const std::size_t before = pos_;
                if (!DecodeUtf8Sequence(input_, pos_, out, maxBytes)) {
                    if (pos_ == before && out != nullptr && out->size() >= maxBytes) {
                        return Fail(lengthError, "String exceeds maximum allowed size");
                    }
                    if (pos_ == before) {
                        std::size_t probe = before;
                        if (DecodeUtf8Sequence(input_, probe, nullptr, maxBytes)) {
                            return Fail(lengthError, "String exceeds maximum allowed size");
                        }
                    }
                    return Fail(ReleaseParseError::InvalidJson, "Invalid UTF-8 in JSON string");
                }
            }
        }
        return Fail(ReleaseParseError::InvalidJson, "Unterminated JSON string");
    }

    [[nodiscard]] bool ParseBool(bool& out) {
        if (ConsumeLiteral("true")) {
            out = true;
            return true;
        }
        if (ConsumeLiteral("false")) {
            out = false;
            return true;
        }
        return Fail(ReleaseParseError::InvalidFieldType, "Expected boolean");
    }

    [[nodiscard]] bool ParseUint64Field(std::uint64_t& out) {
        const std::size_t start = pos_;
        if (!SkipNumber()) { return Fail(ReleaseParseError::InvalidFieldType, "Expected unsigned integer"); }
        const auto parsed = ParseStrictUint64(input_.substr(start, pos_ - start), true);
        if (!parsed.has_value()) { return Fail(ReleaseParseError::InvalidFieldType, "Expected non-negative integer"); }
        out = *parsed;
        return true;
    }

    [[nodiscard]] bool SkipNumber() noexcept {
        if (pos_ >= input_.size()) { return false; }
        if (input_[pos_] == '-') { ++pos_; }
        if (pos_ >= input_.size()) { return false; }
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            ++pos_;
            while (pos_ < input_.size() && IsAsciiDigit(static_cast<unsigned char>(input_[pos_]))) { ++pos_; }
        } else {
            return false;
        }
        if (pos_ < input_.size() && input_[pos_] == '.') {
            ++pos_;
            if (pos_ >= input_.size() || !IsAsciiDigit(static_cast<unsigned char>(input_[pos_]))) { return false; }
            while (pos_ < input_.size() && IsAsciiDigit(static_cast<unsigned char>(input_[pos_]))) { ++pos_; }
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) { ++pos_; }
            if (pos_ >= input_.size() || !IsAsciiDigit(static_cast<unsigned char>(input_[pos_]))) { return false; }
            while (pos_ < input_.size() && IsAsciiDigit(static_cast<unsigned char>(input_[pos_]))) { ++pos_; }
        }
        return true;
    }

    [[nodiscard]] bool SkipValue(std::size_t baseDepth) {
        enum class FrameKind { Object, Array };
        std::array<FrameKind, kMaxJsonDepth> stack{};
        std::size_t stackSize = 0;

        auto parsePrimitiveOrEnter = [&]() -> bool {
            SkipWs();
            if (pos_ >= input_.size()) { return Fail(ReleaseParseError::InvalidJson, "Unexpected EOF"); }
            const char ch = input_[pos_];
            if (ch == '{' || ch == '[') {
                if (stackSize >= stack.size() || baseDepth + stackSize + 1u > kMaxJsonDepth) {
                    return Fail(ReleaseParseError::NestingTooDeep, "JSON nesting exceeds 16");
                }
                ++pos_;
                stack[stackSize++] = (ch == '{') ? FrameKind::Object : FrameKind::Array;
                return true;
            }
            if (ch == '"') { return ParseString(nullptr, kMaxReleaseJsonBytes, ReleaseParseError::InvalidJson); }
            if (ch == 't') { return ConsumeLiteral("true") || Fail(ReleaseParseError::InvalidJson, "Invalid literal"); }
            if (ch == 'f') {
                return ConsumeLiteral("false") || Fail(ReleaseParseError::InvalidJson, "Invalid literal");
            }
            if (ch == 'n') { return ConsumeLiteral("null") || Fail(ReleaseParseError::InvalidJson, "Invalid literal"); }
            if (ch == '-' || IsAsciiDigit(static_cast<unsigned char>(ch))) {
                return SkipNumber() || Fail(ReleaseParseError::InvalidJson, "Invalid number");
            }
            return Fail(ReleaseParseError::InvalidJson, "Unexpected token");
        };

        if (!parsePrimitiveOrEnter()) { return false; }
        while (stackSize > 0u) {
            SkipWs();
            const FrameKind top = stack[stackSize - 1u];
            if (top == FrameKind::Object) {
                if (Consume('}')) {
                    --stackSize;
                } else {
                    if (!ParseString(nullptr, kMaxReleaseJsonBytes, ReleaseParseError::InvalidJson)) { return false; }
                    SkipWs();
                    if (!Consume(':')) { return Fail(ReleaseParseError::InvalidJson, "Expected ':'"); }
                    const std::size_t depthBefore = stackSize;
                    if (!parsePrimitiveOrEnter()) { return false; }
                    if (stackSize > depthBefore) { continue; }
                }
            } else {
                if (Consume(']')) {
                    --stackSize;
                } else {
                    const std::size_t depthBefore = stackSize;
                    if (!parsePrimitiveOrEnter()) { return false; }
                    if (stackSize > depthBefore) { continue; }
                }
            }
            while (stackSize > 0u) {
                SkipWs();
                const FrameKind parent = stack[stackSize - 1u];
                if (Consume(',')) {
                    SkipWs();
                    if (parent == FrameKind::Object) {
                        if (!ParseString(nullptr, kMaxReleaseJsonBytes, ReleaseParseError::InvalidJson)) {
                            return false;
                        }
                        SkipWs();
                        if (!Consume(':')) { return Fail(ReleaseParseError::InvalidJson, "Expected ':'"); }
                    }
                    const std::size_t depthBefore = stackSize;
                    if (!parsePrimitiveOrEnter()) { return false; }
                    if (stackSize > depthBefore) { break; }
                    continue;
                }
                const char closer = (parent == FrameKind::Object) ? '}' : ']';
                if (!Consume(closer)) { return Fail(ReleaseParseError::InvalidJson, "Expected closing delimiter"); }
                --stackSize;
            }
        }
        return true;
    }

    [[nodiscard]] bool MarkBit(std::uint32_t& mask, std::uint32_t bit, std::string_view keyName) {
        if ((mask & bit) != 0u) { return Fail(ReleaseParseError::DuplicateKey, keyName); }
        mask |= bit;
        return true;
    }

    [[nodiscard]] bool ParseRootField(std::string_view key, ParsedReleaseRaw& out) {
        if (key == "tag_name") {
            if (!MarkBit(out.seenMask, kRootTagNameBit, "Duplicate tag_name")) { return false; }
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                return Fail(ReleaseParseError::InvalidFieldType, "Expected string tag_name");
            }
            return ParseString(&out.tagName, 128u, ReleaseParseError::InvalidVersionTag);
        }
        if (key == "draft") { return MarkBit(out.seenMask, kRootDraftBit, "Duplicate draft") && ParseBool(out.draft); }
        if (key == "prerelease") {
            return MarkBit(out.seenMask, kRootPrereleaseBit, "Duplicate prerelease") && ParseBool(out.prerelease);
        }
        if (key == "body") {
            if (!MarkBit(out.seenMask, kRootBodyBit, "Duplicate body")) { return false; }
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                return Fail(ReleaseParseError::InvalidFieldType, "Expected string body");
            }
            return ParseString(&out.body, kMaxReleaseBodyBytes, ReleaseParseError::BodyTooLarge);
        }
        if (key == "assets") {
            return MarkBit(out.seenMask, kRootAssetsBit, "Duplicate assets") && ParseAssetsArray(out.assets);
        }
        return SkipValue(1u);
    }

    [[nodiscard]] bool ParseAssetsArray(std::vector<ParsedAssetRaw>& assets) {
        if (!Consume('[')) { return Fail(ReleaseParseError::InvalidFieldType, "Expected assets array"); }
        SkipWs();
        if (Consume(']')) { return true; }
        while (true) {
            if (assets.size() >= kMaxReleaseAssets) {
                return Fail(ReleaseParseError::TooManyAssets, "assets[] exceeds 64 entries");
            }
            ParsedAssetRaw asset;
            if (!ParseAssetObject(asset)) { return false; }
            assets.push_back(std::move(asset));
            SkipWs();
            if (Consume(',')) {
                SkipWs();
                continue;
            }
            if (Consume(']')) { return true; }
            return Fail(ReleaseParseError::InvalidJson, "Expected ',' or ']' in assets array");
        }
    }

    [[nodiscard]] bool ParseAssetObject(ParsedAssetRaw& asset) {
        if (!Consume('{')) { return Fail(ReleaseParseError::InvalidFieldType, "Expected asset object"); }
        SkipWs();
        if (Consume('}')) { return true; }
        while (true) {
            std::string key;
            if (!ParseString(&key, 256u, ReleaseParseError::InvalidJson)) { return false; }
            SkipWs();
            if (!Consume(':')) { return Fail(ReleaseParseError::InvalidJson, "Expected ':' in asset object"); }
            SkipWs();
            if (!ParseAssetField(key, asset)) { return false; }
            SkipWs();
            if (Consume(',')) {
                SkipWs();
                continue;
            }
            if (Consume('}')) { return true; }
            return Fail(ReleaseParseError::InvalidJson, "Expected ',' or '}' in asset object");
        }
    }

    [[nodiscard]] bool ParseAssetField(std::string_view key, ParsedAssetRaw& asset) {
        if (key == "id") {
            return MarkBit(asset.seenMask, kAssetIdBit, "Duplicate asset.id") && ParseUint64Field(asset.id);
        }
        if (key == "name") {
            if (!MarkBit(asset.seenMask, kAssetNameBit, "Duplicate asset.name")) { return false; }
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                return Fail(ReleaseParseError::InvalidFieldType, "Expected string asset.name");
            }
            return ParseString(&asset.name, 512u, ReleaseParseError::InvalidFieldType);
        }
        if (key == "size") {
            return MarkBit(asset.seenMask, kAssetSizeBit, "Duplicate asset.size") && ParseUint64Field(asset.size);
        }
        if (key == "state") {
            if (!MarkBit(asset.seenMask, kAssetStateBit, "Duplicate asset.state")) { return false; }
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                return Fail(ReleaseParseError::InvalidFieldType, "Expected string asset.state");
            }
            return ParseString(&asset.state, 128u, ReleaseParseError::InvalidFieldType);
        }
        if (key == "url") {
            if (!MarkBit(asset.seenMask, kAssetUrlBit, "Duplicate asset.url")) { return false; }
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                return Fail(ReleaseParseError::InvalidFieldType, "Expected string asset.url");
            }
            return ParseString(&asset.url, kMaxUrlLength, ReleaseParseError::InvalidDownloadUrl);
        }
        if (key == "browser_download_url") {
            if (!MarkBit(asset.seenMask, kAssetBrowserUrlBit, "Duplicate asset.browser_download_url")) { return false; }
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                return Fail(ReleaseParseError::InvalidFieldType, "Expected string asset.browser_download_url");
            }
            return ParseString(&asset.browserDownloadUrl, kMaxUrlLength, ReleaseParseError::InvalidDownloadUrl);
        }
        if (key == "digest") {
            if (!MarkBit(asset.seenMask, kAssetDigestBit, "Duplicate asset.digest")) { return false; }
            if (ConsumeLiteral("null")) {
                asset.digest = std::nullopt;
                return true;
            }
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                return Fail(ReleaseParseError::InvalidFieldType, "Expected string or null asset.digest");
            }
            std::string value;
            if (!ParseString(&value, 256u, ReleaseParseError::InvalidDigestFormat)) { return false; }
            asset.digest = std::move(value);
            return true;
        }
        return SkipValue(3u);
    }

    std::string_view input_;
    std::size_t pos_ = 0;
    ReleaseParseError error_ = ReleaseParseError::None;
    std::string message_;
};

[[nodiscard]] std::optional<std::string> NormalizeStrictLines(std::string_view text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '\0') { return std::nullopt; }
        if (ch == '\r') {
            if (i + 1u >= text.size() || text[i + 1u] != '\n') { return std::nullopt; }
            normalized.push_back('\n');
            ++i;
        } else {
            normalized.push_back(ch);
        }
    }
    return normalized;
}

struct BodyAttachmentInfo {
    std::uint64_t size = 0;
    std::string sha256Lower;
};

[[nodiscard]] ReleaseParseResult ParseReleaseBodyAttachment(std::string_view rawBody, SemVer version,
                                                            BodyAttachmentInfo& out) {
    const auto normalized = NormalizeStrictLines(rawBody);
    if (!normalized.has_value()) {
        return {ReleaseParseError::InvalidBodyEncoding, "Body contains lone CR or NUL", std::nullopt};
    }

    constexpr std::string_view kSectionHeading = "## 本次发布附件";
    constexpr std::string_view kFilePrefix = "文件：";
    constexpr std::string_view kSizePrefix = "大小：";
    constexpr std::string_view kSizeSuffix = " 字节。";
    constexpr std::string_view kShaPrefix = "SHA256：`";

    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start <= normalized->size()) {
        const std::size_t nl = normalized->find('\n', start);
        if (nl == std::string::npos) {
            lines.push_back(std::string_view(*normalized).substr(start));
            break;
        }
        lines.push_back(std::string_view(*normalized).substr(start, nl - start));
        start = nl + 1u;
    }

    std::size_t headingIndex = 0;
    std::size_t headingCount = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i] == kSectionHeading) {
            headingIndex = i;
            ++headingCount;
        }
    }
    if (headingCount == 0u) {
        return {ReleaseParseError::MissingAttachmentSection, "Missing attachment section", std::nullopt};
    }
    if (headingCount > 1u) {
        return {ReleaseParseError::DuplicateAttachmentSection, "Duplicate attachment section", std::nullopt};
    }

    const std::string expectedFileLine = "文件：`" + BuildExpectedExeFilename(version) + "`（Windows x64）";
    std::size_t fileMatches = 0;
    std::size_t sizeMatches = 0;
    std::size_t shaMatches = 0;
    std::uint64_t parsedSize = 0;
    std::string parsedSha;

    for (std::size_t i = headingIndex + 1u; i < lines.size(); ++i) {
        const std::string_view line = lines[i];
        if (!line.empty() && line.front() == '#') { break; }
        if (line.starts_with(kFilePrefix)) {
            if (line != expectedFileLine) {
                return {ReleaseParseError::InvalidAttachmentSection, "Unexpected file line", std::nullopt};
            }
            ++fileMatches;
        } else if (line.starts_with(kSizePrefix)) {
            if (line.size() <= kSizePrefix.size() + kSizeSuffix.size() || !line.ends_with(kSizeSuffix)) {
                return {ReleaseParseError::InvalidAttachmentSection, "Malformed size line", std::nullopt};
            }
            const std::string_view digits =
                line.substr(kSizePrefix.size(), line.size() - kSizePrefix.size() - kSizeSuffix.size());
            const auto value = ParseStrictUint64(digits, false);
            if (!value.has_value()) {
                return {ReleaseParseError::InvalidAttachmentSection, "Invalid byte size in body", std::nullopt};
            }
            parsedSize = *value;
            ++sizeMatches;
        } else if (line.starts_with("SHA256：")) {
            if (!line.starts_with(kShaPrefix) || !line.ends_with("`") || line.size() != kShaPrefix.size() + 64u + 1u) {
                return {ReleaseParseError::InvalidAttachmentSection, "Malformed SHA256 line", std::nullopt};
            }
            const auto hex = NormalizeHex64(line.substr(kShaPrefix.size(), 64u));
            if (!hex.has_value()) {
                return {ReleaseParseError::InvalidAttachmentSection, "Invalid SHA256 hex in body", std::nullopt};
            }
            parsedSha = *hex;
            ++shaMatches;
        }
    }

    if (fileMatches != 1u || sizeMatches != 1u || shaMatches != 1u) {
        return {ReleaseParseError::InvalidAttachmentSection, "Attachment section fields must each appear once",
                std::nullopt};
    }

    out.size = parsedSize;
    out.sha256Lower = std::move(parsedSha);
    return {};
}

[[nodiscard]] bool ValidateAssetApiUrlAndId(const ParsedAssetRaw& raw, const UrlPolicyOptions& urlOptions) {
    if ((raw.seenMask & kAssetIdBit) != 0u && raw.id == 0u) { return false; }
    if ((raw.seenMask & kAssetUrlBit) == 0u) { return true; }
    const auto split = ParseBaseUrl(raw.url, urlOptions);
    if (!split.has_value() || split->hasQuery) { return false; }
    if (split->parsed.isHttps && split->parsed.host != kApiHost) { return false; }
    std::uint64_t pathAssetId = 0;
    if (!IsApiAssetPath(split->path, &pathAssetId)) { return false; }
    if ((raw.seenMask & kAssetIdBit) != 0u && pathAssetId != raw.id) { return false; }
    return true;
}

[[nodiscard]] bool ValidateBrowserDownloadUrlStrict(std::string_view url, std::string_view canonicalHttpsUrl,
                                                    std::string_view expectedWebPath,
                                                    const UrlPolicyOptions& urlOptions) {
    if (url == canonicalHttpsUrl) { return true; }
    if (!urlOptions.allowLoopbackHttp) { return false; }
    const auto split = ParseBaseUrl(url, urlOptions);
    return split.has_value() && !split->parsed.isHttps && !split->hasQuery && split->path == expectedWebPath;
}

[[nodiscard]] std::int64_t CheckedAddTime(std::int64_t base, std::int64_t delta) noexcept {
    if (delta <= 0) { return base; }
    if (base > std::numeric_limits<std::int64_t>::max() - delta) { return std::numeric_limits<std::int64_t>::max(); }
    return base + delta;
}

} // namespace

std::string SemVer::Format() const {
    return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
}

std::wstring SemVer::FormatWide() const {
    return std::to_wstring(major) + L"." + std::to_wstring(minor) + L"." + std::to_wstring(patch);
}

std::string SemVer::FormatTag() const {
    return "v" + Format();
}

std::optional<SemVer> ParseVersion(std::string_view text) noexcept {
    const std::size_t dot1 = text.find('.');
    if (dot1 == std::string_view::npos) { return std::nullopt; }
    const std::size_t dot2 = text.find('.', dot1 + 1u);
    if (dot2 == std::string_view::npos || text.find('.', dot2 + 1u) != std::string_view::npos) { return std::nullopt; }
    const auto major = ParseSemVerPart(text.substr(0u, dot1));
    const auto minor = ParseSemVerPart(text.substr(dot1 + 1u, dot2 - dot1 - 1u));
    const auto patch = ParseSemVerPart(text.substr(dot2 + 1u));
    if (!major.has_value() || !minor.has_value() || !patch.has_value()) { return std::nullopt; }
    return SemVer{*major, *minor, *patch};
}

std::optional<SemVer> ParseReleaseTag(std::string_view tag) noexcept {
    if (tag.size() < 2u || tag.front() != 'v') { return std::nullopt; }
    return ParseVersion(tag.substr(1u));
}

std::string BuildApiMetadataUrl() {
    return "https://" + std::string(kApiHost) + std::string(kApiLatestPath);
}

std::string BuildExpectedExeFilename(SemVer version) {
    return "VisPick_" + version.Format() + ".exe";
}

std::string BuildExpectedSha256Filename(SemVer version) {
    return BuildExpectedExeFilename(version) + ".sha256";
}

std::string BuildExpectedDownloadUrl(SemVer version) {
    return "https://" + std::string(kWebHost) + "/" + std::string(kRepoOwner) + "/" + std::string(kRepoName) +
           "/releases/download/" + version.FormatTag() + "/" + BuildExpectedExeFilename(version);
}

std::string BuildExpectedCompanionSha256Url(SemVer version) {
    return BuildExpectedDownloadUrl(version) + ".sha256";
}

std::optional<ParsedUrl> ParseApiMetadataUrl(std::string_view url, const UrlPolicyOptions& options) {
    const auto split = ParseBaseUrl(url, options);
    if (!split.has_value() || split->hasQuery || split->path != kApiLatestPath) { return std::nullopt; }
    if (split->parsed.isHttps && split->parsed.host != kApiHost) { return std::nullopt; }
    return split->parsed;
}

std::optional<ParsedUrl> ParseAssetEntryUrl(std::string_view url, SemVer version, const UrlPolicyOptions& options) {
    const std::string expectedWebPath = "/" + std::string(kRepoOwner) + "/" + std::string(kRepoName) +
                                        "/releases/download/" + version.FormatTag() + "/" +
                                        BuildExpectedExeFilename(version);
    return ParseStage2AssetUrlImpl(url, expectedWebPath, options);
}

std::optional<ParsedUrl> ParseCompanionSha256Url(std::string_view url, SemVer version,
                                                 const UrlPolicyOptions& options) {
    const std::string expectedWebPath = "/" + std::string(kRepoOwner) + "/" + std::string(kRepoName) +
                                        "/releases/download/" + version.FormatTag() + "/" +
                                        BuildExpectedSha256Filename(version);
    return ParseStage2AssetUrlImpl(url, expectedWebPath, options);
}

std::optional<ParsedUrl> ParseCdnRedirectUrl(std::string_view url, const UrlPolicyOptions& options) {
    const auto split = ParseBaseUrl(url, options);
    if (!split.has_value()) { return std::nullopt; }
    if (split->parsed.isHttps && !IsAllowedCdnHost(split->parsed.host)) { return std::nullopt; }
    return split->parsed;
}

std::optional<ParsedUrl> ValidateRedirect(UrlStage currentStage, std::size_t redirectsCompleted,
                                          std::string_view locationUrl, const UrlPolicyOptions& options) {
    if (currentStage == UrlStage::ApiMetadata || redirectsCompleted >= kMaxCdnRedirects) { return std::nullopt; }
    return ParseCdnRedirectUrl(locationUrl, options);
}

ReleaseParseResult ParseLatestReleaseJson(std::string_view jsonBytes, const UrlPolicyOptions& urlOptions) {
    ParsedReleaseRaw raw;
    RestrictedJsonParser parser(jsonBytes);
    if (!parser.ParseRoot(raw)) { return {parser.Error(), parser.Message(), std::nullopt}; }

    constexpr std::uint32_t kRequiredRoot =
        kRootTagNameBit | kRootDraftBit | kRootPrereleaseBit | kRootBodyBit | kRootAssetsBit;
    if ((raw.seenMask & kRequiredRoot) != kRequiredRoot) {
        return {ReleaseParseError::MissingRequiredField, "Missing required release root field", std::nullopt};
    }
    if (raw.draft || raw.prerelease) {
        return {ReleaseParseError::DraftOrPrerelease, "Draft and prerelease releases are rejected", std::nullopt};
    }

    const auto version = ParseReleaseTag(raw.tagName);
    if (!version.has_value()) {
        return {ReleaseParseError::InvalidVersionTag, "Invalid release tag_name", std::nullopt};
    }

    BodyAttachmentInfo bodyInfo;
    if (const auto bodyResult = ParseReleaseBodyAttachment(raw.body, *version, bodyInfo);
        bodyResult.error != ReleaseParseError::None) {
        return bodyResult;
    }
    if (bodyInfo.size == 0u || bodyInfo.size > kMaxDownloadExeBytes) {
        return {ReleaseParseError::SizeOutOfRange, "Body declared size exceeds 8 MiB limit", std::nullopt};
    }

    const std::string expectedExeName = BuildExpectedExeFilename(*version);
    const std::string expectedShaName = BuildExpectedSha256Filename(*version);
    const std::string expectedWebPath = "/" + std::string(kRepoOwner) + "/" + std::string(kRepoName) +
                                        "/releases/download/" + version->FormatTag() + "/" + expectedExeName;
    const std::string expectedShaWebPath = expectedWebPath + ".sha256";
    const std::string canonicalExeUrl = BuildExpectedDownloadUrl(*version);
    const std::string canonicalShaUrl = BuildExpectedCompanionSha256Url(*version);

    const ParsedAssetRaw* exeRaw = nullptr;
    const ParsedAssetRaw* companionRaw = nullptr;
    for (const auto& asset : raw.assets) {
        if ((asset.seenMask & kAssetNameBit) == 0u) { continue; }
        if (asset.name == expectedExeName) {
            if (exeRaw != nullptr) {
                return {ReleaseParseError::DuplicateExeAsset, "Duplicate target executable asset", std::nullopt};
            }
            exeRaw = &asset;
        } else if (asset.name == expectedShaName) {
            if (companionRaw != nullptr) {
                return {ReleaseParseError::InvalidCompanionAsset, "Duplicate companion sha256 asset", std::nullopt};
            }
            companionRaw = &asset;
        }
    }

    if (exeRaw == nullptr) {
        return {ReleaseParseError::MissingExeAsset, "Target executable asset not found", std::nullopt};
    }
    constexpr std::uint32_t kRequiredAsset = kAssetNameBit | kAssetSizeBit | kAssetStateBit | kAssetBrowserUrlBit;
    if ((exeRaw->seenMask & kRequiredAsset) != kRequiredAsset || exeRaw->state != "uploaded") {
        return {ReleaseParseError::InvalidExeAsset, "Executable asset is missing fields or not uploaded", std::nullopt};
    }
    if (exeRaw->size == 0u || exeRaw->size > kMaxDownloadExeBytes) {
        return {ReleaseParseError::SizeOutOfRange, "Executable asset size out of bounds", std::nullopt};
    }
    if (exeRaw->size != bodyInfo.size) {
        return {ReleaseParseError::SizeMismatch, "Executable asset size does not match release body", std::nullopt};
    }
    if (!ValidateBrowserDownloadUrlStrict(exeRaw->browserDownloadUrl, canonicalExeUrl, expectedWebPath, urlOptions) ||
        !ValidateAssetApiUrlAndId(*exeRaw, urlOptions)) {
        return {ReleaseParseError::InvalidDownloadUrl, "Executable asset URL violates Stage 2 policy", std::nullopt};
    }

    bool digestVerified = false;
    std::string verifiedDigest;
    if (exeRaw->digest.has_value() && !exeRaw->digest->empty()) {
        constexpr std::string_view kDigestPrefix = "sha256:";
        if (!exeRaw->digest->starts_with(kDigestPrefix)) {
            return {ReleaseParseError::InvalidDigestFormat, "Asset digest must start with sha256:", std::nullopt};
        }
        const auto digestHex = NormalizeHex64(std::string_view(*exeRaw->digest).substr(kDigestPrefix.size()));
        if (!digestHex.has_value()) {
            return {ReleaseParseError::InvalidDigestFormat, "Asset digest must contain 64 hex chars", std::nullopt};
        }
        if (*digestHex != bodyInfo.sha256Lower) {
            return {ReleaseParseError::DigestMismatch, "Asset digest conflicts with release body SHA256", std::nullopt};
        }
        verifiedDigest = *digestHex;
        digestVerified = true;
    }

    std::optional<ReleaseAssetInfo> companionInfo;
    if (companionRaw != nullptr) {
        if ((companionRaw->seenMask & kRequiredAsset) != kRequiredAsset || companionRaw->state != "uploaded" ||
            companionRaw->size == 0u || companionRaw->size > kMaxSha256AssetBytes ||
            !ValidateBrowserDownloadUrlStrict(companionRaw->browserDownloadUrl, canonicalShaUrl, expectedShaWebPath,
                                              urlOptions) ||
            !ValidateAssetApiUrlAndId(*companionRaw, urlOptions)) {
            return {ReleaseParseError::InvalidCompanionAsset, "Companion sha256 asset failed validation", std::nullopt};
        }
        ReleaseAssetInfo info;
        info.id = companionRaw->id;
        info.name = companionRaw->name;
        info.size = companionRaw->size;
        info.apiUrl = companionRaw->url;
        info.browserDownloadUrl = companionRaw->browserDownloadUrl;
        companionInfo = std::move(info);
    }

    ReleaseMetadata metadata;
    metadata.version = *version;
    metadata.tagName = raw.tagName;
    metadata.expectedSha256 = bodyInfo.sha256Lower;
    metadata.expectedSize = exeRaw->size;
    metadata.digestVerified = digestVerified;
    metadata.exeAsset.id = exeRaw->id;
    metadata.exeAsset.name = exeRaw->name;
    metadata.exeAsset.size = exeRaw->size;
    metadata.exeAsset.apiUrl = exeRaw->url;
    metadata.exeAsset.browserDownloadUrl = exeRaw->browserDownloadUrl;
    metadata.exeAsset.digestSha256 = std::move(verifiedDigest);
    metadata.companionSha256Asset = std::move(companionInfo);
    return {ReleaseParseError::None, {}, std::move(metadata)};
}

std::optional<std::string> ParseSha256Asset(std::string_view text, std::string_view expectedFilename) {
    if (text.empty() || text.size() > kMaxSha256AssetBytes || expectedFilename.empty()) { return std::nullopt; }
    const auto normalized = NormalizeStrictLines(text);
    if (!normalized.has_value()) { return std::nullopt; }

    std::string_view content = *normalized;
    if (!content.empty() && content.back() == '\n') { content.remove_suffix(1u); }
    if (content.empty() || content.find('\n') != std::string_view::npos) { return std::nullopt; }
    if (content.size() <= 64u) { return std::nullopt; }

    const auto hash = NormalizeHex64(content.substr(0u, 64u));
    if (!hash.has_value()) { return std::nullopt; }

    std::size_t pos = 64u;
    std::size_t spaces = 0;
    while (pos < content.size() && (content[pos] == ' ' || content[pos] == '\t')) {
        ++pos;
        ++spaces;
    }
    if (spaces == 0u || pos >= content.size()) { return std::nullopt; }
    if (content[pos] == '*') { ++pos; }
    if (content.substr(pos) != expectedFilename) { return std::nullopt; }
    return hash;
}

bool VerifySha256Asset(std::string_view text, std::string_view expectedFilename, std::string_view expectedSha256Lower) {
    const auto expected = NormalizeHex64(expectedSha256Lower);
    const auto parsed = ParseSha256Asset(text, expectedFilename);
    return expected.has_value() && parsed.has_value() && *parsed == *expected;
}

bool IsValidEtag(std::string_view etag) noexcept {
    if (etag.empty() || etag.size() > kMaxEtagBytes) { return false; }
    for (const char ch : etag) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x21u || byte > 0x7Eu) { return false; }
    }
    return true;
}

std::string SerializeUpdateState(const UpdateStateData& state) {
    const std::string_view safeEtag = IsValidEtag(state.etag) ? std::string_view(state.etag) : std::string_view{};
    const auto cachedVer = ParseVersion(state.cachedLatestVersion);
    const auto blockedVer = ParseVersion(state.blockedVersion);
    const auto blockedSha = NormalizeHex64(state.blockedSha256);
    const auto clampTime = [](std::int64_t value) { return value < 0 ? std::int64_t{0} : value; };

    std::string out;
    out.reserve(512u);
    out += "[UpdateState]\n";
    out += "etag=" + std::string(safeEtag) + "\n";
    out += "cached_latest_version=" + (cachedVer.has_value() ? cachedVer->Format() : std::string{}) + "\n";
    out += "last_check_utc_sec=" + std::to_string(clampTime(state.lastCheckUtcSec)) + "\n";
    out += "rate_limit_reset_utc_sec=" + std::to_string(clampTime(state.rateLimitResetUtcSec)) + "\n";
    out += "backoff_until_utc_sec=" + std::to_string(clampTime(state.backoffUntilUtcSec)) + "\n";
    out += "blocked_version=" + (blockedVer.has_value() ? blockedVer->Format() : std::string{}) + "\n";
    out += "blocked_sha256=" + (blockedSha.has_value() ? *blockedSha : std::string{}) + "\n";
    out += "fail_count=" + std::to_string(state.failCount) + "\n";
    return out;
}

std::optional<UpdateStateData> ParseUpdateState(std::string_view text) {
    if (text.size() > kMaxStateFileBytes) { return std::nullopt; }
    const auto normalized = NormalizeStrictLines(text);
    if (!normalized.has_value()) { return std::nullopt; }

    UpdateStateData state;
    std::uint32_t seenMask = 0;
    bool seenHeader = false;

    std::size_t start = 0;
    while (start <= normalized->size()) {
        const std::size_t nl = normalized->find('\n', start);
        const std::string_view line = (nl == std::string::npos)
                                          ? std::string_view(*normalized).substr(start)
                                          : std::string_view(*normalized).substr(start, nl - start);
        if (!line.empty()) {
            if (line == "[UpdateState]") {
                if (seenHeader) { return std::nullopt; }
                seenHeader = true;
            } else {
                const std::size_t eq = line.find('=');
                if (eq == std::string_view::npos || eq == 0u) { return std::nullopt; }
                const std::string_view key = line.substr(0u, eq);
                const std::string_view value = line.substr(eq + 1u);

                auto mark = [&](std::uint32_t bit) -> bool {
                    if ((seenMask & bit) != 0u) { return false; }
                    seenMask |= bit;
                    return true;
                };
                auto parseTime = [](std::string_view s) -> std::optional<std::int64_t> {
                    const auto u = ParseStrictUint64(s, true);
                    if (!u.has_value() || *u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                        return std::nullopt;
                    }
                    return static_cast<std::int64_t>(*u);
                };

                if (key == "etag") {
                    if (!mark(1u << 0u)) { return std::nullopt; }
                    if (!value.empty() && !IsValidEtag(value)) { return std::nullopt; }
                    state.etag = std::string(value);
                } else if (key == "cached_latest_version") {
                    if (!mark(1u << 1u)) { return std::nullopt; }
                    if (!value.empty()) {
                        const auto ver = ParseVersion(value);
                        if (!ver.has_value()) { return std::nullopt; }
                        state.cachedLatestVersion = ver->Format();
                    }
                } else if (key == "last_check_utc_sec") {
                    if (!mark(1u << 2u)) { return std::nullopt; }
                    const auto ts = parseTime(value);
                    if (!ts.has_value()) { return std::nullopt; }
                    state.lastCheckUtcSec = *ts;
                } else if (key == "rate_limit_reset_utc_sec") {
                    if (!mark(1u << 3u)) { return std::nullopt; }
                    const auto ts = parseTime(value);
                    if (!ts.has_value()) { return std::nullopt; }
                    state.rateLimitResetUtcSec = *ts;
                } else if (key == "backoff_until_utc_sec") {
                    if (!mark(1u << 4u)) { return std::nullopt; }
                    const auto ts = parseTime(value);
                    if (!ts.has_value()) { return std::nullopt; }
                    state.backoffUntilUtcSec = *ts;
                } else if (key == "blocked_version") {
                    if (!mark(1u << 5u)) { return std::nullopt; }
                    if (!value.empty()) {
                        const auto ver = ParseVersion(value);
                        if (!ver.has_value()) { return std::nullopt; }
                        state.blockedVersion = ver->Format();
                    }
                } else if (key == "blocked_sha256") {
                    if (!mark(1u << 6u)) { return std::nullopt; }
                    if (!value.empty()) {
                        const auto hex = NormalizeHex64(value);
                        if (!hex.has_value()) { return std::nullopt; }
                        state.blockedSha256 = *hex;
                    }
                } else if (key == "fail_count") {
                    if (!mark(1u << 7u)) { return std::nullopt; }
                    const auto count = ParseStrictUint64(value, true);
                    if (!count.has_value() || *count > std::numeric_limits<std::uint32_t>::max()) {
                        return std::nullopt;
                    }
                    state.failCount = static_cast<std::uint32_t>(*count);
                } else {
                    return std::nullopt;
                }
            }
        }
        if (nl == std::string::npos) { break; }
        start = nl + 1u;
    }
    return state;
}

bool ShouldSendEtag(const UpdateStateData& state, SemVer currentVersion) noexcept {
    if (!IsValidEtag(state.etag)) { return false; }
    const auto cached = ParseVersion(state.cachedLatestVersion);
    if (!cached.has_value()) { return false; }
    if (*cached <= currentVersion) { return true; }
    const auto blocked = ParseVersion(state.blockedVersion);
    return blocked.has_value() && *blocked == *cached;
}

bool IsUpdateBlocked(const UpdateStateData& state, SemVer candidateVersion,
                     std::string_view candidateSha256Lower) noexcept {
    const auto blocked = ParseVersion(state.blockedVersion);
    if (!blocked.has_value() || *blocked != candidateVersion) { return false; }
    if (state.blockedSha256.empty()) { return true; }
    if (candidateSha256Lower.empty()) { return false; }
    if (candidateSha256Lower.size() != 64u || state.blockedSha256.size() != 64u) { return false; }
    for (std::size_t i = 0; i < 64u; ++i) {
        const int lhs = AsciiHexValue(static_cast<unsigned char>(state.blockedSha256[i]));
        const int rhs = AsciiHexValue(static_cast<unsigned char>(candidateSha256Lower[i]));
        if (lhs < 0 || rhs < 0 || lhs != rhs) { return false; }
    }
    return true;
}

std::int64_t ComputeBackoffSeconds(std::uint32_t failCount) noexcept {
    constexpr std::array<std::int64_t, 5> kSteps = {
        15 * 60, 60 * 60, 4 * 3600, 12 * 3600, kMaxBackoffSec,
    };
    if (failCount == 0u) { return 0; }
    const std::size_t index = std::min<std::size_t>(static_cast<std::size_t>(failCount - 1u), kSteps.size() - 1u);
    return kSteps[index];
}

std::int64_t ComputeRateLimitResetUtcSec(int httpStatus, std::int64_t nowUtcSec,
                                         std::optional<std::int64_t> retryAfterSec,
                                         std::optional<std::int64_t> rateLimitResetHeaderUtcSec,
                                         std::uint32_t failCount) noexcept {
    if ((httpStatus != 403 && httpStatus != 429) || nowUtcSec <= 0) { return 0; }
    std::int64_t waitSec = 0;
    if (retryAfterSec.has_value() && *retryAfterSec > 0) {
        waitSec = std::max(waitSec, std::min(*retryAfterSec, kMaxBackoffSec));
    }
    if (rateLimitResetHeaderUtcSec.has_value() && *rateLimitResetHeaderUtcSec > nowUtcSec) {
        const std::int64_t delta = *rateLimitResetHeaderUtcSec - nowUtcSec;
        waitSec = std::max(waitSec, std::min(delta, kMaxBackoffSec));
    }
    if (waitSec == 0) { waitSec = ComputeBackoffSeconds(std::max<std::uint32_t>(1u, failCount)); }
    return CheckedAddTime(nowUtcSec, waitSec);
}

bool DetectSystemWakeJump(std::int64_t wallDeltaSec, std::int64_t activeDeltaSec, std::int64_t thresholdSec) noexcept {
    if (wallDeltaSec <= 0 || activeDeltaSec < 0 || thresholdSec <= 0) { return false; }
    if (wallDeltaSec <= activeDeltaSec) { return false; }
    return (wallDeltaSec - activeDeltaSec) >= thresholdSec;
}

ScheduleDecision EvaluateCheckSchedule(const UpdateStateData& state, const ScheduleContext& context) noexcept {
    if (context.nowUtcSec <= 0) { return {false, kCheckIntervalSec, ScheduleReason::InvalidClock}; }

    if (state.rateLimitResetUtcSec > context.nowUtcSec) {
        const std::int64_t wait = std::min(state.rateLimitResetUtcSec - context.nowUtcSec, kMaxBackoffSec);
        return {false, wait, ScheduleReason::RateLimited};
    }

    if (context.manualTrigger) { return {true, 0, ScheduleReason::Due}; }

    if (context.uptimeSec < kStartupCheckDelaySec) {
        const std::int64_t wait =
            (context.uptimeSec < 0) ? kStartupCheckDelaySec : (kStartupCheckDelaySec - context.uptimeSec);
        return {false, wait, ScheduleReason::StartupDelay};
    }

    if (state.backoffUntilUtcSec > context.nowUtcSec) {
        const std::int64_t wait = std::min(state.backoffUntilUtcSec - context.nowUtcSec, kMaxBackoffSec);
        return {false, wait, ScheduleReason::Backoff};
    }

    std::int64_t intervalRemaining = 0;
    if (state.lastCheckUtcSec > 0 && state.lastCheckUtcSec <= context.nowUtcSec) {
        const std::int64_t elapsed = context.nowUtcSec - state.lastCheckUtcSec;
        if (elapsed < kCheckIntervalSec) { intervalRemaining = kCheckIntervalSec - elapsed; }
    }

    if (context.secondsSinceWake.has_value() && *context.secondsSinceWake < kResumeCheckDelaySec) {
        const std::int64_t wakeWait =
            (*context.secondsSinceWake < 0) ? kResumeCheckDelaySec : (kResumeCheckDelaySec - *context.secondsSinceWake);
        if (intervalRemaining == 0) { return {false, wakeWait, ScheduleReason::ResumeDelay}; }
        return {false, std::max(intervalRemaining, wakeWait), ScheduleReason::IntervalNotElapsed};
    }

    if (intervalRemaining > 0) { return {false, intervalRemaining, ScheduleReason::IntervalNotElapsed}; }
    return {true, 0, ScheduleReason::Due};
}

void RecordCheckSuccess(UpdateStateData& state, std::int64_t nowUtcSec, std::string_view etag, SemVer latestVersion) {
    state.lastCheckUtcSec = std::max<std::int64_t>(0, nowUtcSec);
    state.etag = IsValidEtag(etag) ? std::string(etag) : std::string{};
    state.cachedLatestVersion = latestVersion.Format();
    state.rateLimitResetUtcSec = 0;
    state.backoffUntilUtcSec = 0;
    state.failCount = 0;
}

void RecordCheckNotModified(UpdateStateData& state, std::int64_t nowUtcSec, std::string_view etag) {
    state.lastCheckUtcSec = std::max<std::int64_t>(0, nowUtcSec);
    if (IsValidEtag(etag)) { state.etag = std::string(etag); }
    state.rateLimitResetUtcSec = 0;
    state.backoffUntilUtcSec = 0;
    state.failCount = 0;
}

void RecordCheckFailure(UpdateStateData& state, std::int64_t nowUtcSec, int httpStatus,
                        std::optional<std::int64_t> retryAfterSec,
                        std::optional<std::int64_t> rateLimitResetHeaderUtcSec) {
    if (state.failCount < std::numeric_limits<std::uint32_t>::max()) { ++state.failCount; }
    const std::int64_t safeNow = std::max<std::int64_t>(0, nowUtcSec);
    if (httpStatus == 403 || httpStatus == 429) {
        state.rateLimitResetUtcSec = ComputeRateLimitResetUtcSec(httpStatus, safeNow, retryAfterSec,
                                                                 rateLimitResetHeaderUtcSec, state.failCount);
        state.backoffUntilUtcSec = std::max(state.backoffUntilUtcSec, state.rateLimitResetUtcSec);
    } else {
        state.backoffUntilUtcSec = CheckedAddTime(safeNow, ComputeBackoffSeconds(state.failCount));
    }
}

void RecordBlockedUpdate(UpdateStateData& state, SemVer version, std::string_view sha256Lower) {
    state.blockedVersion = version.Format();
    const auto normalized = NormalizeHex64(sha256Lower);
    state.blockedSha256 = normalized.has_value() ? *normalized : std::string{};
}

} // namespace vispick::update
