#include <doctest/doctest.h>

#include "update/UpdateController.h"
#include "update/UpdateRunner.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace vispick;
using namespace vispick::update;

// Pure RFC 6234 SHA-256 helper for unit-testing UpdateTxnRecord without loading bcrypt.dll.
[[nodiscard]] std::uint32_t Rotr32(std::uint32_t x, unsigned n) noexcept {
    return (x >> n) | (x << (32u - n));
}

bool TestSha256(std::span<const std::uint8_t> data, std::array<std::uint8_t, 32>& out) noexcept {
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
    std::vector<std::uint8_t> msg(data.begin(), data.end());
    const std::uint64_t bitLen = static_cast<std::uint64_t>(data.size()) * 8ULL;
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) { msg.push_back(0u); }
    for (int i = 7; i >= 0; --i) { msg.push_back(static_cast<std::uint8_t>((bitLen >> (i * 8)) & 0xFFu)); }

    std::array<std::uint32_t, 64> w{};
    for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64u) {
        for (std::size_t i = 0; i < 16u; ++i) {
            const std::size_t o = chunk + i * 4u;
            w[i] = (static_cast<std::uint32_t>(msg[o]) << 24u) | (static_cast<std::uint32_t>(msg[o + 1u]) << 16u) |
                   (static_cast<std::uint32_t>(msg[o + 2u]) << 8u) | static_cast<std::uint32_t>(msg[o + 3u]);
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
    }
    for (std::size_t i = 0; i < 8u; ++i) {
        out[i * 4u + 0u] = static_cast<std::uint8_t>((h[i] >> 24u) & 0xFFu);
        out[i * 4u + 1u] = static_cast<std::uint8_t>((h[i] >> 16u) & 0xFFu);
        out[i * 4u + 2u] = static_cast<std::uint8_t>((h[i] >> 8u) & 0xFFu);
        out[i * 4u + 3u] = static_cast<std::uint8_t>(h[i] & 0xFFu);
    }
    return true;
}

std::array<std::uint8_t, 16> SampleNonce() noexcept {
    return {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};
}

UpdateTxnRecord MakeValidTxn(TxnPhase phase = TxnPhase::Prepared) {
    UpdateTxnRecord rec{};
    rec.phase = static_cast<std::uint32_t>(phase);
    rec.sequence = 1u;
    rec.sessionNonce = SampleNonce();
    rec.createdUtcSec = 1760000000;
    rec.updatedUtcSec = 1760000001;
    rec.oldExeSha256.fill(0xAAu);
    rec.newExeSha256.fill(0xBBu);
    REQUIRE(SetFixedAscii(rec.oldVersion, "0.9.1"));
    REQUIRE(SetFixedAscii(rec.targetVersion, "0.9.2"));
    rec.targetId = {111u, 1u, 2u, 1u, 700000u, 133000000000000000ULL};
    rec.stagedId = {111u, 1u, 3u, 1u, 710000u, 133000000000000001ULL};
    rec.backupId = {111u, 1u, 4u, 1u, 700000u, 133000000000000000ULL};
    rec.applyCopyId = {111u, 1u, 5u, 1u, 700000u, 133000000000000002ULL};
    REQUIRE(SetFixedBareFilename(rec.targetName, L"VisPick.exe"));
    REQUIRE(SetFixedBareFilename(rec.stagedName, L".vispick-upd-0123456789abcdef.tmp"));
    REQUIRE(SetFixedBareFilename(rec.backupName, L".vispick-bak-0123456789abcdef.tmp"));
    REQUIRE(SetFixedBareFilename(rec.applyCopyName, L".vispick-apply-0123456789abcdef.exe"));
    REQUIRE(FinalizeTxnRecord(rec, &TestSha256));
    return rec;
}

} // namespace

TEST_CASE("HandoffFrameHeader enforces 32B layout, magic, version, type 1..8, sequence, nonce, and size") {
    static_assert(sizeof(HandoffFrameHeader) == 32u);
    static_assert(sizeof(FetchFrameHeader) == 32u);

    const auto nonce = SampleNonce();
    const std::vector<std::uint8_t> payload{1u, 2u, 3u, 4u};

    for (std::uint16_t t = 1u; t <= 8u; ++t) {
        const auto frameType = static_cast<HandoffFrameType>(t);
        const auto encoded = EncodeHandoffFrame(frameType, t, nonce, payload);
        REQUIRE(encoded.size() == 32u + payload.size());

        HandoffFrameHeader decodedHdr{};
        std::vector<std::uint8_t> decodedPayload;
        CHECK(DecodeHandoffFrame(encoded, decodedHdr, decodedPayload, frameType, t, &nonce));
        CHECK(decodedHdr.magic == kHandoffFrameMagic);
        CHECK(decodedHdr.version == kHandoffFrameVersion);
        CHECK(decodedHdr.type == t);
        CHECK(decodedHdr.sequence == t);
        CHECK(decodedHdr.nonce == nonce);
        CHECK(decodedPayload == payload);
    }

    // Reject boundary violations.
    auto bad = EncodeHandoffFrame(HandoffFrameType::OldToApplyInit, 1u, nonce, payload);
    HandoffFrameHeader hdr{};
    std::vector<std::uint8_t> outPayload;

    // Truncated header / payload.
    CHECK_FALSE(DecodeHandoffFrame(std::span<const std::uint8_t>(bad.data(), 31u), hdr, outPayload));
    CHECK_FALSE(DecodeHandoffFrame(std::span<const std::uint8_t>(bad.data(), bad.size() - 1u), hdr, outPayload));

    // Trailing byte.
    auto trailing = bad;
    trailing.push_back(0u);
    CHECK_FALSE(DecodeHandoffFrame(trailing, hdr, outPayload));

    // Corrupt magic.
    auto badMagic = bad;
    badMagic[0] ^= 0xFFu;
    CHECK_FALSE(DecodeHandoffFrame(badMagic, hdr, outPayload));

    // Corrupt version.
    auto badVersion = bad;
    badVersion[4] = 2u;
    CHECK_FALSE(DecodeHandoffFrame(badVersion, hdr, outPayload));

    // Invalid types 0 and 9.
    for (const std::uint16_t invalidType : {std::uint16_t{0u}, std::uint16_t{9u}, std::uint16_t{65535u}}) {
        HandoffFrameHeader h{};
        h.type = invalidType;
        h.sequence = 1u;
        h.nonce = nonce;
        CHECK_FALSE(ValidateHandoffFrameHeader(h));
    }

    // Zero sequence, zero nonce, oversized payload, mismatched expected fields.
    HandoffFrameHeader zeroSeq{};
    zeroSeq.type = 1u;
    zeroSeq.sequence = 0u;
    zeroSeq.nonce = nonce;
    CHECK_FALSE(ValidateHandoffFrameHeader(zeroSeq));

    HandoffFrameHeader zeroNonce{};
    zeroNonce.type = 1u;
    zeroNonce.sequence = 1u;
    CHECK_FALSE(ValidateHandoffFrameHeader(zeroNonce));

    HandoffFrameHeader oversized{};
    oversized.type = 1u;
    oversized.sequence = 1u;
    oversized.nonce = nonce;
    oversized.payloadBytes = kMaxHandoffPayloadBytes + 1u;
    CHECK_FALSE(ValidateHandoffFrameHeader(oversized));

    auto otherNonce = nonce;
    otherNonce[0] ^= 1u;
    CHECK_FALSE(DecodeHandoffFrame(bad, hdr, outPayload, HandoffFrameType::OldToApplyInit, 1u, &otherNonce));
    CHECK_FALSE(DecodeHandoffFrame(bad, hdr, outPayload, HandoffFrameType::OldToApplyGo, 1u, &nonce));
    CHECK_FALSE(DecodeHandoffFrame(bad, hdr, outPayload, HandoffFrameType::OldToApplyInit, 2u, &nonce));
}

TEST_CASE("Handle hex helpers and structured handoff/fetch payload codecs enforce UTF-16 and bounds") {
    const auto h1 = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x1A2Bu));
    const std::wstring hex1 = FormatHandleHex(h1);
    CHECK(hex1 == L"1a2b");
    CHECK(ParseHandleHex(hex1) == h1);
    CHECK(ParseHandleHex(L"1A2B") == h1);
    CHECK_FALSE(ParseHandleHex(L"").has_value());
    CHECK_FALSE(ParseHandleHex(L"0").has_value());
    CHECK_FALSE(ParseHandleHex(L"0x1a2b").has_value());
    CHECK_FALSE(ParseHandleHex(L"zzzz").has_value());
    CHECK_FALSE(ParseHandleHex(FormatHandleHex(INVALID_HANDLE_VALUE)).has_value());

    // FetchRequest round-trip + lone surrogate rejection.
    FetchRequestPayload req;
    req.currentVersion = {0, 9, 1};
    req.executablePath = L"C:\\Tools\\VisPick.exe";
    req.stateFilePath = L"C:\\Users\\Test\\AppData\\Local\\VisPick\\update-state.ini";
    req.downloadAllowed = true;
    req.manualTrigger = true;
    const auto encReq = EncodeFetchRequest(req);
    REQUIRE(encReq.has_value());
    const auto decReq = DecodeFetchRequest(*encReq);
    REQUIRE(decReq.has_value());
    CHECK(decReq->currentVersion == req.currentVersion);
    CHECK(decReq->executablePath == req.executablePath);
    CHECK(decReq->stateFilePath == req.stateFilePath);
    CHECK(decReq->downloadAllowed);
    CHECK(decReq->manualTrigger);

    FetchRequestPayload badReq = req;
    badReq.executablePath = std::wstring(L"C:\\bad\\") + static_cast<wchar_t>(0xD800u);
    CHECK_FALSE(EncodeFetchRequest(badReq).has_value());

    // FetchResult round-trip + traversal rejection.
    FetchResultPayload res;
    res.status = FetchStatus::Staged;
    res.latestVersion = {0, 9, 2};
    res.stagedFileName = L".vispick-upd-abcdef0123456789.tmp";
    res.expectedSha256.fill(0x5Au);
    res.httpStatus = 200;
    const auto encRes = EncodeFetchResult(res);
    REQUIRE(encRes.has_value());
    const auto decRes = DecodeFetchResult(*encRes);
    REQUIRE(decRes.has_value());
    CHECK(decRes->status == FetchStatus::Staged);
    CHECK(decRes->latestVersion == res.latestVersion);
    CHECK(decRes->stagedFileName == res.stagedFileName);
    CHECK(decRes->expectedSha256 == res.expectedSha256);

    FetchResultPayload badRes = res;
    badRes.stagedFileName = L"..\\evil.exe";
    CHECK_FALSE(EncodeFetchResult(badRes).has_value());

    // OldToApplyInit round-trip + downgrade rejection.
    OldToApplyInitPayload init;
    init.oldPid = 4242u;
    init.oldVersion = {0, 9, 1};
    init.targetVersion = {0, 9, 2};
    init.performanceLogging = true;
    init.targetExePath = L"C:\\Tools\\VisPick.exe";
    init.configPath = L"C:\\Tools\\VisPick.ini";
    init.explicitConfigPath = L"C:\\Custom\\my.ini";
    init.stateFilePath = L"C:\\State\\update-state.ini";
    init.windowTitle = L"VisPick.Main.VisPick.S-1-5-21-1";
    init.stagedName = L".vispick-upd-1.tmp";
    init.backupName = L".vispick-bak-1.tmp";
    init.applyCopyName = L".vispick-apply-1.exe";
    init.oldExeSha256.fill(0x11u);
    init.newExeSha256.fill(0x22u);
    const auto encInit = EncodeOldToApplyInit(init);
    REQUIRE(encInit.has_value());
    const auto decInit = DecodeOldToApplyInit(*encInit);
    REQUIRE(decInit.has_value());
    CHECK(decInit->oldPid == 4242u);
    CHECK(decInit->explicitConfigPath == init.explicitConfigPath);
    CHECK(decInit->applyCopyName == init.applyCopyName);

    OldToApplyInitPayload downgrade = init;
    downgrade.targetVersion = {0, 9, 1};
    CHECK_FALSE(EncodeOldToApplyInit(downgrade).has_value());

    // ApplyToNewInit round-trip: upgrade, equal-version rollback with suppressAutoUpdate, and downgrade rejection.
    ApplyToNewInitPayload newInit;
    newInit.applyPid = 5151u;
    newInit.oldVersion = {0, 9, 1};
    newInit.targetVersion = {0, 9, 1};
    newInit.performanceLogging = true;
    newInit.suppressAutoUpdate = true;
    newInit.targetExePath = L"C:\\Tools\\VisPick.exe";
    newInit.configPath = L"C:\\Tools\\VisPick.ini";
    newInit.explicitConfigPath = L"C:\\Custom\\my.ini";
    newInit.stateFilePath = L"C:\\State\\update-state.ini";
    newInit.windowTitle = L"VisPick.Main.VisPick.S-1-5-21-1";
    newInit.applyCopyName = L".vispick-apply-1.exe";
    newInit.txnFileName = L".VisPick.exe.update.txn";
    const auto encNewInit = EncodeApplyToNewInit(newInit);
    REQUIRE(encNewInit.has_value());
    const auto decNewInit = DecodeApplyToNewInit(*encNewInit);
    REQUIRE(decNewInit.has_value());
    CHECK(decNewInit->applyPid == 5151u);
    CHECK(decNewInit->oldVersion == SemVer{0, 9, 1});
    CHECK(decNewInit->targetVersion == SemVer{0, 9, 1});
    CHECK(decNewInit->performanceLogging);
    CHECK(decNewInit->suppressAutoUpdate);
    CHECK(decNewInit->targetExePath == newInit.targetExePath);
    CHECK(decNewInit->explicitConfigPath == newInit.explicitConfigPath);
    CHECK(decNewInit->applyCopyName == newInit.applyCopyName);
    CHECK(decNewInit->txnFileName == newInit.txnFileName);

    ApplyToNewInitPayload upgradeInit = newInit;
    upgradeInit.targetVersion = {0, 9, 2};
    upgradeInit.suppressAutoUpdate = false;
    const auto encUpgradeInit = EncodeApplyToNewInit(upgradeInit);
    REQUIRE(encUpgradeInit.has_value());
    const auto decUpgradeInit = DecodeApplyToNewInit(*encUpgradeInit);
    REQUIRE(decUpgradeInit.has_value());
    CHECK(decUpgradeInit->targetVersion == SemVer{0, 9, 2});
    CHECK_FALSE(decUpgradeInit->suppressAutoUpdate);

    ApplyToNewInitPayload downgradeNewInit = newInit;
    downgradeNewInit.targetVersion = {0, 9, 0};
    CHECK_FALSE(EncodeApplyToNewInit(downgradeNewInit).has_value());

    // ApplyToNewTakeover FIFO ordering + command limit 64.
    ApplyToNewTakeoverPayload takeover;
    takeover.exitRequested = true;
    takeover.needForegroundTransfer = true;
    LaunchOptions c1;
    c1.command = AppCommand::Screenshot;
    LaunchOptions c2;
    c2.command = AppCommand::PinFile;
    c2.pinFile = L"C:\\Images\\ref.png";
    LaunchOptions c3;
    c3.command = AppCommand::Exit;
    takeover.commands = {c1, c2, c3};
    const auto encTakeover = EncodeApplyToNewTakeover(takeover);
    REQUIRE(encTakeover.has_value());
    const auto decTakeover = DecodeApplyToNewTakeover(*encTakeover);
    REQUIRE(decTakeover.has_value());
    REQUIRE(decTakeover->commands.size() == 3u);
    CHECK(decTakeover->commands[0].command == AppCommand::Screenshot);
    CHECK(decTakeover->commands[1].command == AppCommand::PinFile);
    CHECK(decTakeover->commands[1].pinFile == L"C:\\Images\\ref.png");
    CHECK(decTakeover->commands[2].command == AppCommand::Exit);
    CHECK(decTakeover->exitRequested);
    CHECK(decTakeover->needForegroundTransfer);

    ApplyToNewTakeoverPayload tooMany;
    tooMany.commands.resize(kMaxQueuedTakeoverCommands + 1u);
    CHECK_FALSE(EncodeApplyToNewTakeover(tooMany).has_value());
}

TEST_CASE("UpdateTxnRecord enforces 2048B size, SHA-256 integrity, bare filenames, and 6-phase transitions") {
    static_assert(sizeof(UpdateTxnRecord) == 2048u);
    static_assert(offsetof(UpdateTxnRecord, recordSha256) == 2016u);

    // Sanity check pure test SHA-256 against NIST vector for "abc".
    std::array<std::uint8_t, 32> abcDigest{};
    const std::array<std::uint8_t, 3> abc{'a', 'b', 'c'};
    REQUIRE(TestSha256(abc, abcDigest));
    CHECK(abcDigest[0] == 0xBAu);
    CHECK(abcDigest[1] == 0x78u);
    CHECK(abcDigest[31] == 0xADu);

    const UpdateTxnRecord valid = MakeValidTxn(TxnPhase::Prepared);
    CHECK(ValidateTxnRecord(valid, &TestSha256, L"VisPick.exe"));
    CHECK(ValidateTxnRecord(valid, &TestSha256, L"vispick.exe"));
    CHECK_FALSE(ValidateTxnRecord(valid, &TestSha256, L"Other.exe"));
    CHECK(TxnFilenameForExecutable(L"VisPick.exe") == L".VisPick.exe.update.txn");
    CHECK(TxnTempFilenameForExecutable(L"VisPick.exe") == L".VisPick.exe.update.txn.tmp");

    // Corrupting any single byte invalidates the record.
    {
        UpdateTxnRecord tampered = valid;
        tampered.newExeSha256[15] ^= 0x01u;
        CHECK_FALSE(ValidateTxnRecord(tampered, &TestSha256));
    }
    {
        UpdateTxnRecord tampered = valid;
        tampered.recordSha256[0] ^= 0x80u;
        CHECK_FALSE(ValidateTxnRecord(tampered, &TestSha256));
    }

    // Non-zero V2 reservedSig must be rejected even if re-hashed.
    {
        UpdateTxnRecord badSig = valid;
        badSig.reservedSig[0] = 0x01u;
        std::array<std::uint8_t, kTxnHashedBytes> body{};
        std::memcpy(body.data(), &badSig, kTxnHashedBytes);
        REQUIRE(TestSha256(body, badSig.recordSha256));
        CHECK_FALSE(ValidateTxnRecord(badSig, &TestSha256));
    }

    // Reject path separators, drive/ADS colons, traversal, reserved names, lone surrogates.
    for (const auto* badName :
         {L"", L".", L"..", L"a\\b.exe", L"a/b.exe", L"C:VisPick.exe", L"VisPick.exe:ads", L"bad*name.tmp",
          L"bad?name.tmp", L"trailing.", L"trailing ", L"CON", L"NUL.txt", L"COM1", L"LPT9.tmp"}) {
        CHECK_FALSE(IsValidBareRelativeFilename(badName));
    }
    CHECK_FALSE(IsValidBareRelativeFilename(std::wstring(128u, L'a')));
    CHECK_FALSE(IsValidBareRelativeFilename(std::wstring(L"ok") + static_cast<wchar_t>(0xDC00u)));
    const std::wstring okName = std::wstring(kMaxUpdateExecutableNameChars - 4u, L'a') + L".exe";
    const std::wstring badName = std::wstring(kMaxUpdateExecutableNameChars - 3u, L'a') + L".exe";
    CHECK(IsSupportedUpdateExecutableName(okName));
    CHECK(IsValidBareRelativeFilename(TxnTempFilenameForExecutable(okName)));
    CHECK_FALSE(IsSupportedUpdateExecutableName(badName));
    CHECK_FALSE(IsValidBareRelativeFilename(TxnTempFilenameForExecutable(badName)));

    // Reject duplicate sibling filenames (case-insensitive).
    {
        UpdateTxnRecord dup = valid;
        REQUIRE(SetFixedBareFilename(dup.stagedName, L"VISPICK.EXE"));
        REQUIRE(FinalizeTxnRecord(dup, &TestSha256));
        CHECK_FALSE(ValidateTxnRecord(dup, &TestSha256));
    }

    // Reject version downgrade in .txn.
    {
        UpdateTxnRecord downgrade = valid;
        REQUIRE(SetFixedAscii(downgrade.targetVersion, "0.9.1"));
        REQUIRE(FinalizeTxnRecord(downgrade, &TestSha256));
        CHECK_FALSE(ValidateTxnRecord(downgrade, &TestSha256));
    }

    // 6-phase transition matrix.
    CHECK_FALSE(IsValidTxnPhase(0u));
    CHECK_FALSE(IsValidTxnPhase(7u));
    for (std::uint32_t p = 1u; p <= 6u; ++p) { CHECK(IsValidTxnPhase(p)); }
    CHECK(CanTransitionTxnPhase(TxnPhase::Prepared, TxnPhase::Replaced));
    CHECK(CanTransitionTxnPhase(TxnPhase::Prepared, TxnPhase::RolledBack));
    CHECK_FALSE(CanTransitionTxnPhase(TxnPhase::Prepared, TxnPhase::Committed));
    CHECK(CanTransitionTxnPhase(TxnPhase::Replaced, TxnPhase::Starting));
    CHECK(CanTransitionTxnPhase(TxnPhase::Replaced, TxnPhase::RollingBack));
    CHECK(CanTransitionTxnPhase(TxnPhase::Starting, TxnPhase::Committed));
    CHECK(CanTransitionTxnPhase(TxnPhase::Starting, TxnPhase::RollingBack));
    CHECK(CanTransitionTxnPhase(TxnPhase::RollingBack, TxnPhase::RolledBack));
    CHECK_FALSE(CanTransitionTxnPhase(TxnPhase::Committed, TxnPhase::RollingBack));
    CHECK_FALSE(CanTransitionTxnPhase(TxnPhase::RolledBack, TxnPhase::Prepared));
}

TEST_CASE("UpdateController honors x86 stub and x64 7-state transitions, scheduling, and notification policy") {
    UpdateControllerConfig cfg;
    cfg.currentVersion = {0, 9, 1};
    cfg.executablePath = L"C:\\Tools\\VisPick.exe";
    cfg.stateFilePath = L"C:\\State\\update-state.ini";
    cfg.autoUpdateEnabled = true;
    cfg.startupDelayMinSec = 60;
    cfg.startupDelayJitterMaxSec = 0;
    cfg.checkIntervalSec = kCheckIntervalSec;
    cfg.checkIntervalJitterMaxSec = 0;

#if !defined(_M_X64)
    CHECK_FALSE(UpdateController::IsSupported());
    UpdateController ctrl(cfg, UpdateRuntime{}, UpdateControllerCallbacks{});
    ctrl.Start();
    ctrl.RequestManualCheck(true);
    ctrl.OnScheduleTimer();
    ctrl.OnFetchCompleted();
    CHECK(ctrl.State() == UpdateState::Idle);
    CHECK(ctrl.Generation() == 0u);
    CHECK_FALSE(ctrl.WaitingForIdle());
    CHECK_FALSE(ctrl.TargetVersion().has_value());
    CHECK(ctrl.CheckUpdateMenuLabel(false).empty());
    CHECK(ctrl.CheckUpdateMenuLabel(true).empty());
    CHECK_FALSE(ctrl.CommitHandoffGo());
    ctrl.Cancel();
#else
    CHECK(UpdateController::IsSupported());

    struct MockEnv {
        std::int64_t nowUtc = 1760000000;
        std::uint64_t tickMs = 1000;
        UpdateStateData diskState{};
        bool nextLaunchSucceeds = true;
        bool nextWaitOk = true;
        FetchResultPayload nextResult{};
        bool nextArmSucceeds = true;
        bool nextGoSucceeds = true;
        bool canApplyNow = true;
        int launchCalls = 0;
        bool lastDownloadAllowed = false;
        bool lastManualTrigger = false;
        int cancelCalls = 0;
        int armCalls = 0;
        int goCalls = 0;
        int abortCalls = 0;
        int stagedReadyCalls = 0;
        std::vector<std::wstring> deletedStaged;
        std::vector<std::pair<std::wstring, bool>> manualNotifies;
        std::vector<UINT> timerDelays;
        bool fetchPosted = false;
    } env;
    std::atomic<int> fetchDoneCount{0};
    std::atomic<int> fetchDoneSeq{0};
    int fetchLaunchSeq = 0;

    auto waitFetchDone = [&](int expectedCount) {
        for (int i = 0; i < 500 && fetchDoneCount.load(std::memory_order_acquire) < expectedCount; ++i) { Sleep(10u); }
        REQUIRE(fetchDoneCount.load(std::memory_order_acquire) >= expectedCount);
    };
    auto deliverFetchDone = [&](UpdateController& ctrl) {
        for (int i = 0; i < 500 && fetchDoneSeq.load(std::memory_order_acquire) < fetchLaunchSeq; ++i) { Sleep(10u); }
        REQUIRE(fetchDoneSeq.load(std::memory_order_acquire) >= fetchLaunchSeq);
        ctrl.OnFetchCompleted();
    };

    auto makeRuntime = [&]() {
        UpdateRuntime rt;
        rt.launchFetch = [&](const FetchLaunchParams& p, FetchProcessHandle& out) -> bool {
            ++env.launchCalls;
            env.lastDownloadAllowed = p.downloadAllowed;
            env.lastManualTrigger = p.manualTrigger;
            out.nonce = SampleNonce();
            if (env.nextLaunchSucceeds) { ++fetchLaunchSeq; }
            return env.nextLaunchSucceeds;
        };
        rt.waitFetch = [&](FetchProcessHandle&, FetchResultPayload& out) -> bool {
            out = env.nextResult;
            return env.nextWaitOk;
        };
        rt.cancelFetch = [&](FetchProcessHandle&) { ++env.cancelCalls; };
        rt.closeFetchHandle = [&](FetchProcessHandle&) {};
        rt.armHandoff = [&](const HandoffArmParams&, ArmedHandoffHandle& out, std::wstring&) -> bool {
            ++env.armCalls;
            out.sessionNonce = SampleNonce();
            return env.nextArmSucceeds;
        };
        rt.sendGo = [&](ArmedHandoffHandle&) -> bool {
            ++env.goCalls;
            return env.nextGoSucceeds;
        };
        rt.sendAbortAndCleanup = [&](ArmedHandoffHandle&) { ++env.abortCalls; };
        rt.deleteStagedFile = [&](const std::filesystem::path&, const std::wstring& name) {
            env.deletedStaged.push_back(name);
        };
        rt.loadState = [&](const std::filesystem::path&) -> std::optional<UpdateStateData> { return env.diskState; };
        rt.nowUtcSec = [&]() { return env.nowUtc; };
        rt.tickCountMs = [&]() { return env.tickMs; };
        rt.randomSeed = [&]() { return 0u; };
        return rt;
    };

    auto makeCallbacks = [&]() {
        UpdateControllerCallbacks cb;
        cb.postFetchCompleted = [&](std::uint64_t) {
            env.fetchPosted = true;
            fetchDoneCount.fetch_add(1, std::memory_order_release);
            fetchDoneSeq.fetch_add(1, std::memory_order_release);
        };
        cb.setScheduleTimer = [&](UINT ms) { env.timerDelays.push_back(ms); };
        cb.killScheduleTimer = [&]() {};
        cb.log = [&](LogLevel, std::wstring_view) {};
        cb.notifyManual = [&](std::wstring_view msg, bool warning, bool) {
            env.manualNotifies.emplace_back(std::wstring(msg), warning);
        };
        cb.canApplyNow = [&]() { return env.canApplyNow; };
        cb.onStagedReady = [&](bool) { ++env.stagedReadyCalls; };
        cb.isEnglish = [&]() { return true; };
        return cb;
    };

    // 1) User Decision #1: AutoUpdate=false manual check ONLY checks, never downloads, notifies user.
    {
        env = {};
        env.nextResult.status = FetchStatus::UpdateAvailableNoAuto;
        env.nextResult.latestVersion = {1, 0, 0};
        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(false);
        CHECK(env.launchCalls == 1);
        CHECK_FALSE(env.lastDownloadAllowed);
        CHECK(env.lastManualTrigger);
        CHECK(ctrl.State() == UpdateState::Checking);
        deliverFetchDone(ctrl);
        CHECK(ctrl.State() == UpdateState::Available);
        CHECK(ctrl.TargetVersion() == std::optional<SemVer>(SemVer{1, 0, 0}));
        CHECK(env.manualNotifies.size() == 1u);
        CHECK_FALSE(env.manualNotifies[0].second);
        CHECK(ctrl.CheckUpdateMenuLabel(true).find(L"1.0.0") != std::wstring::npos);
    }

    // 2) AutoUpdate=true background flow: respects startup delay + wake jump, zero manual toasts, full handoff.
    {
        env = {};
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 2};
        env.nextResult.stagedFileName = L".vispick-upd-abc.tmp";
        env.nextResult.expectedSha256.fill(0x33u);

        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        REQUIRE_FALSE(env.timerDelays.empty());
        CHECK(env.timerDelays.back() == 60000u);

        // Before 60s startup delay: must not launch.
        env.nowUtc += 30;
        env.tickMs += 30000;
        ctrl.OnScheduleTimer();
        CHECK(env.launchCalls == 0);

        // Simulate sleep/wake jump (+600s wall, +35s active): must enforce 30s ResumeDelay!
        env.nowUtc += 600;
        env.tickMs += 35000;
        ctrl.OnScheduleTimer();
        CHECK(env.launchCalls == 0);
        CHECK(env.timerDelays.back() == 30000u);

        // After 30s resume delay: background automatic check launches with downloadAllowed=true, manual=false.
        env.nowUtc += 30;
        env.tickMs += 30000;
        ctrl.OnScheduleTimer();
        CHECK(env.launchCalls == 1);
        CHECK(env.lastDownloadAllowed);
        CHECK_FALSE(env.lastManualTrigger);
        CHECK(ctrl.State() == UpdateState::Fetching);

        deliverFetchDone(ctrl);
        CHECK(ctrl.State() == UpdateState::WaitingIdle);
        CHECK(ctrl.WaitingForIdle());
        CHECK(env.stagedReadyCalls == 1);
        CHECK(env.manualNotifies.empty()); // Auto-update is strictly zero-toast!

        SingleInstance inst(L"VisPick.UpdateCtrlTest." + std::to_wstring(GetCurrentProcessId()));
        CHECK(ctrl.ArmHandoff(inst, L"C:\\Tools\\VisPick.ini", {}, false));
        CHECK(ctrl.State() == UpdateState::HandingOff);
        CHECK(env.armCalls == 1);

        // Abort returns to WaitingIdle and preserves staged file.
        ctrl.AbortHandoff();
        CHECK(env.abortCalls == 1);
        CHECK(ctrl.State() == UpdateState::WaitingIdle);
        CHECK(env.deletedStaged.empty());

        // Re-arm and commit GO: staged file ownership transfers to Apply (not deleted on destruction).
        CHECK(ctrl.ArmHandoff(inst, L"C:\\Tools\\VisPick.ini", {}, false));
        CHECK(ctrl.CommitHandoffGo());
        CHECK(env.goCalls == 1);
        CHECK(env.deletedStaged.empty());
    }

    // 3) Scheme A manual check with AutoUpdate=true: busy notifies, idle suppresses redundant toast.
    {
        env = {};
        env.canApplyNow = false;
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 3};
        env.nextResult.stagedFileName = L".vispick-upd-busy.tmp";
        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(true);
        deliverFetchDone(ctrl);
        CHECK(ctrl.State() == UpdateState::WaitingIdle);
        CHECK(env.manualNotifies.size() == 1u);

        // Turning AutoUpdate off while WaitingIdle discards staged file and moves to Available.
        ctrl.SetAutoUpdateEnabled(false);
        CHECK(ctrl.State() == UpdateState::Available);
        REQUIRE(env.deletedStaged.size() == 1u);
        CHECK(env.deletedStaged[0] == L".vispick-upd-busy.tmp");
    }

    {
        env = {};
        env.canApplyNow = true;
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 4};
        env.nextResult.stagedFileName = L".vispick-upd-idle.tmp";
        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(true);
        deliverFetchDone(ctrl);
        CHECK(ctrl.State() == UpdateState::WaitingIdle);
        CHECK(env.manualNotifies.empty()); // Idle -> immediate switch -> no redundant toast.
    }

    // 4) Cancel discards stale generation completion and cleans up orphaned staged file.
    {
        env = {};
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 5};
        env.nextResult.stagedFileName = L".vispick-upd-stale.tmp";
        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(true);
        const auto genBefore = ctrl.Generation();
        ctrl.Cancel();
        CHECK(ctrl.Generation() > genBefore);
        CHECK(ctrl.State() == UpdateState::Idle);
        ctrl.OnFetchCompleted(); // Late arrival must be ignored.
        CHECK(ctrl.State() == UpdateState::Idle);
    }

    // 5) CommitHandoffGo() failure recovers from HandingOff -> Failed, discards staged artifact,
    //    reschedules backoff timer, and allows a subsequent RequestManualCheck.
    {
        env = {};
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 6};
        env.nextResult.stagedFileName = L".vispick-upd-gofail.tmp";
        env.nextResult.expectedSha256.fill(0x44u);
        env.nextGoSucceeds = false;

        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(true);
        deliverFetchDone(ctrl);
        REQUIRE(ctrl.State() == UpdateState::WaitingIdle);

        SingleInstance inst(L"VisPick.UpdateCtrlGoFail." + std::to_wstring(GetCurrentProcessId()));
        REQUIRE(ctrl.ArmHandoff(inst, L"C:\\Tools\\VisPick.ini", {}, false));
        REQUIRE(ctrl.State() == UpdateState::HandingOff);

        env.timerDelays.clear();
        CHECK_FALSE(ctrl.CommitHandoffGo());
        CHECK(env.goCalls == 1);
        CHECK(ctrl.State() == UpdateState::Failed);
        REQUIRE(env.deletedStaged.size() == 1u);
        CHECK(env.deletedStaged[0] == L".vispick-upd-gofail.tmp");
        CHECK_FALSE(env.timerDelays.empty());

        // Subsequent manual check must NOT be wedged by HandingOff.
        ctrl.RequestManualCheck(true);
        CHECK(env.launchCalls == 2);
        CHECK(ctrl.State() == UpdateState::Fetching);
    }

    // 6) Re-enabling AutoUpdate while a check-only manual fetch is in flight:
    //    UpdateAvailableNoAuto immediately launches a 2nd fetch with downloadAllowed=true
    //    even when stateData.lastCheckUtcSec == nowUtc (zero 6h wait), and does NOT report "turned off".
    {
        env = {};
        fetchDoneCount.store(0, std::memory_order_release);
        env.diskState.lastCheckUtcSec = env.nowUtc;
        env.nextResult.status = FetchStatus::UpdateAvailableNoAuto;
        env.nextResult.latestVersion = {1, 0, 1};
        env.nextResult.lastCheckUtcSec = env.nowUtc;

        UpdateControllerConfig disabledCfg = cfg;
        disabledCfg.autoUpdateEnabled = false;
        UpdateController ctrl(disabledCfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(false);
        REQUIRE(ctrl.State() == UpdateState::Checking);
        REQUIRE(env.launchCalls == 1);
        CHECK_FALSE(env.lastDownloadAllowed);
        waitFetchDone(1);

        env.timerDelays.clear();
        ctrl.SetAutoUpdateEnabled(true);
        CHECK(env.timerDelays.empty()); // Still Checking; download launches on completion.

        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.stagedFileName = L".vispick-upd-reenabled.tmp";
        ctrl.OnFetchCompleted();
        CHECK(env.launchCalls == 2);
        CHECK(env.lastDownloadAllowed);
        CHECK(env.lastManualTrigger);
        CHECK(ctrl.State() == UpdateState::Fetching);
        REQUIRE(env.manualNotifies.size() == 1u);
        CHECK_FALSE(env.manualNotifies[0].second);
        CHECK(env.manualNotifies[0].first.find(L"turned off") == std::wstring::npos);

        deliverFetchDone(ctrl);
        CHECK(ctrl.State() == UpdateState::WaitingIdle);
    }

    // 7) Re-enabling AutoUpdate while already in Available immediately starts download (zero 6h wait).
    {
        env = {};
        fetchDoneCount.store(0, std::memory_order_release);
        env.diskState.lastCheckUtcSec = env.nowUtc;
        env.nextResult.status = FetchStatus::UpdateAvailableNoAuto;
        env.nextResult.latestVersion = {1, 0, 2};
        env.nextResult.lastCheckUtcSec = env.nowUtc;

        UpdateControllerConfig disabledCfg = cfg;
        disabledCfg.autoUpdateEnabled = false;
        UpdateController ctrl(disabledCfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(false);
        deliverFetchDone(ctrl);
        REQUIRE(ctrl.State() == UpdateState::Available);
        REQUIRE(env.launchCalls == 1);

        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.stagedFileName = L".vispick-upd-from-avail.tmp";
        ctrl.SetAutoUpdateEnabled(true);
        CHECK(env.launchCalls == 2);
        CHECK(env.lastDownloadAllowed);
        CHECK_FALSE(env.lastManualTrigger);
        CHECK(ctrl.State() == UpdateState::Fetching);
        deliverFetchDone(ctrl);
        CHECK(ctrl.State() == UpdateState::WaitingIdle);
    }

    // 8) Cancel() and SetAutoUpdateEnabled(false) right after Fetch finishes with Staged BEFORE OnFetchCompleted()
    //    must delete the unconsumed staged file immediately without leaking it.
    {
        env = {};
        fetchDoneCount.store(0, std::memory_order_release);
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 7};
        env.nextResult.stagedFileName = L".vispick-upd-unconsumed-cancel.tmp";

        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(true);
        waitFetchDone(1);
        ctrl.Cancel();
        REQUIRE(env.deletedStaged.size() == 1u);
        CHECK(env.deletedStaged[0] == L".vispick-upd-unconsumed-cancel.tmp");
        ctrl.OnFetchCompleted(); // Late delivery must not double-delete.
        CHECK(env.deletedStaged.size() == 1u);
    }
    {
        env = {};
        fetchDoneCount.store(0, std::memory_order_release);
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 8};
        env.nextResult.stagedFileName = L".vispick-upd-unconsumed-disable.tmp";

        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(true);
        waitFetchDone(1);
        ctrl.SetAutoUpdateEnabled(false);
        CHECK(ctrl.State() == UpdateState::Idle);
        REQUIRE(env.deletedStaged.size() == 1u);
        CHECK(env.deletedStaged[0] == L".vispick-upd-unconsumed-disable.tmp");
        ctrl.OnFetchCompleted();
        CHECK(env.deletedStaged.size() == 1u);
    }

    // 9) Disabling AutoUpdate during Fetching then re-enabling launches 2nd Fetch immediately (even if lastCheck ==
    // now).
    {
        env = {};
        fetchDoneCount.store(0, std::memory_order_release);
        env.diskState.lastCheckUtcSec = env.nowUtc;
        env.nextResult.status = FetchStatus::Cancelled;
        env.nextResult.lastCheckUtcSec = env.nowUtc;
        UpdateController ctrl(cfg, makeRuntime(), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(true);
        waitFetchDone(1);
        ctrl.SetAutoUpdateEnabled(false);
        CHECK(ctrl.State() == UpdateState::Idle);
        env.timerDelays.clear();
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 9};
        env.nextResult.stagedFileName = L".vispick-upd-resumed.tmp";
        ctrl.SetAutoUpdateEnabled(true);
        CHECK(env.launchCalls == 2);
        CHECK(env.lastDownloadAllowed);
        CHECK(env.timerDelays.empty());
        deliverFetchDone(ctrl);
        CHECK(ctrl.State() == UpdateState::WaitingIdle);
    }

    // 10) Stale UpdateFetchDone arriving while a newer generation's waitFetch is blocked must return immediately.
    {
        env = {};
        fetchDoneCount.store(0, std::memory_order_release);
        env.nextResult.status = FetchStatus::Staged;
        env.nextResult.latestVersion = {0, 9, 10};
        env.nextResult.stagedFileName = L".vispick-upd-gen1.tmp";

        HANDLE waitEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE releaseWait = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        REQUIRE(waitEntered != nullptr);
        REQUIRE(releaseWait != nullptr);
        struct EventCleanup {
            HANDLE a, b;
            ~EventCleanup() {
                SetEvent(b);
                CloseHandle(a);
                CloseHandle(b);
            }
        } cleanup{waitEntered, releaseWait};

        auto rt = makeRuntime();
        rt.cancelFetch = [&](FetchProcessHandle&) {
            ++env.cancelCalls;
            SetEvent(releaseWait);
        };
        rt.waitFetch = [&](FetchProcessHandle&, FetchResultPayload& out) -> bool {
            if (env.launchCalls >= 2) {
                SetEvent(waitEntered);
                (void)WaitForSingleObject(releaseWait, 10000u);
            }
            out = env.nextResult;
            return env.nextWaitOk;
        };

        UpdateController ctrl(cfg, std::move(rt), makeCallbacks());
        ctrl.Start();
        ctrl.RequestManualCheck(true);
        waitFetchDone(1);
        ctrl.SetAutoUpdateEnabled(false);
        env.nextResult.stagedFileName = L".vispick-upd-gen2.tmp";
        ctrl.SetAutoUpdateEnabled(true);
        REQUIRE(WaitForSingleObject(waitEntered, 5000u) == WAIT_OBJECT_0);

        const ULONGLONG t0 = GetTickCount64();
        ctrl.OnFetchCompleted(); // Stale Gen 1 UpdateFetchDone must NOT block on Gen 2's waitFetch.
        CHECK(GetTickCount64() - t0 < 500ULL);
        CHECK(ctrl.State() == UpdateState::Fetching);

        SetEvent(releaseWait);
        deliverFetchDone(ctrl);
        CHECK(ctrl.State() == UpdateState::WaitingIdle);
    }
#endif
}
