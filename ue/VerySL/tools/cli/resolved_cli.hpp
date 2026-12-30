#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <span>
#include <string>

using AssetMounts = std::map<std::string, std::filesystem::path, std::less<>>;

bool add_resolved_mount(AssetMounts& mounts, const std::string& spec);
bool export_resolved(std::span<const vsl::u8> bytes, const std::filesystem::path& file,
                     const std::string& package, const AssetMounts& mounts,
                     const vsl::ext::ue_asset::PackageReadOptions& options,
                     const vsl::ext::ue_asset::CodecRegistry* codecs, vsl::Model& model, std::string& error);
