#pragma once

#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <span>
#include <string>
#include <string_view>

namespace vsl::ext::ue_asset::detail {

bool linked_layout(const PackageData&, const ExportEntry&, std::string_view name);
bool edit_layout(const PackageData&, const TaggedPropertyBlock&, std::span<const u8> tail, const FieldEdit&,
                 ExportRewrite&, std::string& error);

}
