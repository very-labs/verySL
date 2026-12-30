#pragma once

#include "vsl/model/arena.hpp"

#include <span>

namespace vsl::ext::ue_asset::detail::asset {

void resolve_rows(Model& asset, std::span<const Model* const> dependencies);

}
