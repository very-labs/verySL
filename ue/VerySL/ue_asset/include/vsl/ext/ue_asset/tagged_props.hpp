#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace vsl::ext::ue_asset {

struct BootstrapProperty;
class BootstrapRegistry;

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
    size_t size_field_offset = 0;
    bool has_size_field = false;
    size_t tag_offset = 0;
    size_t total_end_offset = 0;
    bool is_in_place_patchable = false;   // true ONLY for fixed-width POD/struct properties (never FString/containers)
    std::vector<u8> raw_value;            // exact serialized value bytes (for lossless roundtrip)
    std::string vsl_value;                // human-readable decoded .vsl representation
    bool opaque_value = false;
    bool has_opaque_children = false;
    std::vector<PropertyTypeNode> reflected_type;

    bool is_object_reference() const {
        if (type_nodes.empty()) return false;
        const auto& kind = type_nodes.front().name;
        return kind == "ObjectProperty" || kind == "ClassProperty" || kind == "WeakObjectProperty" || kind == "InterfaceProperty";
    }
    bool is_layout_selector() const {
        return name == "bHasStaticPermutationResource" || name == "RowStruct" || name == "RowStructPathName" ||
               name == "SpriteCollisionDomain" || name == "CachedMeshBodySetupGuid" ||
               name == "SourceModels" || name == "SkeletalBodySetups" || name == "BoundsBodies" || name == "BodySetup" || name == "AreaClass" ||
               (type_nodes.size() >= 2 && type_nodes.front().name == "StructProperty" &&
                (type_nodes[1].name == "TG_Argument" || type_nodes[1].name == "EdGraphPinType"));
    }
    bool can_remove() const;
};

struct TaggedPropertyBlock {
    u8 control_ext = 0;                   // EClassSerializationControlExtension (UE5 >= 1011)
    bool has_control_ext = false;
    std::vector<TaggedProperty> props;
    size_t terminator_offset = 0;         // offset of the `None` terminator FName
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

/// Read through the first None, without an object control byte or a copy of the trailing data.
bool decode_struct_fields(const PackageData& pkg, std::span<const u8> bytes,
                          TaggedPropertyBlock& out, std::string& err_out);

/// Validate an edited projection against its original wire layout. Bool tags return a single 0/1 byte.
bool encode_field_value(const PackageData& pkg, const TaggedProperty& original,
                        const Model& edited, u32 value_id, std::vector<u8>& out, std::string& err_out);

/// Encode UTF-8 text as a UE FString payload (ANSI or UTF-16LE).
std::vector<u8> encode_fstring_bytes(std::string_view utf8);

/// Patch fixed-width values (supports dotted `Struct.Field` paths) without shifting offsets.
/// Booleans take one byte (0 or 1); other values must match the original payload size.
bool patch_tagged_property_in_place(const PackageData& pkg,
                                    std::span<u8> export_bytes,
                                    std::string_view prop_name,
                                    std::span<const u8> new_value_bytes,
                                    std::string& err_out);

/// Rewrite a single property (supports variable-length values and dotted `Struct.Field` paths).
bool rewrite_tagged_property(const PackageData& pkg,
                             std::span<const u8> export_bytes,
                             std::string_view prop_path,
                             std::span<const u8> new_value_bytes,
                             std::vector<u8>& out_export_bytes,
                             std::string& err_out);

struct PropertyWriteSpec {
    std::string name;
    std::vector<PropertyTypeNode> type_nodes;
    i32 array_index = 0;
    bool bool_val = false;
    u8 flags = 0;
    std::string struct_guid;
    std::string prop_guid;
    std::vector<u8> payload;
};

/// Build FPropertyTypeName nodes from a BootstrapProperty reflection descriptor.
bool build_type_nodes_from_bootstrap(const BootstrapProperty& prop,
                                     std::vector<PropertyTypeNode>& out,
                                     std::string& err_out);

/// Collect all FName strings referenced by a PropertyWriteSpec (including `"None"`).
void collect_required_names(const PropertyWriteSpec& spec, std::vector<std::string>& out);

/// Encode a single UE FName (index + number) using `pkg.names`.
bool encode_fname_bytes(const PackageData& pkg, std::string_view name,
                        std::vector<u8>& out, std::string& err_out, u32 number = 0);

std::vector<u8> encode_object_property_bytes(i32 pkg_index);

bool encode_enum_property_bytes(const PackageData& pkg, std::string_view enum_value,
                                std::vector<u8>& out, std::string& err_out);

bool encode_array_property_payload(const PackageData& pkg,
                                   const std::vector<std::vector<u8>>& elements,
                                   std::vector<u8>& out, std::string& err_out,
                                   const PropertyWriteSpec* legacy_struct_tag = nullptr);

bool encode_set_property_payload(const std::vector<std::vector<u8>>& elements,
                                 std::vector<u8>& out, std::string& err_out);

bool encode_map_property_payload(const std::vector<std::pair<std::vector<u8>, std::vector<u8>>>& entries,
                                 std::vector<u8>& out, std::string& err_out);

bool encode_struct_property_payload(const PackageData& pkg,
                                    std::span<const PropertyWriteSpec> fields,
                                    std::vector<u8>& out, std::string& err_out);

/// Encode a complete TaggedProperty (tag + payload) matching `pkg.summary` version.
bool encode_tagged_property(const PackageData& pkg,
                            const PropertyWriteSpec& spec,
                            std::vector<u8>& out,
                            std::string& err_out);

/// Add a new property before `None` or replace an existing property with matching name and array index.
bool add_or_replace_tagged_property(const PackageData& pkg,
                                    std::span<const u8> export_bytes,
                                    const PropertyWriteSpec& spec,
                                    std::vector<u8>& out_export_bytes,
                                    std::string& err_out);

/// Derive property type nodes from BootstrapRegistry before adding or replacing.
bool add_or_replace_tagged_property_with_bootstrap(const PackageData& pkg,
                                                   const BootstrapRegistry& registry,
                                                   std::string_view class_path,
                                                   std::span<const u8> export_bytes,
                                                   PropertyWriteSpec spec,
                                                   std::vector<u8>& out_export_bytes,
                                                   std::string& err_out);

/// Remove a property by name (and optional array index) without touching neighboring properties or tail.
bool remove_tagged_property(const PackageData& pkg,
                            std::span<const u8> export_bytes,
                            std::string_view prop_name,
                            std::vector<u8>& out_export_bytes,
                            std::string& err_out,
                            i32 array_index = 0);

}  // namespace vsl::ext::ue_asset
