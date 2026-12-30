#pragma once

#include "field_codec.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {

bool instanced_struct(const PackageData&, std::span<const u8> bytes, size_t& pos, const Model* model, u32 value_id,
                      std::string& text, std::vector<u8>& encoded, int depth, ReferenceProjection* refs = nullptr,
                      const TagVisitor* visit = nullptr, EditContext context = {});

bool reorder_instances(const PackageData&, const TaggedProperty&, const Model&, u32, std::vector<u8>&, EditContext);
bool reset_instance(const PackageData&, const TaggedProperty&, const Model&, u32, std::vector<u8>&, EditContext);
bool rebuild_instance_fields(const PackageData&, std::string_view type, const Model&, u32, std::vector<u8>&);

}
