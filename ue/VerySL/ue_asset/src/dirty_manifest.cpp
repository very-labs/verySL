#include "vsl/ext/ue_asset/dirty_manifest.hpp"
#include "vsl/ext/ue_asset/atomic_write.hpp"
#include "vsl/json/json.hpp"

#include <filesystem>
#include <fstream>
#include <span>
#include <sstream>
#include <utility>

namespace vsl::ext::ue_asset {

std::string_view dirty_action_name(DirtyAction action) {
    switch (action) {
        case DirtyAction::RescanAssetRegistry: return "rescan_asset_registry";
        case DirtyAction::RecompileBlueprint:  return "recompile_blueprint";
        case DirtyAction::RecompileMaterial:   return "recompile_material";
        case DirtyAction::ResavePackage:       return "resave_package";
    }
    return "rescan_asset_registry";
}

bool parse_dirty_action(std::string_view name, DirtyAction& out) {
    if (name == "rescan_asset_registry") { out = DirtyAction::RescanAssetRegistry; return true; }
    if (name == "recompile_blueprint")   { out = DirtyAction::RecompileBlueprint;  return true; }
    if (name == "recompile_material")    { out = DirtyAction::RecompileMaterial;   return true; }
    if (name == "resave_package")        { out = DirtyAction::ResavePackage;       return true; }
    return false;
}

void upsert_dirty_entry(DirtyManifest& manifest, DirtyEntry entry) {
    for (auto& existing : manifest.entries) {
        if (existing.package_path == entry.package_path && existing.action == entry.action) {
            existing.reason = std::move(entry.reason);
            existing.saved_hash_hex = std::move(entry.saved_hash_hex);
            return;
        }
    }
    manifest.entries.push_back(std::move(entry));
}

std::string serialize_dirty_manifest(const DirtyManifest& manifest) {
    json::Array arr;
    arr.reserve(manifest.entries.size());
    for (const auto& e : manifest.entries) {
        json::Value obj = json::Value::object();
        obj.set("package", json::Value::string(e.package_path));
        obj.set("action", json::Value::string(std::string(dirty_action_name(e.action))));
        if (!e.reason.empty()) obj.set("reason", json::Value::string(e.reason));
        if (!e.saved_hash_hex.empty()) obj.set("saved_hash", json::Value::string(e.saved_hash_hex));
        arr.push_back(std::move(obj));
    }
    json::Value root = json::Value::object();
    root.set("version", json::Value::uinteger(manifest.version));
    root.set("entries", json::Value::array(std::move(arr)));
    return json::dump(root, 2) + "\n";
}

bool parse_dirty_manifest(std::string_view json_text, DirtyManifest& out, std::string& err_out) {
    json::Value root;
    if (!json::parse(json_text, root, err_out)) return false;
    if (root.kind != json::Value::Kind::Object) {
        err_out = "dirty manifest root must be a JSON object";
        return false;
    }
    DirtyManifest parsed;
    if (const auto* ver = root.get("version")) {
        if (ver->kind == json::Value::Kind::UInt) parsed.version = static_cast<u32>(ver->u);
        else if (ver->kind == json::Value::Kind::Int && ver->i >= 0) parsed.version = static_cast<u32>(ver->i);
        else {
            err_out = "dirty manifest version must be an unsigned integer";
            return false;
        }
    }
    const auto* entries = root.get("entries");
    if (!entries || entries->kind != json::Value::Kind::Array) {
        err_out = "dirty manifest requires an 'entries' array";
        return false;
    }
    parsed.entries.reserve(entries->a.size());
    for (const auto& item : entries->a) {
        if (item.kind != json::Value::Kind::Object) {
            err_out = "dirty manifest entry must be an object";
            return false;
        }
        const auto* pkg = item.get("package");
        const auto* act = item.get("action");
        if (!pkg || pkg->kind != json::Value::Kind::String || pkg->s.empty()) {
            err_out = "dirty manifest entry missing 'package' string";
            return false;
        }
        if (!act || act->kind != json::Value::Kind::String) {
            err_out = "dirty manifest entry missing 'action' string";
            return false;
        }
        DirtyEntry e;
        e.package_path = pkg->s;
        if (!parse_dirty_action(act->s, e.action)) {
            err_out = "unknown dirty manifest action: " + act->s;
            return false;
        }
        if (const auto* r = item.get("reason"); r && r->kind == json::Value::Kind::String) e.reason = r->s;
        if (const auto* h = item.get("saved_hash"); h && h->kind == json::Value::Kind::String) {
            e.saved_hash_hex = h->s;
        }
        parsed.entries.push_back(std::move(e));
    }
    out = std::move(parsed);
    return true;
}

bool save_dirty_manifest(const std::string& path, const DirtyManifest& manifest, std::string& err_out) {
    const std::string data = serialize_dirty_manifest(manifest);
    const std::span<const u8> bytes(reinterpret_cast<const u8*>(data.data()), data.size());
    return atomic_write_file(path, bytes, err_out);
}

bool load_dirty_manifest(const std::string& path, DirtyManifest& out, std::string& err_out) {
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs) {
        err_out = "failed to open dirty manifest for read: " + path;
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parse_dirty_manifest(oss.str(), out, err_out);
}

}  // namespace vsl::ext::ue_asset
