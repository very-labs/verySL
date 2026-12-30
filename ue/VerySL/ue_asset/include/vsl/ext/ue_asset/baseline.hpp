#pragma once

#include "vsl/model/arena.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace vsl::ext::ue_asset {

bool archive_baseline(const std::filesystem::path& input, const std::filesystem::path& store,
                      const std::filesystem::path& manifest, std::string& error);
bool restore_baseline(const std::filesystem::path& manifest, const std::filesystem::path& store,
                      const std::filesystem::path& output, std::string& error);
bool read_baseline_asset(const std::filesystem::path& manifest, const std::filesystem::path& store,
                         std::vector<u8>& bytes, std::string& error);

}
