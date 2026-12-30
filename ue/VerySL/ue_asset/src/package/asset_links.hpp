#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <vector>

namespace vsl::ext::ue_asset::detail::asset {

void resolve_links(Model& asset, std::vector<std::string>& diagnostics);

}
