#pragma once

#include "vsl/ext/ue_asset/asset_kind.hpp"

#include <initializer_list>
#include <span>
#include <string_view>

namespace vsl::ext::ue_asset::detail {

struct AssetFamily {
    AssetKind kind;
    std::string_view name;
    std::initializer_list<std::string_view> classes;
};

std::span<const AssetFamily> asset_families();

}
