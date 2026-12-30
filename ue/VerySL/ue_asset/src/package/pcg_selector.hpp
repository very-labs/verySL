#pragma once

#include "field_codec.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {

bool is_pcg_selector(std::string_view name);
bool pcg_selector(const PackageData&, std::string_view name, std::span<const u8> bytes,
                  size_t& pos, const Model* model, u32 value_id, std::string& text, std::vector<u8>& encoded,
                  EditContext context = {});

}
