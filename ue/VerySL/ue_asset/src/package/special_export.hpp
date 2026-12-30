#pragma once

#include "vsl/ext/ue_asset/package.hpp"
#include <cstddef>
#include <span>
#include <string>

namespace vsl::ext::ue_asset::detail {
bool property_start(const PackageData&, const ExportEntry&, std::span<const u8>, std::size_t&, std::string&);
}
