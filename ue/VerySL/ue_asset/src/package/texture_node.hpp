#pragma once

#include "vsl/ext/ue_asset/package_edit.hpp"

#include <span>
#include <string>

namespace vsl::ext::ue_asset::detail {

i32 threshold_pin(const PackageData&);
bool texture_node_edit(const PackageData&, const FieldEdit&, ExportRewrite&, std::string&);
bool complete_texture_edit(const PackageData&, std::span<const ExportRewrite>, bool linked, bool undo);

}
