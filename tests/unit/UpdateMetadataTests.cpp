#include <doctest/doctest.h>
#include "update/UpdateMetadata.h"

#include <ostream>
#include <string>

namespace {

using namespace vispick::update;

constexpr std::string_view kSampleShaLower = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
constexpr std::string_view kSampleShaUpper = "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
constexpr std::string_view kOtherShaLower = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

std::string MakeBodyJson(std::string_view version, std::uint64_t size, std::string_view shaHex) {
    return "2026-12-24 · Windows 11 x64\\r\\n\\r\\n## 本版更新\\r\\n- 修复若干问题\\r\\n\\r\\n"
           "## 本次发布附件\\r\\n\\r\\n"
           "文件：`VisPick_" +
           std::string(version) + ".exe`（Windows x64）\\r\\n\\r\\n大小：" + std::to_string(size) +
           " 字节。\\r\\n\\r\\nSHA256：`" + std::string(shaHex) +
           "`\\r\\n\\r\\n以上为本次上传文件的实际校验值；仓库文档中的历史构建校验值可能不同。";
}

std::string MakeReleaseJson(
    std::string_view version = "1.0.0", std::uint64_t bodySize = 1048576u, std::uint64_t assetSize = 1048576u,
    std::string_view bodySha = kSampleShaUpper,
    std::string_view digestJson = R"("sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef")",
    std::string_view extraAssets = "", std::string_view extraRootFields = "") {
    std::string json = "{";
    json += R"("tag_name":"v)" + std::string(version) + R"(",)";
    json += R"("draft":false,"prerelease":false,)";
    json += R"("author":{"id":42,"login":"maintainer","nested":{"tags":["a","b"]}},)";
    if (!extraRootFields.empty()) { json += std::string(extraRootFields) + ","; }
    json += R"("body":")" + MakeBodyJson(version, bodySize, bodySha) + R"(",)";
    json += R"("assets":[{)";
    json += R"("id":9001,"name":"VisPick_)" + std::string(version) + R"(.exe",)";
    json += R"("size":)" + std::to_string(assetSize) + R"(,"state":"uploaded",)";
    json += R"("url":"https://api.github.com/repos/1031193940/VisPicker/releases/assets/9001",)";
    json += R"("browser_download_url":"https://github.com/1031193940/VisPicker/releases/download/v)" +
            std::string(version) + "/VisPick_" + std::string(version) + R"(.exe")";
    if (!digestJson.empty()) { json += R"(,"digest":)" + std::string(digestJson); }
    json += "}";
    if (!extraAssets.empty()) { json += "," + std::string(extraAssets); }
    json += "]}";
    return json;
}

} // namespace

TEST_CASE("SemVer parses valid versions and tags with strict total order") {
    const auto v0 = ParseVersion("0.0.0");
    const auto v1 = ParseReleaseTag("v0.9.1");
    const auto v2 = ParseReleaseTag("v0.10.0");
    const auto vMax = ParseVersion("65535.65535.65535");
    REQUIRE(v0.has_value());
    REQUIRE(v1.has_value());
    REQUIRE(v2.has_value());
    REQUIRE(vMax.has_value());
    CHECK(*v0 < *v1);
    CHECK(*v1 < *v2);
    CHECK(*v2 < *vMax);
    CHECK(v1->Format() == "0.9.1");
    CHECK(v1->FormatWide() == L"0.9.1");
    CHECK(v1->FormatTag() == "v0.9.1");
}

TEST_CASE("SemVer rejects leading zeros, prereleases, negatives, and overflow") {
    for (const auto* bad : {"", "1.0", "1.0.0.0", "01.0.0", "0.01.0", "0.0.00", "1.0.0-rc1", "1.0.0+1", "-1.0.0",
                            "65536.0.0", "0.65536.0", "0.0.65536", " 1.0.0", "1.0.0 ", "v1.0.0"}) {
        CHECK_FALSE(ParseVersion(bad).has_value());
    }
    for (const auto* badTag : {"", "1.0.0", "V1.0.0", "v01.0.0", "v1.0.0-beta.1", "v-1.0.0", "v65536.0.0"}) {
        CHECK_FALSE(ParseReleaseTag(badTag).has_value());
    }
}

TEST_CASE("UrlPolicy enforces Stage 1, Stage 2, and Stage 3 host, port, query, and redirect rules") {
    const SemVer v100{1, 0, 0};

    // Stage 1: API metadata
    const auto api = ParseApiMetadataUrl(BuildApiMetadataUrl());
    REQUIRE(api.has_value());
    CHECK(api->host == "api.github.com");
    CHECK(api->pathAndQuery == "/repos/1031193940/VisPicker/releases/latest");
    CHECK(api->port == 443u);
    CHECK(api->isHttps);
    CHECK(ParseApiMetadataUrl("https://api.github.com:443/repos/1031193940/VisPicker/releases/latest").has_value());
    for (const auto* bad : {
             "http://api.github.com/repos/1031193940/VisPicker/releases/latest",
             "https://API.github.com/repos/1031193940/VisPicker/releases/latest",
             "https://api.github.com./repos/1031193940/VisPicker/releases/latest",
             "https://api.github.com:8443/repos/1031193940/VisPicker/releases/latest",
             "https://api.github.com:0443/repos/1031193940/VisPicker/releases/latest",
             "https://user@api.github.com/repos/1031193940/VisPicker/releases/latest",
             "https://api.github.com/repos/1031193940/VisPicker/releases/latest?a=1",
             "https://api.github.com/repos/1031193940/VisPicker/releases/latest?",
             "https://api.github.com/repos/1031193940/VisPicker/releases/latest#frag",
             "https://127.0.0.1/repos/1031193940/VisPicker/releases/latest",
             "https://[::1]/repos/1031193940/VisPicker/releases/latest",
             "https://2130706433/repos/1031193940/VisPicker/releases/latest",
             "https://github.com/repos/1031193940/VisPicker/releases/latest",
         }) {
        CHECK_FALSE(ParseApiMetadataUrl(bad).has_value());
    }
    // Stage 1 forbids all redirects
    CHECK_FALSE(
        ValidateRedirect(UrlStage::ApiMetadata, 0u, "https://objects.githubusercontent.com/file?sig=1").has_value());

    // Stage 2: Asset entry
    CHECK(ParseAssetEntryUrl(BuildExpectedDownloadUrl(v100), v100).has_value());
    CHECK(ParseAssetEntryUrl("https://github.com:443/1031193940/VisPicker/releases/download/v1.0.0/VisPick_1.0.0.exe",
                             v100)
              .has_value());
    CHECK(ParseAssetEntryUrl("https://api.github.com/repos/1031193940/VisPicker/releases/assets/123456", v100)
              .has_value());
    CHECK(ParseCompanionSha256Url(BuildExpectedCompanionSha256Url(v100), v100).has_value());
    for (const auto* bad : {
             "https://github.com/1031193940/VisPicker/releases/download/v1.0.0/VisPick_1.0.0.exe?x=1",
             "https://github.com/1031193940/VisPicker/releases/download/v1.0.1/VisPick_1.0.0.exe",
             "https://github.com/other/VisPicker/releases/download/v1.0.0/VisPick_1.0.0.exe",
             "https://api.github.com/repos/1031193940/VisPicker/releases/assets/0123",
             "https://api.github.com/repos/1031193940/VisPicker/releases/assets/0",
             "https://api.github.com/repos/1031193940/VisPicker/releases/assets/abc",
             "https://objects.githubusercontent.com/1031193940/VisPicker/releases/download/v1.0.0/VisPick_1.0.0.exe",
         }) {
        CHECK_FALSE(ParseAssetEntryUrl(bad, v100).has_value());
    }

    // Stage 3: Exact CDN allowlist + max 3 redirects + no jump-back
    for (const auto* okCdn : {
             "https://objects.githubusercontent.com/github-production-release-asset/1?sig=abc&exp=99",
             "https://release-assets.githubusercontent.com/asset/123?token=xyz",
             "https://github-releases.githubusercontent.com:443/bucket/VisPick_1.0.0.exe?s=1",
         }) {
        CHECK(ParseCdnRedirectUrl(okCdn).has_value());
        CHECK(ValidateRedirect(UrlStage::AssetEntry, 0u, okCdn).has_value());
        CHECK(ValidateRedirect(UrlStage::CdnRedirect, 2u, okCdn).has_value());
        CHECK_FALSE(ValidateRedirect(UrlStage::CdnRedirect, 3u, okCdn).has_value());
    }
    for (const auto* badCdn : {
             "https://raw.githubusercontent.com/a/b",
             "https://evil.githubusercontent.com/a/b",
             "https://objects.githubusercontent.com.evil.com/a/b",
             "https://OBJECTS.githubusercontent.com/a/b",
             "https://objects.githubusercontent.com./a/b",
             "https://github.com/1031193940/VisPicker/releases/download/v1.0.0/VisPick_1.0.0.exe",
             "https://api.github.com/repos/1031193940/VisPicker/releases/assets/123",
             "https://objects.githubusercontent.com/a/b#frag",
             "https://u@objects.githubusercontent.com/a/b",
             "https://objects.githubusercontent.com/a/../b",
             "https://objects.githubusercontent.com/a\\b",
             "http://objects.githubusercontent.com/a/b",
         }) {
        CHECK_FALSE(ParseCdnRedirectUrl(badCdn).has_value());
    }

    // Loopback HTTP test option
    const UrlPolicyOptions testOpt{.allowLoopbackHttp = true};
    CHECK_FALSE(ParseApiMetadataUrl("http://127.0.0.1:18080/repos/1031193940/VisPicker/releases/latest").has_value());
    const auto localApi =
        ParseApiMetadataUrl("http://127.0.0.1:18080/repos/1031193940/VisPicker/releases/latest", testOpt);
    REQUIRE(localApi.has_value());
    CHECK_FALSE(localApi->isHttps);
    CHECK(localApi->port == 18080u);
    CHECK(ParseCdnRedirectUrl("http://localhost:9000/cdn/file?sig=1", testOpt).has_value());
    CHECK_FALSE(ParseCdnRedirectUrl("http://127.0.0.2:9000/cdn/file", testOpt).has_value());
    CHECK_FALSE(ParseCdnRedirectUrl("http://evil.example/cdn/file", testOpt).has_value());
    CHECK_FALSE(ParseCdnRedirectUrl("https://127.0.0.1/cdn/file", testOpt).has_value());
}

TEST_CASE("ParseLatestReleaseJson accepts valid GitHub release with Chinese body, surrogate pairs, and companion") {
    const std::string companion =
        R"({"id":9002,"name":"VisPick_1.0.0.exe.sha256","size":84,"state":"uploaded",)"
        R"("url":"https://api.github.com/repos/1031193940/VisPicker/releases/assets/9002",)"
        R"("browser_download_url":"https://github.com/1031193940/VisPicker/releases/download/v1.0.0/VisPick_1.0.0.exe.sha256"})";
    const std::string json = MakeReleaseJson("1.0.0", 1048576u, 1048576u, kSampleShaUpper,
                                             std::string(R"("sha256:)") + std::string(kSampleShaLower) + R"(")",
                                             companion, "\"name\":\"VisPick \\u65b0\\u7248 \\uD83D\\uDE00\"");

    const auto result = ParseLatestReleaseJson(json);
    REQUIRE(result.Ok());
    CHECK(result.release->version == SemVer{1, 0, 0});
    CHECK(result.release->expectedSha256 == kSampleShaLower);
    CHECK(result.release->expectedSize == 1048576u);
    CHECK(result.release->digestVerified);
    CHECK(result.release->exeAsset.id == 9001u);
    REQUIRE(result.release->companionSha256Asset.has_value());
    CHECK(result.release->companionSha256Asset->size == 84u);

    // Optional digest omitted, null, or empty passes via body + size
    for (const auto* digestVal : {"", "null", R"("")"}) {
        const auto res =
            ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1048576u, 1048576u, kSampleShaUpper, digestVal));
        REQUIRE(res.Ok());
        CHECK_FALSE(res.release->digestVerified);
    }

    // Companion .sha256 parsing and cross-verification
    const std::string shaText = std::string(kSampleShaUpper) + "  VisPick_1.0.0.exe\r\n";
    CHECK(ParseSha256Asset(shaText, "VisPick_1.0.0.exe") == std::string(kSampleShaLower));
    CHECK(VerifySha256Asset(std::string(kSampleShaLower) + " *VisPick_1.0.0.exe\n", "VisPick_1.0.0.exe",
                            kSampleShaLower));
    CHECK_FALSE(ParseSha256Asset(std::string(kSampleShaLower) + "  other.exe\n", "VisPick_1.0.0.exe").has_value());
    CHECK_FALSE(
        ParseSha256Asset(std::string(kSampleShaLower) + "  ./VisPick_1.0.0.exe\n", "VisPick_1.0.0.exe").has_value());
    CHECK_FALSE(ParseSha256Asset(std::string(kSampleShaLower) + "  VisPick_1.0.0.exe\nextra\n", "VisPick_1.0.0.exe")
                    .has_value());
    CHECK_FALSE(
        ParseSha256Asset(std::string(kSampleShaLower) + "  VisPick_1.0.0.exe\r", "VisPick_1.0.0.exe").has_value());
}

TEST_CASE("ParseLatestReleaseJson enforces JSON limits, UTF-8/surrogates, and duplicate key rejection") {
    // Payload > 2 MiB
    std::string huge(kMaxReleaseJsonBytes + 1u, ' ');
    CHECK(ParseLatestReleaseJson(huge).error == ReleaseParseError::PayloadTooLarge);

    // Nesting depth 16 ok, 17 rejected
    auto makeNested = [](std::size_t extraArrays) {
        std::string nested(extraArrays, '[');
        nested.append(extraArrays, ']');
        return MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", "", "\"deep\":" + nested);
    };
    CHECK(ParseLatestReleaseJson(makeNested(15u)).Ok());
    CHECK(ParseLatestReleaseJson(makeNested(16u)).error == ReleaseParseError::NestingTooDeep);

    // assets[] limit 64 ok, 65 rejected
    auto makeExtraAssets = [](std::size_t count) {
        std::string extra;
        for (std::size_t i = 0; i < count; ++i) {
            if (i > 0u) { extra += ","; }
            extra += R"({"id":)" + std::to_string(100u + i) + R"(,"name":"other)" + std::to_string(i) +
                     R"(.txt","size":10,"state":"uploaded"})";
        }
        return extra;
    };
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", makeExtraAssets(63u)))
              .Ok());
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", makeExtraAssets(64u)))
              .error == ReleaseParseError::TooManyAssets);

    // Body > 512 KiB rejected without truncation
    const std::string decodedPrefix(kMaxReleaseBodyBytes, 'a');
    std::string overBodyJson = MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null");
    const std::size_t bodyPos = overBodyJson.find(R"("body":")") + 8u;
    overBodyJson.insert(bodyPos, decodedPrefix);
    CHECK(ParseLatestReleaseJson(overBodyJson).error == ReleaseParseError::BodyTooLarge);

    // Malformed JSON: lone surrogates, \u0000, invalid UTF-8, unescaped ctrl, trailing bytes, duplicate keys
    CHECK(
        ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", "", "\"x\":\"\\uD800\""))
            .error == ReleaseParseError::InvalidJson);
    CHECK(
        ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", "", "\"x\":\"\\uDC00\""))
            .error == ReleaseParseError::InvalidJson);
    CHECK(
        ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", "", "\"x\":\"\\u0000\""))
            .error == ReleaseParseError::InvalidJson);
    CHECK(ParseLatestReleaseJson(
              MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", "", std::string("\"x\":\"\xC0\xAF\"")))
              .error == ReleaseParseError::InvalidJson);
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", "",
                                                 std::string("\"x\":\"a\x01"
                                                             "b\"")))
              .error == ReleaseParseError::InvalidJson);
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0") + " trailing").error == ReleaseParseError::InvalidJson);

    // Duplicate tracked keys (including unicode-escaped key name)
    CHECK(ParseLatestReleaseJson(
              MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", "", "\"tag\\u005Fname\":\"v2.0.0\""))
              .error == ReleaseParseError::DuplicateKey);
    const std::string dupAssetKey = R"({"id":1,"id":2,"name":"other.bin","size":10,"state":"uploaded"})";
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", dupAssetKey)).error ==
          ReleaseParseError::DuplicateKey);
}

TEST_CASE("ParseLatestReleaseJson rejects draft, bad body sections, size/digest conflicts, and bad companion") {
    // Draft / prerelease
    std::string draftJson = MakeReleaseJson("1.0.0");
    draftJson.replace(draftJson.find(R"("draft":false)"), 13u, R"("draft":true)");
    CHECK(ParseLatestReleaseJson(draftJson).error == ReleaseParseError::DraftOrPrerelease);

    // Lone CR in body
    std::string loneCr = MakeReleaseJson("1.0.0");
    const std::size_t crlfPos = loneCr.find("\\r\\n");
    loneCr.replace(crlfPos, 4u, "\\r");
    CHECK(ParseLatestReleaseJson(loneCr).error == ReleaseParseError::InvalidBodyEncoding);

    // Zero or two ## 本次发布附件 headings
    std::string noSection = MakeReleaseJson("1.0.0");
    noSection.replace(noSection.find("## 本次发布附件"), std::string_view("## 本次发布附件").size(), "## 其他");
    CHECK(ParseLatestReleaseJson(noSection).error == ReleaseParseError::MissingAttachmentSection);

    std::string twoSections = MakeReleaseJson("1.0.0");
    twoSections.insert(twoSections.find("## 本次发布附件"), "## 本次发布附件\\r\\n\\r\\n");
    CHECK(ParseLatestReleaseJson(twoSections).error == ReleaseParseError::DuplicateAttachmentSection);

    // Size mismatch & > 8 MiB hard cap
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 2048u, kSampleShaUpper, "null")).error ==
          ReleaseParseError::SizeMismatch);
    CHECK(ParseLatestReleaseJson(
              MakeReleaseJson("1.0.0", kMaxDownloadExeBytes + 1u, kMaxDownloadExeBytes + 1u, kSampleShaUpper, "null"))
              .error == ReleaseParseError::SizeOutOfRange);

    // Digest format error & mismatch with body SHA256
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper,
                                                 std::string(R"("SHA256:)") + std::string(kSampleShaLower) + R"(")"))
              .error == ReleaseParseError::InvalidDigestFormat);
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper,
                                                 std::string(R"("sha256:)") + std::string(kOtherShaLower) + R"(")"))
              .error == ReleaseParseError::DigestMismatch);

    // Companion > 1024B rejected
    const std::string bigCompanion =
        R"({"id":9002,"name":"VisPick_1.0.0.exe.sha256","size":1025,"state":"uploaded",)"
        R"("browser_download_url":"https://github.com/1031193940/VisPicker/releases/download/v1.0.0/VisPick_1.0.0.exe.sha256"})";
    CHECK(ParseLatestReleaseJson(MakeReleaseJson("1.0.0", 1024u, 1024u, kSampleShaUpper, "null", bigCompanion)).error ==
          ReleaseParseError::InvalidCompanionAsset);
}

TEST_CASE("UpdateStateData serialization, ETag, backoff, rate limit, scheduling, and blocklist work") {
    UpdateStateData state;
    state.etag = R"(W/"abc-123")";
    state.cachedLatestVersion = "0.9.1";
    state.lastCheckUtcSec = 1700000000;
    state.rateLimitResetUtcSec = 1700003600;
    state.backoffUntilUtcSec = 1700001800;
    state.blockedVersion = "0.9.2";
    state.blockedSha256 = std::string(kSampleShaLower);
    state.failCount = 3u;

    const std::string text = SerializeUpdateState(state);
    const auto parsed = ParseUpdateState(text);
    REQUIRE(parsed.has_value());
    CHECK(*parsed == state);

    // Corrupt state rejected
    CHECK_FALSE(ParseUpdateState("fail_count=1\nfail_count=2\n").has_value());
    CHECK_FALSE(ParseUpdateState("cached_latest_version=v01.0.0\n").has_value());
    CHECK_FALSE(ParseUpdateState("blocked_sha256=not-hex\n").has_value());
    CHECK_FALSE(ParseUpdateState("unknown_key=1\n").has_value());
    CHECK_FALSE(ParseUpdateState("etag=abc\r").has_value());

    // Conditional ETag
    CHECK(ShouldSendEtag(state, SemVer{0, 9, 1}));
    state.cachedLatestVersion = "0.9.3";
    CHECK_FALSE(ShouldSendEtag(state, SemVer{0, 9, 1}));
    state.cachedLatestVersion = "0.9.2"; // matches blockedVersion
    CHECK(ShouldSendEtag(state, SemVer{0, 9, 1}));

    // Exponential backoff: 15m / 1h / 4h / 12h / 24h cap
    CHECK(ComputeBackoffSeconds(0u) == 0);
    CHECK(ComputeBackoffSeconds(1u) == 15 * 60);
    CHECK(ComputeBackoffSeconds(2u) == 60 * 60);
    CHECK(ComputeBackoffSeconds(3u) == 4 * 3600);
    CHECK(ComputeBackoffSeconds(4u) == 12 * 3600);
    CHECK(ComputeBackoffSeconds(5u) == 24 * 3600);
    CHECK(ComputeBackoffSeconds(12u) == 24 * 3600);

    // 403 / 429 rate-limit calculation + 24h clamp
    constexpr std::int64_t kNow = 1700000000;
    CHECK(ComputeRateLimitResetUtcSec(429, kNow, 120, std::nullopt, 1u) == kNow + 120);
    CHECK(ComputeRateLimitResetUtcSec(403, kNow, std::nullopt, kNow + 600, 1u) == kNow + 600);
    CHECK(ComputeRateLimitResetUtcSec(429, kNow, 9999999, std::nullopt, 1u) == kNow + kMaxBackoffSec);
    CHECK(ComputeRateLimitResetUtcSec(403, kNow, std::nullopt, std::nullopt, 2u) == kNow + 3600);
    CHECK(ComputeRateLimitResetUtcSec(500, kNow, 120, std::nullopt, 1u) == 0);

    // Sleep/wake detection & scheduling
    CHECK(DetectSystemWakeJump(3600, 10));
    CHECK_FALSE(DetectSystemWakeJump(60, 60));
    CHECK_FALSE(DetectSystemWakeJump(-10, 0));

    UpdateStateData fresh;
    const auto startup = EvaluateCheckSchedule(fresh, ScheduleContext{.nowUtcSec = kNow, .uptimeSec = 15});
    CHECK_FALSE(startup.shouldCheck);
    CHECK(startup.reason == ScheduleReason::StartupDelay);
    CHECK(startup.nextCheckDelaySec == 45);

    const auto firstDue = EvaluateCheckSchedule(fresh, ScheduleContext{.nowUtcSec = kNow, .uptimeSec = 60});
    CHECK(firstDue.shouldCheck);

    RecordCheckSuccess(fresh, kNow, R"("etag-1")", SemVer{0, 9, 1});
    const auto wait6h = EvaluateCheckSchedule(fresh, ScheduleContext{.nowUtcSec = kNow + 3600, .uptimeSec = 3660});
    CHECK_FALSE(wait6h.shouldCheck);
    CHECK(wait6h.reason == ScheduleReason::IntervalNotElapsed);
    CHECK(wait6h.nextCheckDelaySec == 5 * 3600);

    const auto wakeSettle = EvaluateCheckSchedule(
        fresh, ScheduleContext{.nowUtcSec = kNow + kCheckIntervalSec + 10, .uptimeSec = 500, .secondsSinceWake = 5});
    CHECK_FALSE(wakeSettle.shouldCheck);
    CHECK(wakeSettle.reason == ScheduleReason::ResumeDelay);
    CHECK(wakeSettle.nextCheckDelaySec == 25);

    const auto wakeReady = EvaluateCheckSchedule(
        fresh, ScheduleContext{.nowUtcSec = kNow + kCheckIntervalSec + 40, .uptimeSec = 530, .secondsSinceWake = 35});
    CHECK(wakeReady.shouldCheck);

    // Rate limit blocks both auto and manual; network backoff allows manual override
    RecordCheckFailure(fresh, kNow, 503);
    CHECK(EvaluateCheckSchedule(fresh, ScheduleContext{.nowUtcSec = kNow + 10, .uptimeSec = 500}).reason ==
          ScheduleReason::Backoff);
    CHECK(EvaluateCheckSchedule(fresh, ScheduleContext{.nowUtcSec = kNow + 10, .uptimeSec = 500, .manualTrigger = true})
              .shouldCheck);
    RecordCheckFailure(fresh, kNow, 429, 300);
    CHECK(EvaluateCheckSchedule(fresh, ScheduleContext{.nowUtcSec = kNow + 10, .uptimeSec = 500, .manualTrigger = true})
              .reason == ScheduleReason::RateLimited);

    // Blocklist: same version + same sha blocked; different sha or newer version allowed
    RecordBlockedUpdate(fresh, SemVer{1, 0, 0}, kSampleShaUpper);
    CHECK(IsUpdateBlocked(fresh, SemVer{1, 0, 0}, kSampleShaLower));
    CHECK_FALSE(IsUpdateBlocked(fresh, SemVer{1, 0, 0}, kOtherShaLower));
    CHECK_FALSE(IsUpdateBlocked(fresh, SemVer{1, 0, 1}, kSampleShaLower));
}
