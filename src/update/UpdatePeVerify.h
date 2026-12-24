#pragma once

#include "update/UpdateMetadata.h"

#include <cstdint>
#include <span>
#include <string>

namespace vispick::update {

enum class PeVerifyError {
    None = 0,
    TooSmall,
    InvalidDosHeader,
    InvalidPeSignature,
    InvalidMachine,
    InvalidCharacteristics,
    InvalidSectionCount,
    InvalidOptionalHeader,
    InvalidSubsystem,
    InvalidDataDirectories,
    InvalidSectionTable,
    OverlappingSections,
    MissingResourceDirectory,
    InvalidResourceTree,
    ResourceLimitExceeded,
    MissingVersionResource,
    InvalidVersionResourceLocation,
    VersionResourceTooLarge,
    InvalidVersionInfo,
    VersionBlockLimitExceeded,
    InvalidFixedFileInfo,
    VersionMismatch,
    VersionDowngrade,
    MissingTranslation,
    InvalidTranslation,
    MissingStringTable,
    ConflictingStringTables,
    InvalidStringValue,
    IdentityMismatch,
};

struct VerifiedPeInfo {
    SemVer fileVersion;
    SemVer productVersion;
    std::wstring translationKey;
    std::wstring productName;
    std::wstring originalFilename;
    std::wstring internalName;
    std::wstring fileVersionString;
    std::wstring productVersionString;
};

struct PeVerifyResult {
    PeVerifyError error = PeVerifyError::None;
    std::string message;
    VerifiedPeInfo info;

    [[nodiscard]] bool Ok() const noexcept { return error == PeVerifyError::None; }
};

[[nodiscard]] PeVerifyResult VerifyPeVersionInfo(std::span<const std::uint8_t> peBytes, SemVer expectedVersion,
                                                 SemVer currentVersion);

} // namespace vispick::update
