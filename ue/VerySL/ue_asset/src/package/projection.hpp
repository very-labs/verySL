#pragma once

#include "vsl/ext/ue_asset/package_edit.hpp"

namespace vsl::ext::ue_asset::detail {

std::string special_asset_fields(const PackageData&, const ExportEntry&);

bool project_edit(const PackageData&, std::string_view path, std::string_view digest, PackageEditView,
                  const CodecRegistry*, Model& out, std::string& error, SerializationContext* context = nullptr);

}
