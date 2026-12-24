#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

enum class DirtyAction : u8 {
    RescanAssetRegistry,
    RecompileBlueprint,
    RecompileMaterial,
    ResavePackage,
};

struct DirtyEntry {
    std::string package_path;
    DirtyAction action = DirtyAction::RescanAssetRegistry;
    std::string reason;
    std::string saved_hash_hex;
};

struct DirtyManifest {
    u32 version = 1;
    std::vector<DirtyEntry> entries;
};

std::string_view dirty_action_name(DirtyAction action);
bool parse_dirty_action(std::string_view name, DirtyAction& out);

/// Insert or update an entry deduplicated by `(package_path, action)`.
void upsert_dirty_entry(DirtyManifest& manifest, DirtyEntry entry);

std::string serialize_dirty_manifest(const DirtyManifest& manifest);
bool parse_dirty_manifest(std::string_view json_text, DirtyManifest& out, std::string& err_out);

bool save_dirty_manifest(const std::string& path, const DirtyManifest& manifest, std::string& err_out);
bool load_dirty_manifest(const std::string& path, DirtyManifest& out, std::string& err_out);

}  // namespace vsl::ext::ue_asset
