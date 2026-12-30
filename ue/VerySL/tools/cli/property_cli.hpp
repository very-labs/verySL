#pragma once

#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"

#include <cstddef>
#include <string>
#include <string_view>

struct PropertyCommand {
    std::string command, input, output, selector, property, type, value;
    std::string dirty_manifest, history_dir, class_path;
    std::size_t history_keep = 0;
    vsl::ext::ue_asset::i32 array_index = -1;
    bool mark_dirty = false, has_value = false;
    std::size_t ordinal = std::string_view::npos;
    bool allow_container_changes = false;
};

int run_property_cli(const PropertyCommand&, const vsl::ext::ue_asset::UeAssetExtension&,
                     const vsl::ext::ue_asset::PackageReadOptions&);
