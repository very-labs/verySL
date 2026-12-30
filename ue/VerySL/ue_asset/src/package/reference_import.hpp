#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::detail {

std::string engine_asset_import(const PackageData&, i32 index, std::string_view type);

struct BlueprintRegistration {
    std::string name, type, generated, parent, native_parent, kind, flags;
};

std::string registered_blueprint_package(const PackageData&, const BlueprintRegistration&);

bool single_asset_registration(std::span<const u8>, const PackageData&, const RealPackageLayout&,
                               std::size_t index, std::string_view registered_type);

bool reference_imports(const PackageData& source, std::size_t owner, std::string_view path, std::span<const u8> target_package,
                       std::vector<ImportEntry>& additions, std::string& error);

bool valid_soft_target(const PackageData& source, const SoftAssetPath& path, std::string& error);

}
