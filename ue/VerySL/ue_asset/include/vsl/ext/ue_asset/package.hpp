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
    std::vector<std::string> payload_ids;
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

struct ExportOffsetRecord {
    u64 serial_size_pos = 0;
    u64 serial_offset_pos = 0;
    bool is_64bit = true;
    u64 script_start_pos = 0;
    u64 script_end_pos = 0;
    bool has_script_offsets = false;
    u64 serial_size = 0;
    u64 serial_offset = 0;
    u64 script_start = 0;
    u64 script_end = 0;
};

struct OffsetSlot {
    u64 pos = 0;
    i32 value = 0;
};

struct CustomVersionOffsetRecord {
    std::string key;
    u64 version_pos = 0;
    i32 version = 0;
};

struct TrailerPayloadRecord {
    std::string id_hex;
    u64 offset_field_pos = 0;
    i64 offset_in_file = 0;
    i64 compressed_size = 0;
    i64 raw_size = 0;
    u16 flags = 0;
    u16 filter_flags = 0;
    u8 access_mode = 0;
};

struct PackageTrailerLayout {
    u64 trailer_offset = 0;
    u64 payload_segment_offset = 0;
    i64 payloads_data_length = 0;
    i32 version = 0;
    std::vector<TrailerPayloadRecord> payloads;
};

struct RealPackageLayout {
    u64 saved_hash_pos = 0;
    bool has_saved_hash = false;
    u64 custom_version_count_pos = 0;
    u32 custom_version_count = 0;
    u64 custom_version_end = 0;
    bool has_custom_versions_optimized = false;
    std::vector<CustomVersionOffsetRecord> custom_versions;
    u64 total_header_size_pos = 0;
    bool has_total_header_size = false;
    u64 total_header_size = 0;
    u64 name_count_pos = 0;
    i32 name_count = 0;
    u64 name_offset_pos = 0;
    i32 name_offset = 0;
    u64 name_map_end = 0;
    bool has_name_hashes = false;
    u64 names_ref_count_pos = 0;
    i32 names_ref_count = 0;
    bool has_names_ref_count = false;
    std::vector<OffsetSlot> header_offsets;
    u64 asset_registry_offset_pos = 0;
    i32 asset_registry_offset = 0;
    bool has_asset_registry_offset = false;
    u64 bulk_data_start_pos = 0;
    i64 bulk_data_start_offset = -1;
    bool has_bulk_data_start = false;
    u64 payload_toc_pos = 0;
    i64 payload_toc_offset = -1;
    bool has_payload_toc = false;
    u64 data_resource_pos = 0;
    i32 data_resource_offset = -1;
    bool has_data_resource = false;
    std::vector<ExportOffsetRecord> exports;
    bool has_trailer = false;
    PackageTrailerLayout trailer;
};

struct ExportRewrite {
    size_t export_index = 0;
    std::vector<u8> bytes;
    bool update_script_offsets = false;
    u64 script_start_offset = 0;
    u64 script_end_offset = 0;
};

bool inspect_real_package_layout(std::span<const u8> bytes,
                                 RealPackageLayout& layout_out,
                                 std::string& err_out,
                                 const PackageReadOptions& opts = {});

bool inspect_package_trailer(std::span<const u8> bytes,
                             PackageTrailerLayout& trailer_out,
                             std::string& err_out);

bool update_package_saved_hash(std::span<u8> bytes, const RealPackageLayout& layout);

bool rewrite_ue_uasset_exports(std::span<const u8> original_bytes,
                               std::span<const ExportRewrite> edits,
                               std::vector<u8>& out_bytes,
                               std::string& err_out,
                               const PackageReadOptions& opts = {});

/// Append unique names to a real UE `.uasset` NameMap, shift header/export offsets, and update SavedHash.
bool append_ue_uasset_names(std::span<const u8> original_bytes,
                            std::span<const std::string> new_names,
                            std::vector<u8>& out_bytes,
                            std::vector<i32>& out_indices,
                            std::string& err_out,
                            const PackageReadOptions& opts = {});

/// Set or insert a CustomVersion entry (e.g. `FVerySLObjectVersion` metadata) and update offsets/SavedHash.
bool set_ue_uasset_custom_version(std::span<const u8> original_bytes,
                                  std::string_view guid_or_name,
                                  i32 version,
                                  std::vector<u8>& out_bytes,
                                  std::string& err_out,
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
