#pragma once

#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/model/arena.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

using i32 = std::int32_t;

inline constexpr u32 kUePackageMagic = 0x9E2A83C1u;

struct EngineVersionRecord {
    u32 major = 0, minor = 0, patch = 0, changelist = 0;
    std::string branch;
};

struct PackageSummary {
    u32 tag = kUePackageMagic;
    i32 legacy_file_version = -8;
    i32 legacy_ue3_version = 864;
    i32 ue4_version = 522;
    i32 ue5_version = 1012;  // Serialization version, not a release identifier.
    i32 licensee_version = 0;
    u32 package_flags = 0;
    std::string folder_name = "None";
    std::string saved_hash_hex;  // 40-char hex FIoHash when UE5Ver >= 1016
    i32 total_header_size = 0;
    i32 metadata_offset = 0;
    i32 depends_offset = 0;
    i32 asset_registry_offset = 0;
    std::vector<CustomVersionEntry> custom_versions;
    EngineVersionRecord saved_by, compatible_with;

    bool has_custom_versions() const { return !custom_versions.empty(); }

    /// Accepts friendly names, struct names, GUIDs and enum:<id>. Missing versions return -1.
    i32 find_custom_version(std::string_view name_or_guid) const {
        return lookup_custom_version(custom_versions, name_or_guid);
    }
};

struct ImportEntry {
    std::string class_package;
    std::string class_name;
    i32 outer_index = 0;
    std::string object_name;
    std::string package_name;
    bool is_optional = false;
};

struct ExportEntry {
    std::string object_name;
    i32 class_index = 0;
    i32 super_index = 0;
    i32 outer_index = 0;
    u32 object_flags = 0;
    std::vector<u8> raw_tail;
    u64 script_start_offset = 0;
    u64 script_end_offset = 0;
    i32 template_index = 0;
    u64 serial_offset = 0;  // exact file offset of raw_tail in the source .uasset
};

struct PackageData {
    PackageSummary summary;
    std::vector<std::string> names;
    std::vector<std::string> soft_object_paths;
    std::vector<ImportEntry> imports;
    std::vector<ExportEntry> exports;
};

struct PackageReadOptions {
    /// Applied only when the package is unversioned (UE4Ver==0 && UE5Ver==0 && Licensee==0).
    i32 override_ue4_version = 0;
    i32 override_ue5_version = 0;
};

/// Serialize a compact UE-compatible `.uasset` package container (little-endian).
/// Preserves summary versions, CustomVersions, NameMap, ImportMap, ExportMap, and raw tails.
std::vector<u8> write_package(const PackageData& pkg);

/// Parse a UE `.uasset` package container; auto-detects both real UE 4.x / 5.x
/// `FPackageFileSummary` (LegacyFileVersion -2..-9) and compact fixture format.
bool read_package(std::span<const u8> bytes, PackageData& out, std::string& err_out,
                  const PackageReadOptions& opts = {});

/// Read a real UE4 or UE5 package and preserve raw export bytes.
bool read_ue_uasset(std::span<const u8> bytes, PackageData& out, std::string& err_out,
                    const PackageReadOptions& opts = {});

/// Backward-compatible alias for `read_ue_uasset`.
inline bool read_ue5_uasset(std::span<const u8> bytes, PackageData& out, std::string& err_out,
                            const PackageReadOptions& opts = {}) {
    return read_ue_uasset(bytes, out, err_out, opts);
}

class CodecRegistry;

struct SerializationContext;
/// Asset view. Optional diagnostics and raw bytes live outside the model.
Model export_package_to_model(const PackageData& pkg,
                              std::string_view vsl_package_path,
                              bool decode_properties = true,
                              const CodecRegistry* codecs = nullptr,
                              SerializationContext* context = nullptr);

/// Internal serialization view for binary patches and corpus diagnostics.
Model export_serialization_model(const PackageData& pkg, std::string_view path,
                                 bool decode_properties = false, const CodecRegistry* codecs = nullptr);

/// Rebuild PackageData from an L0 Model. When `incremental_base` is provided, exports whose
/// TailHex was not modified reuse the base raw bytes verbatim.
bool rebuild_package_from_model(const Model& m,
                                PackageData& out,
                                std::string& err_out,
                                const PackageData* incremental_base = nullptr);

/// Parse UE `ObjectVersion.h` enum definitions (UE4/UE5 versions) into a canonical `.vsl` table.
std::string extract_object_versions_to_vsl(std::string_view header_src,
                                           std::string_view vsl_package_path = "/ue/versions/ue584");

std::string bytes_to_hex(std::span<const u8> bytes);
bool hex_to_bytes(std::string_view hex, std::vector<u8>& out);

}  // namespace vsl::ext::ue_asset
