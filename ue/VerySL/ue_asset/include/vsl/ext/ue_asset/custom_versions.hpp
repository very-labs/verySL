#pragma once

#include "vsl/model/arena.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

using i32 = std::int32_t;

inline constexpr std::string_view kVerySLCustomVersionGuidHex = "56534C304D4554414441544100000001";

enum VerySLDirtyFlag : i32 {
    kVerySLDirtyNone = 0,
    kVerySLDirtyRescanAssetRegistry = 1 << 0,
    kVerySLDirtyRecompileBlueprint = 1 << 1,
    kVerySLDirtyRecompileMaterial = 1 << 2,
    kVerySLDirtyResavePackage = 1 << 3,
};

/// LegacyFileVersion selects the on-disk custom version format.
enum class CustomVersionFormat : u8 {
    Enums = 0,
    Guids = 1,
    Optimized = 2,
};

struct CustomVersionEntry {
    /// Canonical 32-char uppercase hex UE FGuid (e.g. "697DD581E64F41ABAA4A51ECBEB7B628"),
    /// or "enum:<id>" when serialized under `CustomVersionFormat::Enums`.
    std::string key;
    i32 version = 0;
    /// Optional friendly name (from `Guids` format stream or well-known registry).
    std::string friendly_name;
    CustomVersionFormat format = CustomVersionFormat::Optimized;
};

struct KnownCustomVersionInfo {
    std::string_view short_name;   // e.g. "UE5MainStream"
    std::string_view ue_name;      // e.g. "FUE5MainStreamObjectVersion"
    std::string_view guid_hex;     // canonical 32-char uppercase hex FGuid (A, B, C, D)
};

/// Convert 16 raw on-disk UE FGuid bytes (four little-endian uint32 words A, B, C, D)
/// into a canonical 32-char uppercase hex string (`%08X%08X%08X%08X`).
std::string format_ue_guid_from_disk(std::span<const u8> disk_16b);

/// Convert a canonical UE FGuid string (32 hex chars, case-insensitive, optional hyphens/braces)
/// into 16 on-disk bytes (four little-endian uint32 words A, B, C, D).
bool parse_ue_guid_to_disk(std::string_view guid_str, std::array<u8, 16>& out_disk_16b);

/// Normalize a UE FGuid string (strip hyphens/braces, uppercase 32 hex chars).
/// Returns empty string if input is not a valid 32-hex GUID.
std::string normalize_ue_guid(std::string_view guid_str);

/// Look up a well-known UE CustomVersion by short name (e.g. "CoreObject", "UE5MainStream"),
/// UE struct name (e.g. "FCoreObjectVersion"), or canonical/hyphenated GUID hex.
const KnownCustomVersionInfo* find_known_custom_version(std::string_view name_or_guid);

/// Resolve a name or GUID string to a normalized 32-char uppercase hex GUID (or "enum:<id>").
/// Returns empty string if unrecognized and not a valid 32-hex GUID / enum key.
std::string resolve_custom_version_key(std::string_view name_or_guid);

/// Return all built-in well-known UE CustomVersion definitions.
std::span<const KnownCustomVersionInfo> known_custom_versions();

/// Look up a custom version in `entries` by friendly name, UE struct name, canonical GUID, or "enum:<id>".
/// Returns `-1` when absent (matching UE `FCustomVersionContainer::GetVersion` semantics).
i32 lookup_custom_version(const std::vector<CustomVersionEntry>& entries,
                          std::string_view name_or_guid);

}  // namespace vsl::ext::ue_asset
