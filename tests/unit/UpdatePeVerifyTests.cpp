#include <doctest/doctest.h>
#include "update/UpdatePeVerify.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace vispick::update;

void AppendU16(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

void AppendU32(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void WriteU16(std::vector<std::uint8_t>& buf, std::size_t off, std::uint16_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
    buf[off + 1u] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
}

void WriteU32(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
    buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
    buf[off + 1u] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
    buf[off + 2u] = static_cast<std::uint8_t>((v >> 16u) & 0xFFu);
    buf[off + 3u] = static_cast<std::uint8_t>((v >> 24u) & 0xFFu);
}

void PadAlign4(std::vector<std::uint8_t>& buf) {
    while ((buf.size() & 3u) != 0u) { buf.push_back(0u); }
}

void AppendUtf16Z(std::vector<std::uint8_t>& buf, std::wstring_view text) {
    for (const wchar_t ch : text) { AppendU16(buf, static_cast<std::uint16_t>(ch)); }
    AppendU16(buf, 0u);
}

std::vector<std::uint8_t> BuildStringBlock(std::wstring_view key, std::wstring_view value, std::uint16_t wType = 1u) {
    std::vector<std::uint8_t> block;
    AppendU16(block, 0u); // wLength patched below
    AppendU16(block, static_cast<std::uint16_t>(value.size() + 1u));
    AppendU16(block, wType);
    AppendUtf16Z(block, key);
    PadAlign4(block);
    for (const wchar_t ch : value) { AppendU16(block, static_cast<std::uint16_t>(ch)); }
    AppendU16(block, 0u);
    WriteU16(block, 0u, static_cast<std::uint16_t>(block.size()));
    return block;
}

std::vector<std::uint8_t> BuildContainerBlock(std::wstring_view key, std::uint16_t wType,
                                              const std::vector<std::uint8_t>& rawValue, std::uint16_t valueLengthField,
                                              const std::vector<std::vector<std::uint8_t>>& children) {
    std::vector<std::uint8_t> block;
    AppendU16(block, 0u);
    AppendU16(block, valueLengthField);
    AppendU16(block, wType);
    AppendUtf16Z(block, key);
    if (!rawValue.empty() || !children.empty()) { PadAlign4(block); }
    block.insert(block.end(), rawValue.begin(), rawValue.end());
    if (!children.empty()) { PadAlign4(block); }
    for (std::size_t i = 0; i < children.size(); ++i) {
        if (i > 0u) { PadAlign4(block); }
        block.insert(block.end(), children[i].begin(), children[i].end());
    }
    WriteU16(block, 0u, static_cast<std::uint16_t>(block.size()));
    return block;
}

struct TableSpec {
    std::wstring key = L"040904B0";
    std::wstring productName = L"VisPick";
    std::wstring originalFilename = L"VisPick.exe";
    std::wstring internalName = L"VisPick";
    std::wstring fileVersion = L"1.0.0";
    std::wstring productVersion = L"1.0.0";
    std::wstring fileDescription = L"VisPick portable capture utility";
    std::uint16_t productNameType = 1u;
    std::size_t extraDummyEntries = 0;
};

struct PeSpec {
    std::uint16_t machine = 0x8664u;
    std::uint16_t characteristics = 0x0022u;
    std::uint16_t optMagic = 0x020Bu;
    std::uint16_t subsystem = 2u;
    std::uint32_t numberOfRvaAndSizes = 16u;
    std::uint32_t fileOs = 0x00040004u;
    std::uint32_t fileType = 0x00000001u;
    std::uint32_t fixedSig = 0xFEEF04BDu;
    SemVer fileVer{1, 0, 0};
    std::uint16_t fileBuild = 0;
    SemVer prodVer{1, 0, 0};
    std::uint16_t prodBuild = 0;
    std::vector<TableSpec> tables = {TableSpec{}};
    std::vector<std::pair<std::uint16_t, std::uint16_t>> translations = {{0x0409u, 0x04B0u}};
    bool includeVersionResource = true;
    bool includeTranslation = true;
    bool overlapSections = false;
    bool forgeDataEntryRva = false;
    bool oversizeVersionResource = false;
    bool zeroChildWLength = false;
    bool level4Subdir = false;
};

std::vector<std::uint8_t> BuildVersionInfoBlob(const PeSpec& spec) {
    std::vector<std::uint8_t> fixed;
    AppendU32(fixed, spec.fixedSig);
    AppendU32(fixed, 0x00010000u);
    AppendU32(fixed, (static_cast<std::uint32_t>(spec.fileVer.major) << 16u) | spec.fileVer.minor);
    AppendU32(fixed, (static_cast<std::uint32_t>(spec.fileVer.patch) << 16u) | spec.fileBuild);
    AppendU32(fixed, (static_cast<std::uint32_t>(spec.prodVer.major) << 16u) | spec.prodVer.minor);
    AppendU32(fixed, (static_cast<std::uint32_t>(spec.prodVer.patch) << 16u) | spec.prodBuild);
    AppendU32(fixed, 0x3Fu);
    AppendU32(fixed, 0u);
    AppendU32(fixed, spec.fileOs);
    AppendU32(fixed, spec.fileType);
    AppendU32(fixed, 0u);
    AppendU32(fixed, 0u);
    AppendU32(fixed, 0u);

    std::vector<std::vector<std::uint8_t>> tableBlocks;
    for (const auto& table : spec.tables) {
        std::vector<std::vector<std::uint8_t>> entries;
        entries.push_back(BuildStringBlock(L"FileDescription", table.fileDescription));
        entries.push_back(BuildStringBlock(L"FileVersion", table.fileVersion));
        entries.push_back(BuildStringBlock(L"InternalName", table.internalName));
        entries.push_back(BuildStringBlock(L"OriginalFilename", table.originalFilename));
        entries.push_back(BuildStringBlock(L"ProductName", table.productName, table.productNameType));
        entries.push_back(BuildStringBlock(L"ProductVersion", table.productVersion));
        for (std::size_t i = 0; i < table.extraDummyEntries; ++i) {
            entries.push_back(BuildStringBlock(L"Extra" + std::to_wstring(i), L"x"));
        }
        if (spec.zeroChildWLength && !entries.empty()) { WriteU16(entries.front(), 0u, 0u); }
        tableBlocks.push_back(BuildContainerBlock(table.key, 1u, {}, 0u, entries));
    }

    std::vector<std::vector<std::uint8_t>> rootChildren;
    rootChildren.push_back(BuildContainerBlock(L"StringFileInfo", 1u, {}, 0u, tableBlocks));
    if (spec.includeTranslation) {
        std::vector<std::uint8_t> transBytes;
        for (const auto& [lang, cp] : spec.translations) {
            AppendU16(transBytes, lang);
            AppendU16(transBytes, cp);
        }
        auto varNode =
            BuildContainerBlock(L"Translation", 0u, transBytes, static_cast<std::uint16_t>(transBytes.size()), {});
        rootChildren.push_back(BuildContainerBlock(L"VarFileInfo", 1u, {}, 0u, {varNode}));
    }
    return BuildContainerBlock(L"VS_VERSION_INFO", 0u, fixed, static_cast<std::uint16_t>(fixed.size()), rootChildren);
}

std::vector<std::uint8_t> BuildPeImage(const PeSpec& spec) {
    constexpr std::uint32_t kPeOffset = 0x80u;
    constexpr std::uint32_t kOptOffset = kPeOffset + 24u;
    constexpr std::uint32_t kOptSize = 240u;
    constexpr std::uint32_t kSecTableOffset = kOptOffset + kOptSize;
    constexpr std::uint32_t kTextRva = 0x1000u;
    constexpr std::uint32_t kTextRaw = 0x400u;
    constexpr std::uint32_t kTextSize = 0x200u;
    constexpr std::uint32_t kRsrcRva = 0x2000u;
    const std::uint32_t kRsrcRaw = spec.overlapSections ? 0x500u : 0x600u;

    const std::vector<std::uint8_t> verBlob = BuildVersionInfoBlob(spec);

    // Build .rsrc section: L1 (2 entries: RT_ICON + RT_VERSION) -> L2 (Id 1) -> L3 (Lang) -> DataEntry -> verBlob
    std::vector<std::uint8_t> rsrc;
    auto pushDir = [&](std::uint16_t named, std::uint16_t ids) {
        AppendU32(rsrc, 0u);
        AppendU32(rsrc, 0u);
        AppendU16(rsrc, 0u);
        AppendU16(rsrc, 0u);
        AppendU16(rsrc, named);
        AppendU16(rsrc, ids);
    };
    const std::uint16_t l1Count = spec.includeVersionResource ? 2u : 1u;
    pushDir(0u, l1Count);
    const std::uint32_t l2Offset = static_cast<std::uint32_t>(16u + l1Count * 8u);
    const std::uint32_t l3Offset = l2Offset + 24u;
    const std::uint32_t dataEntryOffset = l3Offset + 24u;
    const std::uint32_t verDataRelOffset = dataEntryOffset + 16u;

    // L1 entry 0: dummy RT_ICON (3)
    AppendU32(rsrc, 3u);
    AppendU32(rsrc, 0x80000000u | l2Offset);
    if (spec.includeVersionResource) {
        AppendU32(rsrc, 16u); // RT_VERSION
        AppendU32(rsrc, 0x80000000u | l2Offset);
    }
    // L2: Id 1 -> L3
    pushDir(0u, 1u);
    AppendU32(rsrc, 1u);
    AppendU32(rsrc, 0x80000000u | l3Offset);
    // L3: Lang 0x0409 -> DataEntry (or forged level-4 subdir)
    pushDir(0u, 1u);
    AppendU32(rsrc, 0x0409u);
    AppendU32(rsrc, spec.level4Subdir ? (0x80000000u | dataEntryOffset) : dataEntryOffset);
    // IMAGE_RESOURCE_DATA_ENTRY
    const std::uint32_t dataRva = spec.forgeDataEntryRva ? 0x9000u : (kRsrcRva + verDataRelOffset);
    const std::uint32_t dataSize =
        spec.oversizeVersionResource ? (64u * 1024u + 4u) : static_cast<std::uint32_t>(verBlob.size());
    AppendU32(rsrc, dataRva);
    AppendU32(rsrc, dataSize);
    AppendU32(rsrc, 0u);
    AppendU32(rsrc, 0u);
    rsrc.insert(rsrc.end(), verBlob.begin(), verBlob.end());
    if (spec.oversizeVersionResource) { rsrc.resize(verDataRelOffset + dataSize, 0u); }

    const std::uint32_t rsrcVirtualSize = static_cast<std::uint32_t>(rsrc.size());
    const std::uint32_t rsrcRawSize = ((rsrcVirtualSize + 0x1FFu) / 0x200u) * 0x200u;
    rsrc.resize(rsrcRawSize, 0u);

    std::vector<std::uint8_t> image(static_cast<std::size_t>(kRsrcRaw) + rsrcRawSize, 0u);
    // DOS header
    WriteU16(image, 0u, 0x5A4Du);
    WriteU32(image, 0x3Cu, kPeOffset);
    // PE signature & COFF header
    WriteU32(image, kPeOffset, 0x00004550u);
    WriteU16(image, kPeOffset + 4u, spec.machine);
    WriteU16(image, kPeOffset + 6u, 2u); // NumberOfSections
    WriteU16(image, kPeOffset + 20u, kOptSize);
    WriteU16(image, kPeOffset + 22u, spec.characteristics);
    // OptionalHeader64
    WriteU16(image, kOptOffset, spec.optMagic);
    WriteU16(image, kOptOffset + 0x44u, spec.subsystem);
    WriteU32(image, kOptOffset + 0x6Cu, spec.numberOfRvaAndSizes);
    WriteU32(image, kOptOffset + 0x80u, kRsrcRva);
    WriteU32(image, kOptOffset + 0x84u, rsrcVirtualSize);
    // Section 0: .text
    WriteU32(image, kSecTableOffset + 8u, kTextSize);
    WriteU32(image, kSecTableOffset + 12u, kTextRva);
    WriteU32(image, kSecTableOffset + 16u, kTextSize);
    WriteU32(image, kSecTableOffset + 20u, kTextRaw);
    // Section 1: .rsrc
    const std::size_t rsrcSec = kSecTableOffset + 40u;
    WriteU32(image, rsrcSec + 8u, rsrcVirtualSize);
    WriteU32(image, rsrcSec + 12u, kRsrcRva);
    WriteU32(image, rsrcSec + 16u, rsrcRawSize);
    WriteU32(image, rsrcSec + 20u, kRsrcRaw);

    std::copy(rsrc.begin(), rsrc.end(), image.begin() + kRsrcRaw);
    return image;
}

} // namespace

TEST_CASE("VerifyPeVersionInfo accepts valid PE32+ with 040904B0, lowercase key, and 080404B0") {
    const SemVer expected{1, 0, 0};
    const SemVer current{0, 9, 1};

    {
        const auto pe = BuildPeImage(PeSpec{});
        const auto res = VerifyPeVersionInfo(pe, expected, current);
        REQUIRE(res.Ok());
        CHECK(res.info.fileVersion == expected);
        CHECK(res.info.productVersion == expected);
        CHECK(res.info.translationKey == L"040904B0");
        CHECK(res.info.productName == L"VisPick");
        CHECK(res.info.originalFilename == L"VisPick.exe");
        CHECK(res.info.internalName == L"VisPick");
        CHECK(res.info.fileVersionString == L"1.0.0");
        CHECK(res.info.productVersionString == L"1.0.0");
    }

    {
        PeSpec lowerSpec;
        lowerSpec.tables[0].key = L"040904b0";
        const auto res = VerifyPeVersionInfo(BuildPeImage(lowerSpec), expected, current);
        REQUIRE(res.Ok());
        CHECK(res.info.translationKey == L"040904B0");
    }

    {
        PeSpec zhSpec;
        zhSpec.tables[0].key = L"080404B0";
        zhSpec.translations = {{0x0804u, 0x04B0u}};
        const auto res = VerifyPeVersionInfo(BuildPeImage(zhSpec), expected, current);
        REQUIRE(res.Ok());
        CHECK(res.info.translationKey == L"080404B0");
    }

    {
        PeSpec dualSpec;
        TableSpec zh = dualSpec.tables[0];
        zh.key = L"080404B0";
        zh.fileDescription = L"VisPick 截图工具";
        dualSpec.tables.push_back(zh);
        dualSpec.translations = {{0x0409u, 0x04B0u}, {0x0804u, 0x04B0u}};
        CHECK(VerifyPeVersionInfo(BuildPeImage(dualSpec), expected, current).Ok());
    }
}

TEST_CASE("VerifyPeVersionInfo rejects invalid PE headers, x86, DLL, overlapping sections, and bad resources") {
    const SemVer expected{1, 0, 0};
    const SemVer current{0, 9, 1};

    CHECK(VerifyPeVersionInfo({}, expected, current).error == PeVerifyError::TooSmall);

    auto badDos = BuildPeImage(PeSpec{});
    WriteU32(badDos, 0x3Cu, 32u); // e_lfanew < 64
    CHECK(VerifyPeVersionInfo(badDos, expected, current).error == PeVerifyError::InvalidDosHeader);

    PeSpec x86Spec;
    x86Spec.machine = 0x014Cu;
    CHECK(VerifyPeVersionInfo(BuildPeImage(x86Spec), expected, current).error == PeVerifyError::InvalidMachine);

    PeSpec dllSpec;
    dllSpec.characteristics = 0x2002u;
    CHECK(VerifyPeVersionInfo(BuildPeImage(dllSpec), expected, current).error == PeVerifyError::InvalidCharacteristics);

    PeSpec consoleSpec;
    consoleSpec.subsystem = 3u;
    CHECK(VerifyPeVersionInfo(BuildPeImage(consoleSpec), expected, current).error == PeVerifyError::InvalidSubsystem);

    PeSpec pe32Spec;
    pe32Spec.optMagic = 0x010Bu;
    CHECK(VerifyPeVersionInfo(BuildPeImage(pe32Spec), expected, current).error == PeVerifyError::InvalidOptionalHeader);

    PeSpec fewDirsSpec;
    fewDirsSpec.numberOfRvaAndSizes = 2u;
    CHECK(VerifyPeVersionInfo(BuildPeImage(fewDirsSpec), expected, current).error ==
          PeVerifyError::InvalidDataDirectories);

    PeSpec overlapSpec;
    overlapSpec.overlapSections = true;
    CHECK(VerifyPeVersionInfo(BuildPeImage(overlapSpec), expected, current).error ==
          PeVerifyError::OverlappingSections);

    PeSpec noVerSpec;
    noVerSpec.includeVersionResource = false;
    CHECK(VerifyPeVersionInfo(BuildPeImage(noVerSpec), expected, current).error ==
          PeVerifyError::MissingVersionResource);

    PeSpec fakeRvaSpec;
    fakeRvaSpec.forgeDataEntryRva = true;
    CHECK(VerifyPeVersionInfo(BuildPeImage(fakeRvaSpec), expected, current).error ==
          PeVerifyError::InvalidVersionResourceLocation);

    PeSpec hugeVerSpec;
    hugeVerSpec.oversizeVersionResource = true;
    CHECK(VerifyPeVersionInfo(BuildPeImage(hugeVerSpec), expected, current).error ==
          PeVerifyError::VersionResourceTooLarge);

    PeSpec deepTreeSpec;
    deepTreeSpec.level4Subdir = true;
    CHECK(VerifyPeVersionInfo(BuildPeImage(deepTreeSpec), expected, current).error ==
          PeVerifyError::InvalidResourceTree);
}

TEST_CASE("VerifyPeVersionInfo rejects malformed VS_VERSIONINFO, downgrades, and table/identity conflicts") {
    const SemVer expected{1, 0, 0};
    const SemVer current{0, 9, 1};

    // wLength == 0 loop trap
    PeSpec zeroLenSpec;
    zeroLenSpec.zeroChildWLength = true;
    CHECK(VerifyPeVersionInfo(BuildPeImage(zeroLenSpec), expected, current).error == PeVerifyError::InvalidVersionInfo);

    // Block count limit (> 128 blocks)
    PeSpec bombSpec;
    bombSpec.tables[0].extraDummyEntries = 130u;
    CHECK(VerifyPeVersionInfo(BuildPeImage(bombSpec), expected, current).error ==
          PeVerifyError::VersionBlockLimitExceeded);

    // Wrong wType == 0 on String entry
    PeSpec wrongTypeSpec;
    wrongTypeSpec.tables[0].productNameType = 0u;
    CHECK(VerifyPeVersionInfo(BuildPeImage(wrongTypeSpec), expected, current).error ==
          PeVerifyError::InvalidStringValue);

    // Embedded NUL inside String value
    PeSpec nulSpec;
    nulSpec.tables[0].productName = std::wstring(L"VisPick\0Evil", 12u);
    CHECK(VerifyPeVersionInfo(BuildPeImage(nulSpec), expected, current).error == PeVerifyError::InvalidStringValue);

    // Fixed version build != 0 or downgrade/same-version
    PeSpec buildNonZeroSpec;
    buildNonZeroSpec.fileBuild = 1u;
    CHECK(VerifyPeVersionInfo(BuildPeImage(buildNonZeroSpec), expected, current).error ==
          PeVerifyError::VersionMismatch);

    PeSpec downgradeSpec;
    downgradeSpec.fileVer = SemVer{0, 9, 1};
    downgradeSpec.prodVer = SemVer{0, 9, 1};
    downgradeSpec.tables[0].fileVersion = L"0.9.1";
    downgradeSpec.tables[0].productVersion = L"0.9.1";
    CHECK(VerifyPeVersionInfo(BuildPeImage(downgradeSpec), SemVer{0, 9, 1}, SemVer{0, 9, 1}).error ==
          PeVerifyError::VersionDowngrade);
    CHECK(VerifyPeVersionInfo(BuildPeImage(downgradeSpec), SemVer{0, 9, 1}, SemVer{0, 9, 2}).error ==
          PeVerifyError::VersionDowngrade);

    // Bad fixed OS / type / signature
    PeSpec badOsSpec;
    badOsSpec.fileOs = 0x00000004u;
    CHECK(VerifyPeVersionInfo(BuildPeImage(badOsSpec), expected, current).error == PeVerifyError::InvalidFixedFileInfo);

    // Non-Unicode codePage in Translation
    PeSpec ansiCpSpec;
    ansiCpSpec.tables[0].key = L"040904E4";
    ansiCpSpec.translations = {{0x0409u, 0x04E4u}};
    CHECK(VerifyPeVersionInfo(BuildPeImage(ansiCpSpec), expected, current).error == PeVerifyError::InvalidTranslation);

    // Missing Translation
    PeSpec noTransSpec;
    noTransSpec.includeTranslation = false;
    CHECK(VerifyPeVersionInfo(BuildPeImage(noTransSpec), expected, current).error == PeVerifyError::MissingTranslation);

    // Multi-table conflict
    PeSpec conflictSpec;
    TableSpec badSecond = conflictSpec.tables[0];
    badSecond.key = L"080404B0";
    badSecond.productName = L"OtherApp";
    conflictSpec.tables.push_back(badSecond);
    conflictSpec.translations = {{0x0409u, 0x04B0u}, {0x0804u, 0x04B0u}};
    CHECK(VerifyPeVersionInfo(BuildPeImage(conflictSpec), expected, current).error ==
          PeVerifyError::ConflictingStringTables);

    // Identity mismatch
    PeSpec badIdentSpec;
    badIdentSpec.tables[0].originalFilename = L"Fake.exe";
    CHECK(VerifyPeVersionInfo(BuildPeImage(badIdentSpec), expected, current).error == PeVerifyError::IdentityMismatch);
}
