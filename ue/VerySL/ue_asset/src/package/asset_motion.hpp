#pragma once

#include "asset_view.hpp"

#include <cstddef>
#include <set>
#include <string>

namespace vsl::ext::ue_asset::detail::asset {

bool motion_property(Writer& writer, std::size_t index, const TaggedPropertyBlock& block,
                     std::size_t field, std::set<std::string>& names);
void resolve_motion(Model& asset);

}
