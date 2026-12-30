#pragma once

#include "vsl/ext/ue_asset/domain_views.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {

struct ReferenceProjection;

bool material_link(const PackageData&, const TaggedProperty&, MaterialLink&);
bool material_output(const PackageData&, const ExportEntry&, i32 expression, i32 output);
bool matching_attribute_outputs(const PackageData&, const ExportEntry&, i32 from, i32 to, i32 output);
bool material_input(const PackageData&, std::string_view short_name, std::span<const u8> bytes,
                    size_t& pos, const Model* model, u32 value_id, std::string& text, std::vector<u8>& encoded,
                    ReferenceProjection* refs = nullptr, const ExportEntry* owner = nullptr, bool restoring = false);

}
