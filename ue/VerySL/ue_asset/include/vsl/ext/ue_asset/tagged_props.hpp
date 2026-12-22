#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace vsl::ext::ue_asset {

struct PropertyTypeNode {
    std::string name;
    i32 inner_count = 0;
};

struct TaggedProperty {
    std::string name;
    std::string type_display;             // e.g. "ArrayProperty(ObjectProperty)", "BoolProperty"
    std::vector<PropertyTypeNode> type_nodes;
    i32 size = 0;
    u8 flags = 0;
    i32 array_index = 0;
    bool bool_val = false;
    bool is_legacy_tag = false;           // true when decoded from UE4 / UE5.0-5.3 FPropertyTag
    std::string struct_guid;              // canonical 32-hex GUID (legacy StructProperty)
    std::string prop_guid;                // canonical 32-hex PropertyGuid when present
    size_t value_offset = 0;              // byte offset of serialized payload (or bool byte/flags byte)
    size_t value_size = 0;                // exact byte size of serialized payload (1 for BoolProperty)
    bool is_in_place_patchable = false;   // true ONLY for fixed-width POD/struct properties (never FString/containers)
    std::vector<u8> raw_value;            // exact serialized value bytes (for lossless roundtrip)
    std::string vsl_value;                // human-readable decoded .vsl representation
};

struct TaggedPropertyBlock {
    u8 control_ext = 0;                   // EClassSerializationControlExtension (UE5 >= 1011)
    bool has_control_ext = false;
    std::vector<TaggedProperty> props;
    size_t bytes_consumed = 0;            // offset where object-specific binary tail begins
    std::vector<u8> remaining_tail;       // exact bytes after the `None` terminator

    std::vector<std::string> projected_keys() const;
};

/// UE5 version 1012 switches legacy tags to FPropertyTypeName.
bool decode_tagged_properties(const PackageData& pkg,
                              std::span<const u8> export_bytes,
                              TaggedPropertyBlock& out,
                              std::string& err_out);

bool decode_struct_array(const PackageData& pkg, const TaggedProperty& prop,
                         std::vector<TaggedPropertyBlock>& elements);

/// Patch fixed-width values without shifting offsets. Booleans take one byte (0 or 1).
/// Other values must match the original payload size.
bool patch_tagged_property_in_place(const PackageData& pkg,
                                    std::span<u8> export_bytes,
                                    std::string_view prop_name,
                                    std::span<const u8> new_value_bytes,
                                    std::string& err_out);

/// Backward-compatible alias for `decode_tagged_properties`.
inline bool decode_ue5_tagged_properties(const PackageData& pkg,
                                         std::span<const u8> export_bytes,
                                         TaggedPropertyBlock& out,
                                         std::string& err_out) {
    return decode_tagged_properties(pkg, export_bytes, out, err_out);
}

}  // namespace vsl::ext::ue_asset
