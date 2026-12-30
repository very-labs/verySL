#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {

bool is_movie_channel(std::string_view name);
bool movie_channel(const PackageData&, std::string_view short_name, std::span<const u8> bytes,
                   size_t& pos, const Model* model, u32 value_id, std::string& text, std::vector<u8>& encoded);

}
