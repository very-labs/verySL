#include "vsl/ext/ue_asset/dirty_manifest.hpp"
#include "vsl/ext/ue_asset/atomic_write.hpp"
#include "vsl/json/json.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace vsl::ext::ue_asset {

std::string_view dirty_action_name(DirtyAction action) {
    switch (action) {
        case DirtyAction::RescanAssetRegistry: return "rescan_asset_registry";
        case DirtyAction::RecompileBlueprint:  return "recompile_blueprint";
        case DirtyAction::RecompileMaterial:   return "recompile_material";
        case DirtyAction::ResavePackage:       return "resave_package";
    }
    return {};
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

namespace {

bool valid_utf8(std::string_view text) {
    size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<u8>(text[i++]);
        if (!lead) return false;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        const size_t count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (text.size() - i < count) return false;
        const auto second = static_cast<u8>(text[i]);
        if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
            (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90)) return false;
        for (size_t j = 0; j < count; ++j) if ((text[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

// The shared JSON reader accepts raw controls and leading zeros and decodes UTF-16 escapes one unit at a time.
bool prepare_json(std::string_view& text, std::string& normalized) {
    bool quoted = false;
    size_t start = 0;
    const auto unit = [&](size_t offset, u32& code) {
        if (text.size() - offset < 6 || text.substr(offset, 2) != "\\u") return false;
        const char* first = text.data() + offset + 2;
        const auto r = std::from_chars(first, first + 4, code, 16);
        return r.ec == std::errc{} && r.ptr == first + 4;
    };
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '"') quoted = !quoted;
        else if (!quoted) {
            if (text[i] == '0' && (i == 0 || text[i - 1] < '0' || text[i - 1] > '9') &&
                i + 1 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '9') return false;
        } else if (static_cast<u8>(text[i]) < 0x20) return false;
        else if (text[i] == '\\') {
            if (i + 1 == text.size()) return false;
            if (text[i + 1] != 'u') { ++i; continue; }
            u32 hi, lo;
            if (!unit(i, hi)) return false;
            if (hi < 0xd800 || hi > 0xdfff) { i += 5; continue; }
            if (hi > 0xdbff || !unit(i + 6, lo) || lo < 0xdc00 || lo > 0xdfff) return false;
            const u32 cp = 0x10000 + ((hi - 0xd800) << 10) + lo - 0xdc00;
            normalized.append(text.substr(start, i - start));
            normalized.push_back(static_cast<char>(0xf0 | (cp >> 18)));
            for (auto shift : {12, 6, 0}) normalized.push_back(static_cast<char>(0x80 | ((cp >> shift) & 63)));
            i += 11;
            start = i + 1;
        }
    }
    if (start) {
        normalized.append(text.substr(start));
        text = normalized;
    }
    return true;
}

bool known_fields(const json::Value& object, std::initializer_list<std::string_view> keys, std::string& error) {
    for (const auto& [key, value] : object.o) {
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
            error = "unknown dirty manifest field: " + key;
            return false;
        }
        if (object.get(key) != &value) {
            error = "duplicate dirty manifest field: " + key;
            return false;
        }
    }
    return true;
}

bool valid_manifest(const DirtyManifest& manifest) {
    if (manifest.version != 1) return false;
    std::set<std::pair<std::string_view, DirtyAction>> seen;
    for (const auto& e : manifest.entries) {
        if (e.package_path.empty() || !valid_utf8(e.package_path) || dirty_action_name(e.action).empty() ||
            !valid_utf8(e.reason) || e.saved_hash_hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos ||
            !seen.emplace(e.package_path, e.action).second) return false;
    }
    return true;
}

}

std::string serialize_dirty_manifest(const DirtyManifest& manifest) {
    if (!valid_manifest(manifest)) return {};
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
    std::string normalized;
    if (!prepare_json(json_text, normalized)) {
        err_out = "invalid dirty manifest JSON";
        return false;
    }
    json::Value root;
    if (!json::parse(json_text, root, err_out)) return false;
    if (root.kind != json::Value::Kind::Object) {
        err_out = "dirty manifest root must be a JSON object";
        return false;
    }
    if (!known_fields(root, {"version", "entries"}, err_out)) return false;
    DirtyManifest parsed;
    if (const auto* ver = root.get("version")) {
        if (!(ver->kind == json::Value::Kind::UInt && ver->u == 1) &&
            !(ver->kind == json::Value::Kind::Int && ver->i == 1)) {
            err_out = "unsupported dirty manifest version (expected integer 1)";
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
        if (!known_fields(item, {"package", "action", "reason", "saved_hash"}, err_out)) return false;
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
        const auto* reason = item.get("reason");
        const auto* hash = item.get("saved_hash");
        if ((reason && reason->kind != json::Value::Kind::String) || (hash && hash->kind != json::Value::Kind::String)) {
            err_out = "dirty manifest reason and saved_hash must be strings";
            return false;
        }
        if (reason) e.reason = reason->s;
        if (hash) e.saved_hash_hex = hash->s;
        parsed.entries.push_back(std::move(e));
    }
    if (!valid_manifest(parsed)) {
        err_out = "invalid dirty manifest text, saved_hash or duplicate package/action";
        return false;
    }
    out = std::move(parsed);
    return true;
}

bool save_dirty_manifest(const std::string& path, const DirtyManifest& manifest, std::string& err_out) {
    const std::string data = serialize_dirty_manifest(manifest);
    if (data.empty() || path.empty() || path.find('\0') != std::string::npos) {
        err_out = "invalid dirty manifest or path";
        return false;
    }
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() != std::filesystem::file_type::not_found) {
        if (!std::filesystem::is_regular_file(status)) {
            err_out = "dirty manifest target is not a regular file: " + path;
            return false;
        }
        DirtyManifest previous;
        if (!load_dirty_manifest(path, previous, err_out)) return false;
    }
    const std::span<const u8> bytes(reinterpret_cast<const u8*>(data.data()), data.size());
    return atomic_write_file(path, bytes, err_out);
}

bool load_dirty_manifest(const std::string& path, DirtyManifest& out, std::string& err_out) {
    std::error_code ec;
    if (path.find('\0') != std::string::npos || !std::filesystem::is_regular_file(path, ec)) {
        err_out = "expected a regular dirty manifest file: " + path;
        return false;
    }
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs) {
        err_out = "failed to open dirty manifest for read: " + path;
        return false;
    }
    std::string text;
    char buffer[8192];
    while (ifs.read(buffer, sizeof(buffer)) || ifs.gcount()) text.append(buffer, static_cast<size_t>(ifs.gcount()));
    if (ifs.bad() || !ifs.eof()) {
        err_out = "failed to read dirty manifest: " + path;
        return false;
    }
    return parse_dirty_manifest(text, out, err_out);
}

}  // namespace vsl::ext::ue_asset
