#pragma once

#include "vsl/ext/ue_asset/bootstrap_registry.hpp"

namespace vsl::ext::ue_asset {

bool expand_bootstrap_files(const BootstrapLayers& input, BootstrapLayers& expanded, std::string& error,
                            std::string* manifest_engine = nullptr);
bool read_bootstrap_file(const std::string& path, std::string& text, std::string& error);

} // namespace vsl::ext::ue_asset
