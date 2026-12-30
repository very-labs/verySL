#pragma once

#include "vsl/json/json.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

bool read_data_block(const json::Value& data, std::vector<u8>& bytes, std::string& error);
bool write_data_block(json::Value& data, std::span<const u8> bytes, std::string& error);

/// Property offsets are relative to bytes.size() - tail.size() - block.bytes_consumed.
bool read_export_properties(const PackageData&, const ExportEntry&, std::span<const u8>, TaggedPropertyBlock&,
                            std::span<const u8>& tail, std::string& error);
struct SpecialExport {
    json::Value fields;
    std::size_t bytes_consumed = 0;
    bool complete = false;  // Entire layout accounted for; binary ranges remain opaque.
};

bool read_special_export(const PackageData&, const ExportEntry&, std::span<const u8>, SpecialExport&,
                         std::string& error);
bool rewrite_rigvm_link(const PackageData&, const ExportEntry&, std::string_view source_pin,
                        std::string_view target_pin, std::vector<u8>& export_bytes, std::string& error);
bool skip_object_guid(std::span<const u8>& tail);
bool decode_export_data(const CodecRegistry&, const PackageData&, const ExportEntry&, const json::Value&,
                        Model& native, std::string& error);
bool rewrite_export_data(const CodecRegistry&, const PackageData&, const ExportEntry&, json::Value&,
                         const Model& native, std::string& error);

/// Rewrite one export's native tail inside a real UE `.uasset` and update offsets + SavedHash.
bool rewrite_ue_uasset_export_tail(std::span<const u8> original_bytes,
                                   size_t export_index,
                                   const CodecRegistry& codecs,
                                   const Model& edited_tail,
                                   std::vector<u8>& out_bytes,
                                   std::string& error,
                                   const PackageReadOptions& opts = {});

}  // namespace vsl::ext::ue_asset
