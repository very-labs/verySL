#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

enum class PackageEditView { Raw, Fields, Asset };

std::string package_blake3(std::span<const u8> bytes);

bool export_ue_enum_snapshot(const PackageData&, std::string_view path, const CodecRegistry&, Model&, std::string& error);

bool export_ue_edit_model(std::span<const u8> original, std::string_view path, PackageEditView,
                          Model& out, std::string& error, const CodecRegistry* codecs = nullptr,
                          const PackageReadOptions& opts = {}, SerializationContext* context = nullptr);

bool rewrite_ue_edit_model(std::span<const u8> original, std::string_view path, const Model& edited,
                           std::vector<u8>& out, std::string& error, const CodecRegistry* codecs = nullptr,
                           const PackageReadOptions& opts = {});

bool select_export(const PackageData&, std::string_view selector, std::size_t& index, std::string& error);
bool validate_object_assignment(const PackageData&, const ExportEntry&, std::string_view field_name,
                                i32 array_index, i32 reference, std::string& error);

class NativeLayoutRegistry;
struct FieldEdit {
    std::string_view path;
    i32 array_index = -1;
    std::string_view expected_type;
    const Model& values;
    u32 value_id;
    const NativeLayoutRegistry* layouts = nullptr;
    bool allow_container_changes = false;
    std::size_t ordinal = std::string_view::npos;
    const PackageEditReceipt* undo = nullptr;
    bool prune_empty_cache = false;
};

bool prepare_field_edit(const PackageData&, std::size_t export_index, const FieldEdit&,
                        ExportRewrite& out, std::string& error);

}
