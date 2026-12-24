#include "update/UpdatePeVerify.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace vispick::update {
namespace {

static_assert(sizeof(wchar_t) == 2u, "VisPick PE verification expects 16-bit UTF-16 wchar_t.");

constexpr std::uint16_t kDosMagicMz = 0x5A4Du;
constexpr std::uint32_t kPeSignature = 0x00004550u;
constexpr std::uint16_t kMachineAmd64 = 0x8664u;
constexpr std::uint16_t kCharExecutableImage = 0x0002u;
constexpr std::uint16_t kCharDll = 0x2000u;
constexpr std::uint16_t kPe32PlusMagic = 0x020Bu;
constexpr std::uint16_t kSubsystemWindowsGui = 2u;
constexpr std::uint16_t kMaxSections = 96u;
constexpr std::size_t kMinDosHeaderBytes = 64u;
constexpr std::size_t kCoffHeaderBytes = 20u;
constexpr std::size_t kOptionalHeader64FixedBytes = 112u;
constexpr std::size_t kDataDirectoryEntryBytes = 8u;
constexpr std::size_t kMaxDataDirectories = 16u;
constexpr std::size_t kSectionHeaderBytes = 40u;
constexpr std::size_t kResourceDirectoryBytes = 16u;
constexpr std::size_t kResourceDirEntryBytes = 8u;
constexpr std::size_t kResourceDataEntryBytes = 16u;
constexpr std::uint32_t kResourceHighBit = 0x80000000u;
constexpr std::uint32_t kResourceTypeVersion = 16u;
constexpr std::uint32_t kResourceVersionId = 1u;
constexpr std::size_t kMaxResourceNodes = 256u;
constexpr std::uint32_t kMaxVersionResourceBytes = 64u * 1024u;
constexpr std::size_t kMaxVersionBlocks = 128u;
constexpr std::size_t kMaxVersionDepth = 4u;
constexpr std::uint16_t kFixedFileInfoBytes = 52u;
constexpr std::uint32_t kFixedFileInfoSignature = 0xFEEF04BDu;
constexpr std::uint32_t kFileOsNtWindows32 = 0x00040004u;
constexpr std::uint32_t kFileTypeApp = 0x00000001u;
constexpr std::uint16_t kUnicodeCodePage = 0x04B0u;

[[nodiscard]] std::optional<std::size_t> CheckedAdd(std::size_t a, std::size_t b) noexcept {
    if (b > std::numeric_limits<std::size_t>::max() - a) { return std::nullopt; }
    return a + b;
}

[[nodiscard]] std::optional<std::uint32_t> CheckedAddU32(std::uint32_t a, std::uint32_t b) noexcept {
    if (b > std::numeric_limits<std::uint32_t>::max() - a) { return std::nullopt; }
    return a + b;
}

[[nodiscard]] std::optional<std::size_t> AlignUp4(std::size_t value) noexcept {
    const auto bumped = CheckedAdd(value, 3u);
    if (!bumped.has_value()) { return std::nullopt; }
    return *bumped & ~std::size_t{3u};
}

class SpanReader {
public:
    explicit SpanReader(std::span<const std::uint8_t> data) noexcept : data_(data) {}

    [[nodiscard]] std::size_t Size() const noexcept { return data_.size(); }

    [[nodiscard]] bool CanRead(std::size_t offset, std::size_t count) const noexcept {
        return offset <= data_.size() && count <= data_.size() - offset;
    }

    [[nodiscard]] std::optional<std::uint16_t> ReadU16LE(std::size_t offset) const noexcept {
        if (!CanRead(offset, 2u)) { return std::nullopt; }
        return static_cast<std::uint16_t>(static_cast<std::uint16_t>(data_[offset]) |
                                          (static_cast<std::uint16_t>(data_[offset + 1u]) << 8u));
    }

    [[nodiscard]] std::optional<std::uint32_t> ReadU32LE(std::size_t offset) const noexcept {
        if (!CanRead(offset, 4u)) { return std::nullopt; }
        return static_cast<std::uint32_t>(data_[offset]) | (static_cast<std::uint32_t>(data_[offset + 1u]) << 8u) |
               (static_cast<std::uint32_t>(data_[offset + 2u]) << 16u) |
               (static_cast<std::uint32_t>(data_[offset + 3u]) << 24u);
    }

    [[nodiscard]] std::optional<std::span<const std::uint8_t>> Slice(std::size_t offset,
                                                                     std::size_t count) const noexcept {
        if (!CanRead(offset, count)) { return std::nullopt; }
        return data_.subspan(offset, count);
    }

    [[nodiscard]] std::optional<std::pair<std::wstring, std::size_t>>
    ReadNullTerminatedUtf16(std::size_t offset, std::size_t limit, std::size_t maxChars = 256u) const {
        if (offset > limit || limit > data_.size()) { return std::nullopt; }
        std::wstring text;
        std::size_t cursor = offset;
        while (cursor + 2u <= limit) {
            const auto unit = ReadU16LE(cursor);
            if (!unit.has_value()) { return std::nullopt; }
            cursor += 2u;
            if (*unit == 0u) { return std::make_pair(std::move(text), cursor); }
            if (text.size() >= maxChars) { return std::nullopt; }
            text.push_back(static_cast<wchar_t>(*unit));
        }
        return std::nullopt;
    }

private:
    std::span<const std::uint8_t> data_;
};

struct SectionSpan {
    std::uint32_t virtualAddress = 0;
    std::uint32_t mappedVirtualSize = 0;
    std::uint32_t rawOffset = 0;
    std::uint32_t rawSize = 0;
};

[[nodiscard]] std::optional<std::size_t> RvaToFileOffset(const std::vector<SectionSpan>& sections, std::size_t fileSize,
                                                         std::uint32_t rva, std::uint32_t byteLength) noexcept {
    if (byteLength == 0u || !CheckedAddU32(rva, byteLength).has_value()) { return std::nullopt; }
    std::optional<std::size_t> matchedOffset;
    for (const auto& sec : sections) {
        if (sec.rawSize == 0u || sec.mappedVirtualSize == 0u) { continue; }
        if (rva < sec.virtualAddress) { continue; }
        const std::uint32_t delta = rva - sec.virtualAddress;
        if (delta > sec.mappedVirtualSize || byteLength > sec.mappedVirtualSize - delta) { continue; }
        if (delta > sec.rawSize || byteLength > sec.rawSize - delta) { continue; }
        const auto fileOffset32 = CheckedAddU32(sec.rawOffset, delta);
        if (!fileOffset32.has_value()) { return std::nullopt; }
        const auto fileOffset = static_cast<std::size_t>(*fileOffset32);
        const auto fileEnd = CheckedAdd(fileOffset, static_cast<std::size_t>(byteLength));
        if (!fileEnd.has_value() || *fileEnd > fileSize) { return std::nullopt; }
        if (matchedOffset.has_value()) { return std::nullopt; }
        matchedOffset = fileOffset;
    }
    return matchedOffset;
}

[[nodiscard]] PeVerifyResult MakeError(PeVerifyError code, std::string_view message) {
    return PeVerifyResult{code, std::string(message), {}};
}

[[nodiscard]] std::optional<std::wstring> NormalizeHex8Wide(std::wstring_view key) {
    if (key.size() != 8u) { return std::nullopt; }
    std::wstring out;
    out.reserve(8u);
    for (const wchar_t ch : key) {
        if (ch >= L'0' && ch <= L'9') {
            out.push_back(ch);
        } else if (ch >= L'a' && ch <= L'f') {
            out.push_back(static_cast<wchar_t>(L'A' + (ch - L'a')));
        } else if (ch >= L'A' && ch <= L'F') {
            out.push_back(ch);
        } else {
            return std::nullopt;
        }
    }
    return out;
}

[[nodiscard]] std::wstring FormatTranslationKey(std::uint16_t langId, std::uint16_t codePage) {
    constexpr std::array<wchar_t, 16> kHex = {L'0', L'1', L'2', L'3', L'4', L'5', L'6', L'7',
                                              L'8', L'9', L'A', L'B', L'C', L'D', L'E', L'F'};
    std::wstring out;
    out.reserve(8u);
    const std::uint32_t combined = (static_cast<std::uint32_t>(langId) << 16u) | static_cast<std::uint32_t>(codePage);
    for (int shift = 28; shift >= 0; shift -= 4) {
        out.push_back(kHex[(combined >> static_cast<unsigned int>(shift)) & 0xFu]);
    }
    return out;
}

struct VersionNode {
    std::uint16_t length = 0;
    std::uint16_t valueLength = 0;
    std::uint16_t type = 0;
    std::wstring key;
    std::size_t blockEnd = 0;
    std::size_t valueOffset = 0;
    std::size_t valueByteLength = 0;
    std::size_t childrenOffset = 0;
};

[[nodiscard]] PeVerifyError ParseVersionNode(const SpanReader& reader, std::size_t offset, std::size_t parentEnd,
                                             std::size_t depth, std::size_t& blockCount, VersionNode& out) {
    if (depth > kMaxVersionDepth || blockCount >= kMaxVersionBlocks) {
        return PeVerifyError::VersionBlockLimitExceeded;
    }
    ++blockCount;
    if ((offset & 3u) != 0u || offset > parentEnd || parentEnd - offset < 6u) {
        return PeVerifyError::InvalidVersionInfo;
    }
    const auto wLength = reader.ReadU16LE(offset);
    const auto wValueLength = reader.ReadU16LE(offset + 2u);
    const auto wType = reader.ReadU16LE(offset + 4u);
    if (!wLength.has_value() || !wValueLength.has_value() || !wType.has_value()) {
        return PeVerifyError::InvalidVersionInfo;
    }
    if (*wLength < 6u || *wType > 1u || static_cast<std::size_t>(*wLength) > parentEnd - offset) {
        return PeVerifyError::InvalidVersionInfo;
    }
    const std::size_t blockEnd = offset + static_cast<std::size_t>(*wLength);
    const auto keyInfo = reader.ReadNullTerminatedUtf16(offset + 6u, blockEnd, 128u);
    if (!keyInfo.has_value()) { return PeVerifyError::InvalidVersionInfo; }

    const std::size_t keyEnd = keyInfo->second;
    const std::size_t valueByteLen =
        (*wType == 0u) ? static_cast<std::size_t>(*wValueLength) : static_cast<std::size_t>(*wValueLength) * 2u;

    std::size_t valueOffset = keyEnd;
    std::size_t childrenOffset = blockEnd;
    if (valueByteLen == 0u) {
        if (keyEnd < blockEnd) {
            const auto aligned = AlignUp4(keyEnd);
            if (!aligned.has_value() || *aligned > blockEnd) { return PeVerifyError::InvalidVersionInfo; }
            valueOffset = *aligned;
            childrenOffset = *aligned;
        }
    } else {
        const auto alignedValue = AlignUp4(keyEnd);
        if (!alignedValue.has_value() || *alignedValue > blockEnd || valueByteLen > blockEnd - *alignedValue) {
            return PeVerifyError::InvalidVersionInfo;
        }
        valueOffset = *alignedValue;
        const std::size_t valueEnd = valueOffset + valueByteLen;
        if (valueEnd < blockEnd) {
            const auto alignedChildren = AlignUp4(valueEnd);
            if (!alignedChildren.has_value() || *alignedChildren > blockEnd) {
                return PeVerifyError::InvalidVersionInfo;
            }
            childrenOffset = *alignedChildren;
        }
    }

    out.length = *wLength;
    out.valueLength = *wValueLength;
    out.type = *wType;
    out.key = std::move(keyInfo->first);
    out.blockEnd = blockEnd;
    out.valueOffset = valueOffset;
    out.valueByteLength = valueByteLen;
    out.childrenOffset = childrenOffset;
    return PeVerifyError::None;
}

template <typename Callback>
[[nodiscard]] PeVerifyError ForEachVersionChild(const SpanReader& reader, const VersionNode& parent, std::size_t depth,
                                                std::size_t& blockCount, Callback&& onChild) {
    std::size_t childStart = parent.childrenOffset;
    while (childStart < parent.blockEnd) {
        VersionNode child;
        if (const PeVerifyError err = ParseVersionNode(reader, childStart, parent.blockEnd, depth, blockCount, child);
            err != PeVerifyError::None) {
            return err;
        }
        if (const PeVerifyError err = onChild(child); err != PeVerifyError::None) { return err; }
        const auto next = AlignUp4(child.blockEnd);
        if (!next.has_value() || *next <= childStart) { return PeVerifyError::InvalidVersionInfo; }
        if (child.blockEnd == parent.blockEnd || *next == parent.blockEnd) { break; }
        if (*next > parent.blockEnd) { return PeVerifyError::InvalidVersionInfo; }
        childStart = *next;
    }
    return PeVerifyError::None;
}

struct ParsedStringTable {
    std::wstring normalizedKey;
    std::optional<std::wstring> productName;
    std::optional<std::wstring> originalFilename;
    std::optional<std::wstring> internalName;
    std::optional<std::wstring> fileVersion;
    std::optional<std::wstring> productVersion;
    std::vector<std::wstring> seenKeys;
};

[[nodiscard]] PeVerifyError ParseStringTable(const SpanReader& reader, const VersionNode& tableNode,
                                             std::size_t& blockCount, ParsedStringTable& out) {
    if (tableNode.valueLength != 0u) { return PeVerifyError::InvalidVersionInfo; }
    const auto normalized = NormalizeHex8Wide(tableNode.key);
    if (!normalized.has_value()) { return PeVerifyError::InvalidVersionInfo; }
    out.normalizedKey = *normalized;

    return ForEachVersionChild(reader, tableNode, 4u, blockCount, [&](const VersionNode& entry) -> PeVerifyError {
        if (entry.type != 1u || entry.childrenOffset < entry.blockEnd) { return PeVerifyError::InvalidStringValue; }
        if (std::find(out.seenKeys.begin(), out.seenKeys.end(), entry.key) != out.seenKeys.end()) {
            return PeVerifyError::ConflictingStringTables;
        }
        out.seenKeys.push_back(entry.key);

        std::wstring value;
        value.reserve(entry.valueLength);
        for (std::size_t i = 0; i < static_cast<std::size_t>(entry.valueLength); ++i) {
            const auto unit = reader.ReadU16LE(entry.valueOffset + i * 2u);
            if (!unit.has_value()) { return PeVerifyError::InvalidStringValue; }
            value.push_back(static_cast<wchar_t>(*unit));
        }
        if (!value.empty() && value.back() == L'\0') { value.pop_back(); }
        if (value.find(L'\0') != std::wstring::npos) { return PeVerifyError::InvalidStringValue; }

        if (entry.key == L"ProductName") {
            out.productName = std::move(value);
        } else if (entry.key == L"OriginalFilename") {
            out.originalFilename = std::move(value);
        } else if (entry.key == L"InternalName") {
            out.internalName = std::move(value);
        } else if (entry.key == L"FileVersion") {
            out.fileVersion = std::move(value);
        } else if (entry.key == L"ProductVersion") {
            out.productVersion = std::move(value);
        }
        return PeVerifyError::None;
    });
}

[[nodiscard]] PeVerifyError ParseVarFileInfo(const SpanReader& reader, const VersionNode& varFileNode,
                                             std::size_t& blockCount, std::vector<std::wstring>& translations) {
    if (varFileNode.valueLength != 0u) { return PeVerifyError::InvalidVersionInfo; }
    bool seenTranslation = false;
    const PeVerifyError err =
        ForEachVersionChild(reader, varFileNode, 3u, blockCount, [&](const VersionNode& varNode) -> PeVerifyError {
            if (varNode.key != L"Translation" || seenTranslation) { return PeVerifyError::InvalidTranslation; }
            seenTranslation = true;
            if (varNode.type != 0u || varNode.valueByteLength < 4u || (varNode.valueByteLength % 4u) != 0u ||
                varNode.childrenOffset < varNode.blockEnd) {
                return PeVerifyError::InvalidTranslation;
            }
            for (std::size_t off = 0; off < varNode.valueByteLength; off += 4u) {
                const auto langId = reader.ReadU16LE(varNode.valueOffset + off);
                const auto codePage = reader.ReadU16LE(varNode.valueOffset + off + 2u);
                if (!langId.has_value() || !codePage.has_value() || *codePage != kUnicodeCodePage) {
                    return PeVerifyError::InvalidTranslation;
                }
                const std::wstring key = FormatTranslationKey(*langId, *codePage);
                if (std::find(translations.begin(), translations.end(), key) != translations.end()) {
                    return PeVerifyError::InvalidTranslation;
                }
                translations.push_back(key);
            }
            return PeVerifyError::None;
        });
    if (err != PeVerifyError::None) { return err; }
    return seenTranslation ? PeVerifyError::None : PeVerifyError::MissingTranslation;
}

[[nodiscard]] PeVerifyResult ExtractVersionResourceSpan(const SpanReader& reader,
                                                        const std::vector<SectionSpan>& sections, std::uint32_t rsrcRva,
                                                        std::uint32_t rsrcSize,
                                                        std::span<const std::uint8_t>& outVersionBytes) {
    if (rsrcRva == 0u || rsrcSize < kResourceDirectoryBytes) {
        return MakeError(PeVerifyError::MissingResourceDirectory, "Missing or truncated resource directory");
    }
    const auto rsrcFileBase = RvaToFileOffset(sections, reader.Size(), rsrcRva, rsrcSize);
    if (!rsrcFileBase.has_value()) {
        return MakeError(PeVerifyError::MissingResourceDirectory, "Resource directory does not map into one section");
    }

    std::size_t nodeCount = 0;
    auto readDirHeader = [&](std::uint32_t relOffset, std::uint16_t& namedCount,
                             std::uint16_t& idCount) -> PeVerifyError {
        if (nodeCount >= kMaxResourceNodes) { return PeVerifyError::ResourceLimitExceeded; }
        ++nodeCount;
        const auto dirEnd = CheckedAddU32(relOffset, static_cast<std::uint32_t>(kResourceDirectoryBytes));
        if (!dirEnd.has_value() || *dirEnd > rsrcSize) { return PeVerifyError::InvalidResourceTree; }
        const std::size_t absOffset = *rsrcFileBase + static_cast<std::size_t>(relOffset);
        const auto named = reader.ReadU16LE(absOffset + 12u);
        const auto ids = reader.ReadU16LE(absOffset + 14u);
        if (!named.has_value() || !ids.has_value()) { return PeVerifyError::InvalidResourceTree; }
        const std::size_t totalEntries = static_cast<std::size_t>(*named) + static_cast<std::size_t>(*ids);
        if (totalEntries > kMaxResourceNodes - nodeCount) { return PeVerifyError::ResourceLimitExceeded; }
        const std::size_t entriesBytes = totalEntries * kResourceDirEntryBytes;
        if (entriesBytes > static_cast<std::size_t>(rsrcSize) - static_cast<std::size_t>(*dirEnd)) {
            return PeVerifyError::InvalidResourceTree;
        }
        namedCount = *named;
        idCount = *ids;
        return PeVerifyError::None;
    };

    // Level 1: Resource Type directory -> unique RT_VERSION (16).
    std::uint16_t l1Named = 0;
    std::uint16_t l1Ids = 0;
    if (const auto err = readDirHeader(0u, l1Named, l1Ids); err != PeVerifyError::None) {
        return MakeError(err, "Failed reading root resource directory");
    }
    const std::size_t l1Total = static_cast<std::size_t>(l1Named) + static_cast<std::size_t>(l1Ids);
    std::optional<std::uint32_t> l2RelOffset;
    for (std::size_t i = 0; i < l1Total; ++i) {
        ++nodeCount;
        const std::size_t entryOff = *rsrcFileBase + kResourceDirectoryBytes + i * kResourceDirEntryBytes;
        const auto nameOrId = reader.ReadU32LE(entryOff);
        const auto offsetToData = reader.ReadU32LE(entryOff + 4u);
        if (!nameOrId.has_value() || !offsetToData.has_value()) {
            return MakeError(PeVerifyError::InvalidResourceTree, "Malformed Level 1 resource entry");
        }
        if (*nameOrId == kResourceTypeVersion) {
            if (l2RelOffset.has_value()) {
                return MakeError(PeVerifyError::InvalidResourceTree, "Duplicate RT_VERSION directory");
            }
            if ((*offsetToData & kResourceHighBit) == 0u) {
                return MakeError(PeVerifyError::InvalidResourceTree, "RT_VERSION must be a subdirectory");
            }
            l2RelOffset = *offsetToData & ~kResourceHighBit;
        }
    }
    if (!l2RelOffset.has_value()) {
        return MakeError(PeVerifyError::MissingVersionResource, "RT_VERSION resource not found");
    }
    if (*l2RelOffset < kResourceDirectoryBytes) {
        return MakeError(PeVerifyError::InvalidResourceTree, "Cyclic Level 2 resource directory");
    }

    // Level 2: Name/ID directory -> unique Id (1).
    std::uint16_t l2Named = 0;
    std::uint16_t l2Ids = 0;
    if (const auto err = readDirHeader(*l2RelOffset, l2Named, l2Ids); err != PeVerifyError::None) {
        return MakeError(err, "Failed reading RT_VERSION directory");
    }
    if (l2Named != 0u || l2Ids != 1u) {
        return MakeError(PeVerifyError::InvalidResourceTree, "RT_VERSION must contain exactly one Id entry");
    }
    ++nodeCount;
    const std::size_t l2EntryOff = *rsrcFileBase + static_cast<std::size_t>(*l2RelOffset) + kResourceDirectoryBytes;
    const auto l2Id = reader.ReadU32LE(l2EntryOff);
    const auto l2Next = reader.ReadU32LE(l2EntryOff + 4u);
    if (!l2Id.has_value() || !l2Next.has_value() || *l2Id != kResourceVersionId || (*l2Next & kResourceHighBit) == 0u) {
        return MakeError(PeVerifyError::InvalidResourceTree, "RT_VERSION entry must be Id 1 subdirectory");
    }
    const std::uint32_t l3RelOffset = *l2Next & ~kResourceHighBit;
    if (l3RelOffset < kResourceDirectoryBytes || l3RelOffset == *l2RelOffset) {
        return MakeError(PeVerifyError::InvalidResourceTree, "Cyclic Level 3 resource directory");
    }

    // Level 3: Language directory -> unique leaf IMAGE_RESOURCE_DATA_ENTRY.
    std::uint16_t l3Named = 0;
    std::uint16_t l3Ids = 0;
    if (const auto err = readDirHeader(l3RelOffset, l3Named, l3Ids); err != PeVerifyError::None) {
        return MakeError(err, "Failed reading language directory");
    }
    if (l3Named != 0u || l3Ids != 1u) {
        return MakeError(PeVerifyError::InvalidResourceTree, "Version resource must have exactly one language leaf");
    }
    ++nodeCount;
    const std::size_t l3EntryOff = *rsrcFileBase + static_cast<std::size_t>(l3RelOffset) + kResourceDirectoryBytes;
    const auto l3Lang = reader.ReadU32LE(l3EntryOff);
    const auto l3Leaf = reader.ReadU32LE(l3EntryOff + 4u);
    if (!l3Lang.has_value() || !l3Leaf.has_value() || (*l3Lang & kResourceHighBit) != 0u ||
        (*l3Leaf & kResourceHighBit) != 0u) {
        return MakeError(PeVerifyError::InvalidResourceTree, "Version language entry must be a leaf data entry");
    }

    const auto leafEnd = CheckedAddU32(*l3Leaf, static_cast<std::uint32_t>(kResourceDataEntryBytes));
    if (!leafEnd.has_value() || *leafEnd > rsrcSize) {
        return MakeError(PeVerifyError::InvalidResourceTree, "Resource data entry out of bounds");
    }
    const std::size_t leafAbsOff = *rsrcFileBase + static_cast<std::size_t>(*l3Leaf);
    const auto dataRva = reader.ReadU32LE(leafAbsOff);
    const auto dataSize = reader.ReadU32LE(leafAbsOff + 4u);
    const auto reserved = reader.ReadU32LE(leafAbsOff + 12u);
    if (!dataRva.has_value() || !dataSize.has_value() || !reserved.has_value() || *reserved != 0u) {
        return MakeError(PeVerifyError::InvalidResourceTree, "Malformed IMAGE_RESOURCE_DATA_ENTRY");
    }
    if (*dataSize == 0u || *dataSize > kMaxVersionResourceBytes) {
        return MakeError(PeVerifyError::VersionResourceTooLarge, "Version resource size must be in (0, 64 KiB]");
    }
    const auto dataFileOffset = RvaToFileOffset(sections, reader.Size(), *dataRva, *dataSize);
    if (!dataFileOffset.has_value()) {
        return MakeError(PeVerifyError::InvalidVersionResourceLocation, "Version resource RVA does not map to section");
    }
    const auto slice = reader.Slice(*dataFileOffset, static_cast<std::size_t>(*dataSize));
    if (!slice.has_value()) {
        return MakeError(PeVerifyError::InvalidVersionResourceLocation, "Version resource slice out of file bounds");
    }
    outVersionBytes = *slice;
    return {};
}

} // namespace

PeVerifyResult VerifyPeVersionInfo(std::span<const std::uint8_t> peBytes, SemVer expectedVersion,
                                   SemVer currentVersion) {
    const SpanReader reader(peBytes);
    if (reader.Size() < kMinDosHeaderBytes) {
        return MakeError(PeVerifyError::TooSmall, "PE image smaller than DOS header");
    }

    const auto dosMagic = reader.ReadU16LE(0u);
    const auto lfanew = reader.ReadU32LE(0x3Cu);
    if (!dosMagic.has_value() || *dosMagic != kDosMagicMz || !lfanew.has_value() || *lfanew < kMinDosHeaderBytes ||
        (*lfanew & 0x80000000u) != 0u) {
        return MakeError(PeVerifyError::InvalidDosHeader, "Invalid MZ header or e_lfanew");
    }

    const auto peOffset = static_cast<std::size_t>(*lfanew);
    const auto peSig = reader.ReadU32LE(peOffset);
    if (!peSig.has_value() || *peSig != kPeSignature) {
        return MakeError(PeVerifyError::InvalidPeSignature, "Missing PE\\0\\0 signature");
    }

    const auto coffOffset = CheckedAdd(peOffset, 4u);
    if (!coffOffset.has_value() || !reader.CanRead(*coffOffset, kCoffHeaderBytes)) {
        return MakeError(PeVerifyError::InvalidPeSignature, "Truncated COFF header");
    }
    const auto machine = reader.ReadU16LE(*coffOffset);
    const auto sectionCount = reader.ReadU16LE(*coffOffset + 2u);
    const auto sizeOfOptionalHeader = reader.ReadU16LE(*coffOffset + 16u);
    const auto characteristics = reader.ReadU16LE(*coffOffset + 18u);
    if (!machine.has_value() || !sectionCount.has_value() || !sizeOfOptionalHeader.has_value() ||
        !characteristics.has_value()) {
        return MakeError(PeVerifyError::InvalidPeSignature, "Unable to read COFF header");
    }
    if (*machine != kMachineAmd64) {
        return MakeError(PeVerifyError::InvalidMachine, "PE machine is not AMD64 (0x8664)");
    }
    if ((*characteristics & kCharExecutableImage) == 0u || (*characteristics & kCharDll) != 0u) {
        return MakeError(PeVerifyError::InvalidCharacteristics, "PE must be a non-DLL executable");
    }
    if (*sectionCount == 0u || *sectionCount > kMaxSections) {
        return MakeError(PeVerifyError::InvalidSectionCount, "NumberOfSections must be in [1, 96]");
    }

    const auto optOffset = CheckedAdd(*coffOffset, kCoffHeaderBytes);
    if (!optOffset.has_value() || *sizeOfOptionalHeader < kOptionalHeader64FixedBytes + 3u * kDataDirectoryEntryBytes ||
        !reader.CanRead(*optOffset, static_cast<std::size_t>(*sizeOfOptionalHeader))) {
        return MakeError(PeVerifyError::InvalidOptionalHeader, "Invalid or truncated PE32+ optional header");
    }
    const auto optMagic = reader.ReadU16LE(*optOffset);
    if (!optMagic.has_value() || *optMagic != kPe32PlusMagic) {
        return MakeError(PeVerifyError::InvalidOptionalHeader, "OptionalHeader Magic is not PE32+ (0x020B)");
    }
    const auto subsystem = reader.ReadU16LE(*optOffset + 0x44u);
    if (!subsystem.has_value() || *subsystem != kSubsystemWindowsGui) {
        return MakeError(PeVerifyError::InvalidSubsystem, "PE subsystem is not Windows GUI (2)");
    }
    const auto numberOfRvaAndSizes = reader.ReadU32LE(*optOffset + 0x6Cu);
    if (!numberOfRvaAndSizes.has_value() || *numberOfRvaAndSizes <= 2u || *numberOfRvaAndSizes > kMaxDataDirectories) {
        return MakeError(PeVerifyError::InvalidDataDirectories, "NumberOfRvaAndSizes must be in [3, 16]");
    }
    const std::size_t requiredOptBytes =
        kOptionalHeader64FixedBytes + static_cast<std::size_t>(*numberOfRvaAndSizes) * kDataDirectoryEntryBytes;
    if (static_cast<std::size_t>(*sizeOfOptionalHeader) < requiredOptBytes) {
        return MakeError(PeVerifyError::InvalidDataDirectories, "OptionalHeader too small for data directories");
    }

    const auto rsrcRva = reader.ReadU32LE(*optOffset + 0x80u);
    const auto rsrcSize = reader.ReadU32LE(*optOffset + 0x84u);
    if (!rsrcRva.has_value() || !rsrcSize.has_value()) {
        return MakeError(PeVerifyError::InvalidDataDirectories, "Unable to read resource directory entry");
    }

    const auto sectionTableOffset = CheckedAdd(*optOffset, static_cast<std::size_t>(*sizeOfOptionalHeader));
    const std::size_t sectionTableBytes = static_cast<std::size_t>(*sectionCount) * kSectionHeaderBytes;
    if (!sectionTableOffset.has_value() || !reader.CanRead(*sectionTableOffset, sectionTableBytes)) {
        return MakeError(PeVerifyError::InvalidSectionTable, "Section table out of bounds");
    }
    const std::size_t headersEnd = *sectionTableOffset + sectionTableBytes;

    std::vector<SectionSpan> sections;
    sections.reserve(*sectionCount);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> rawIntervals;
    rawIntervals.reserve(*sectionCount);

    for (std::uint16_t i = 0; i < *sectionCount; ++i) {
        const std::size_t secOff = *sectionTableOffset + static_cast<std::size_t>(i) * kSectionHeaderBytes;
        const auto virtualSize = reader.ReadU32LE(secOff + 8u);
        const auto virtualAddress = reader.ReadU32LE(secOff + 12u);
        const auto rawSize = reader.ReadU32LE(secOff + 16u);
        const auto rawOffset = reader.ReadU32LE(secOff + 20u);
        if (!virtualSize.has_value() || !virtualAddress.has_value() || !rawSize.has_value() || !rawOffset.has_value()) {
            return MakeError(PeVerifyError::InvalidSectionTable, "Unable to read section header");
        }
        SectionSpan span;
        span.virtualAddress = *virtualAddress;
        span.rawOffset = *rawOffset;
        span.rawSize = *rawSize;
        if (*rawSize > 0u) {
            const auto rawEnd32 = CheckedAddU32(*rawOffset, *rawSize);
            if (!rawEnd32.has_value() || static_cast<std::size_t>(*rawEnd32) > reader.Size() ||
                static_cast<std::size_t>(*rawOffset) < headersEnd) {
                return MakeError(PeVerifyError::InvalidSectionTable, "Section raw range out of bounds");
            }
            const std::uint32_t mappedSize = (*virtualSize == 0u) ? *rawSize : std::min(*virtualSize, *rawSize);
            if (!CheckedAddU32(*virtualAddress, mappedSize).has_value()) {
                return MakeError(PeVerifyError::InvalidSectionTable, "Section virtual range overflows");
            }
            span.mappedVirtualSize = mappedSize;
            rawIntervals.emplace_back(*rawOffset, *rawEnd32);
        }
        sections.push_back(span);
    }

    std::sort(rawIntervals.begin(), rawIntervals.end());
    for (std::size_t i = 1u; i < rawIntervals.size(); ++i) {
        if (rawIntervals[i].first < rawIntervals[i - 1u].second) {
            return MakeError(PeVerifyError::OverlappingSections, "Section raw file ranges overlap");
        }
    }

    std::span<const std::uint8_t> versionBytes;
    if (auto res = ExtractVersionResourceSpan(reader, sections, *rsrcRva, *rsrcSize, versionBytes); !res.Ok()) {
        return res;
    }

    const SpanReader verReader(versionBytes);
    std::size_t blockCount = 0;
    VersionNode root;
    if (const PeVerifyError err = ParseVersionNode(verReader, 0u, verReader.Size(), 1u, blockCount, root);
        err != PeVerifyError::None) {
        return MakeError(err, "Malformed VS_VERSIONINFO root block");
    }
    if (root.key != L"VS_VERSION_INFO" || root.type != 0u || root.valueLength != kFixedFileInfoBytes ||
        root.valueByteLength != kFixedFileInfoBytes) {
        return MakeError(PeVerifyError::InvalidFixedFileInfo,
                         "Invalid VS_VERSION_INFO header or VS_FIXEDFILEINFO size");
    }

    const auto sig = verReader.ReadU32LE(root.valueOffset + 0u);
    const auto fileVerMs = verReader.ReadU32LE(root.valueOffset + 8u);
    const auto fileVerLs = verReader.ReadU32LE(root.valueOffset + 12u);
    const auto prodVerMs = verReader.ReadU32LE(root.valueOffset + 16u);
    const auto prodVerLs = verReader.ReadU32LE(root.valueOffset + 20u);
    const auto fileOs = verReader.ReadU32LE(root.valueOffset + 32u);
    const auto fileType = verReader.ReadU32LE(root.valueOffset + 36u);
    if (!sig.has_value() || !fileVerMs.has_value() || !fileVerLs.has_value() || !prodVerMs.has_value() ||
        !prodVerLs.has_value() || !fileOs.has_value() || !fileType.has_value()) {
        return MakeError(PeVerifyError::InvalidFixedFileInfo, "Truncated VS_FIXEDFILEINFO");
    }
    if (*sig != kFixedFileInfoSignature || *fileOs != kFileOsNtWindows32 || *fileType != kFileTypeApp) {
        return MakeError(PeVerifyError::InvalidFixedFileInfo, "VS_FIXEDFILEINFO signature/OS/type mismatch");
    }

    const SemVer fileVer{
        static_cast<std::uint16_t>(*fileVerMs >> 16u),
        static_cast<std::uint16_t>(*fileVerMs & 0xFFFFu),
        static_cast<std::uint16_t>(*fileVerLs >> 16u),
    };
    const auto fileBuild = static_cast<std::uint16_t>(*fileVerLs & 0xFFFFu);
    const SemVer prodVer{
        static_cast<std::uint16_t>(*prodVerMs >> 16u),
        static_cast<std::uint16_t>(*prodVerMs & 0xFFFFu),
        static_cast<std::uint16_t>(*prodVerLs >> 16u),
    };
    const auto prodBuild = static_cast<std::uint16_t>(*prodVerLs & 0xFFFFu);

    if (fileBuild != 0u || prodBuild != 0u || fileVer != expectedVersion || prodVer != expectedVersion) {
        return MakeError(PeVerifyError::VersionMismatch, "PE fixed version does not match expected version");
    }
    if (fileVer <= currentVersion) {
        return MakeError(PeVerifyError::VersionDowngrade, "PE version is not strictly newer than current version");
    }

    bool seenStringFileInfo = false;
    bool seenVarFileInfo = false;
    std::vector<ParsedStringTable> tables;
    std::vector<std::wstring> translations;

    const PeVerifyError childErr =
        ForEachVersionChild(verReader, root, 2u, blockCount, [&](const VersionNode& child) -> PeVerifyError {
            if (child.key == L"StringFileInfo") {
                if (seenStringFileInfo || child.valueLength != 0u) { return PeVerifyError::InvalidVersionInfo; }
                seenStringFileInfo = true;
                return ForEachVersionChild(
                    verReader, child, 3u, blockCount, [&](const VersionNode& tableNode) -> PeVerifyError {
                        ParsedStringTable table;
                        if (const PeVerifyError err = ParseStringTable(verReader, tableNode, blockCount, table);
                            err != PeVerifyError::None) {
                            return err;
                        }
                        for (const auto& existing : tables) {
                            if (existing.normalizedKey == table.normalizedKey) {
                                return PeVerifyError::ConflictingStringTables;
                            }
                        }
                        tables.push_back(std::move(table));
                        return PeVerifyError::None;
                    });
            }
            if (child.key == L"VarFileInfo") {
                if (seenVarFileInfo) { return PeVerifyError::InvalidVersionInfo; }
                seenVarFileInfo = true;
                return ParseVarFileInfo(verReader, child, blockCount, translations);
            }
            return PeVerifyError::InvalidVersionInfo;
        });
    if (childErr != PeVerifyError::None) { return MakeError(childErr, "Failed parsing VS_VERSIONINFO child blocks"); }
    if (!seenVarFileInfo || translations.empty()) {
        return MakeError(PeVerifyError::MissingTranslation, "Missing VarFileInfo\\Translation");
    }
    if (!seenStringFileInfo || tables.empty()) {
        return MakeError(PeVerifyError::MissingStringTable, "Missing StringFileInfo StringTable");
    }

    for (const auto& table : tables) {
        if (std::find(translations.begin(), translations.end(), table.normalizedKey) == translations.end()) {
            return MakeError(PeVerifyError::ConflictingStringTables,
                             "Unreferenced StringTable conflicts with Translation");
        }
    }

    const std::wstring expectedVersionW = expectedVersion.FormatWide();
    const ParsedStringTable* primaryTable = nullptr;
    for (const auto& transKey : translations) {
        const auto it = std::find_if(tables.begin(), tables.end(),
                                     [&](const ParsedStringTable& t) { return t.normalizedKey == transKey; });
        if (it == tables.end()) {
            return MakeError(PeVerifyError::MissingStringTable, "Translation key has no matching StringTable");
        }
        const bool complete = it->productName.has_value() && it->originalFilename.has_value() &&
                              it->internalName.has_value() && it->fileVersion.has_value() &&
                              it->productVersion.has_value();
        const bool identityOk = complete && *it->productName == L"VisPick" && *it->originalFilename == L"VisPick.exe" &&
                                *it->internalName == L"VisPick" && *it->fileVersion == expectedVersionW &&
                                *it->productVersion == expectedVersionW;
        if (!identityOk) {
            if (tables.size() > 1u) {
                return MakeError(PeVerifyError::ConflictingStringTables,
                                 "Multiple StringTables contain conflicting identity fields");
            }
            return MakeError(PeVerifyError::IdentityMismatch, "PE string table identity or version mismatch");
        }
        if (primaryTable == nullptr) { primaryTable = &(*it); }
    }

    if (primaryTable == nullptr) {
        return MakeError(PeVerifyError::MissingStringTable, "No matching StringTable verified");
    }

    PeVerifyResult ok;
    ok.error = PeVerifyError::None;
    ok.info.fileVersion = fileVer;
    ok.info.productVersion = prodVer;
    ok.info.translationKey = primaryTable->normalizedKey;
    ok.info.productName = *primaryTable->productName;
    ok.info.originalFilename = *primaryTable->originalFilename;
    ok.info.internalName = *primaryTable->internalName;
    ok.info.fileVersionString = *primaryTable->fileVersion;
    ok.info.productVersionString = *primaryTable->productVersion;
    return ok;
}

} // namespace vispick::update
