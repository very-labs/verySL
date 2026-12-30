#pragma once

#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace vsl::ext::ue_asset {

struct ApplyPlan;

void register_table_codecs(CodecRegistry&);

struct DataTableRow {
    u32 name_index = 0;
    u32 name_number = 0;
    std::string name;
    TaggedPropertyBlock cells;
};

struct DataTablePage {
    i32 row_struct_index = 0;
    std::string row_struct_name;
    u32 total_rows = 0;
    std::vector<DataTableRow> rows;
};

bool read_data_table_page(const PackageData&, const ExportEntry&, size_t first, size_t count,
                          DataTablePage&, std::string& error);

struct DataTableEdit {
    u32 row_index = 0;
    u32 expected_name_index = 0;
    u32 expected_name_number = 0;
    std::string column;
    i32 array_index = 0;
    u32 value_id = 0;
};

/// An empty column selects the row name. The value must be an existing NameMap string.
bool rewrite_data_table_row(const PackageData&, const ExportEntry&, const DataTableEdit&, const Model&,
                            std::vector<u8>& export_bytes, std::string& error);

bool rewrite_data_table_rows(std::span<const u8> original, const ApplyPlan&, std::vector<u8>& out,
                             std::string& error, const PackageReadOptions& opts = {});

bool decode_curve_keys(const PackageData&, const TaggedProperty&, std::string& vsl);
bool encode_curve_keys(const PackageData&, const TaggedProperty&, const Model&, u32 value_id,
                       std::vector<u8>& out);

}  // namespace vsl::ext::ue_asset
