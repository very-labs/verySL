#include "vsl/ext/ue_asset/baseline.hpp"
#include "vsl/ext/ue_asset/atomic_write.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/payload_index.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
namespace fs = std::filesystem;
using Error = std::runtime_error;
using Bytes = std::vector<u8>;
constexpr std::array<std::string_view, 7> extensions{
    ".uasset", ".umap", ".uexp", ".ubulk", ".uptnl", ".m.ubulk", ".upayload"};

struct File {
    std::string suffix;
    u64 size;
    std::string hash;
};

std::string lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}

size_t role(const std::string& suffix) {
    const auto it = std::find(extensions.begin(), extensions.end(), lower(suffix));
    if (it == extensions.end()) throw Error("unsupported baseline suffix");
    return static_cast<size_t>(it - extensions.begin());
}

std::span<const u8> bytes(const std::string& text) {
    return {reinterpret_cast<const u8*>(text.data()), text.size()};
}

std::string serialize(const std::vector<File>& files) {
    std::string text = "Baseline : UEAssetBaseline {\n  Version = 1\n  Scope = \"loose-files-only\"\n  Files = [\n";
    for (const auto& file : files) {
        text += "    { Suffix = \"" + file.suffix + "\", Bytes = " + std::to_string(file.size) +
                ", Blake3 = \"" + file.hash + "\" }\n";
    }
    text += "  ]\n";
    return text + "  ManifestBlake3 = \"" + package_blake3(bytes(text)) + "\"\n}\n";
}

std::vector<File> parse(const std::string& source) {
    const auto parsed = text::parse_text(source);
    const auto& model = parsed.model;
    if (parsed.diags.has_errors() || model.root_entries.size() != 1) throw Error("invalid baseline VSL");
    auto fields = [&](u32 entry, size_t count) {
        auto body = model.body_container_of(entry);
        if (!body || model.container_entries(body).size() != count) throw Error("invalid baseline record");
        return model.container_entries(body);
    };
    auto scalar = [&](u32 entry, ValueKind kind) {
        auto id = model.value_of_entry(entry);
        if (!id || model.values[id].kind != kind) throw Error("invalid baseline field");
        return model.values[id].payload;
    };
    const auto root = fields(model.root_entries.front(), 4);
    const auto list = model.body_container_of(root[2]);
    if (!list || model.container_entries(list).empty()) throw Error("missing baseline files");
    std::vector<File> files;
    size_t previous = 1;
    for (auto row : model.container_entries(list)) {
        auto values = fields(row, 3);
        File file{std::string(model.str(static_cast<u32>(scalar(values[0], ValueKind::String)))),
                  scalar(values[1], ValueKind::Int),
                  std::string(model.str(static_cast<u32>(scalar(values[2], ValueKind::String))))};
        const auto index = role(file.suffix);
        if (files.empty() ? index > 1 || !file.size : index <= previous)
            throw Error("missing, duplicate or unordered baseline file");
        previous = std::max(previous, index);
        if (file.hash.size() != 64 || file.hash.find_first_not_of("0123456789abcdef") != std::string::npos)
            throw Error("invalid baseline BLAKE3 digest");
        for (const auto& other : files) {
            if (other.hash == file.hash && other.size != file.size) throw Error("conflicting baseline sizes");
        }
        files.push_back(std::move(file));
    }
    if (serialize(files) != source) throw Error("noncanonical baseline or manifest BLAKE3 mismatch");
    return files;
}

bool present(const fs::path& path) {
    const auto status = fs::symlink_status(path);
    if (status.type() == fs::file_type::not_found) return false;
    if (!fs::is_regular_file(status)) throw Error("expected regular baseline file: " + path.string());
    return true;
}

Bytes read(const fs::path& path, u64 expected) {
    if (!present(path) || fs::file_size(path) != expected || expected > std::numeric_limits<std::streamsize>::max() ||
        expected > Bytes{}.max_size()) throw Error("missing file or size mismatch: " + path.string());
    std::ifstream in(path, std::ios::binary);
    Bytes data(static_cast<size_t>(expected));
    if (!in || (expected && !in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(expected))) ||
        in.peek() != std::char_traits<char>::eof() || in.bad()) throw Error("cannot read baseline file: " + path.string());
    return data;
}

enum class Use { Preserve, Edit };

void check_trailer(std::span<const u8> data, Use use) {
    constexpr std::array<u8, 8> footer{0x76, 0xde, 0x38, 0x51, 0x04, 0xca, 0xbf, 0x29};
    if (data.size() < 20 || !std::equal(footer.begin(), footer.end(), data.end() - 20)) return;
    PackageTrailerLayout trailer;
    std::string error;
    if (!inspect_package_trailer(data, trailer, error)) throw Error(error);
    for (const auto& payload : trailer.payloads) {
        if (payload.access_mode) throw Error("external " + std::string(access_mode_name(payload.access_mode)) +
                                             " payload not fetched: " + payload.id_hex);
    }
    if (use == Use::Edit && !validate_local_payload_headers(data, trailer, error)) throw Error(error);
}

using Neighbors = std::map<size_t, fs::path>;

Neighbors neighbors(const fs::path& asset) {
    const auto primary = role(asset.extension().string());
    if (primary > 1) throw Error("expected .uasset or .umap");
    const auto dir = asset.has_parent_path() ? asset.parent_path() : fs::path(".");
    Neighbors found;
    if (!fs::exists(dir)) return found;
    const auto stem = lower(asset.stem().string());
    for (const auto& entry : fs::directory_iterator(dir)) {
        auto name = lower(entry.path().filename().string());
        if (!name.starts_with(stem)) continue;
        auto it = std::find(extensions.begin(), extensions.end(), std::string_view(name).substr(stem.size()));
        if (it == extensions.end()) continue;
        auto index = static_cast<size_t>(it - extensions.begin());
        if ((index < 2 && index != primary) || !found.emplace(index, entry.path()).second)
            throw Error("ambiguous baseline neighbors");
        if (!present(entry.path())) throw Error("missing baseline neighbor");
    }
    return found;
}

void check_path(const fs::path& path) {
    if (path.empty() || path.native().find(fs::path::value_type{}) != fs::path::string_type::npos)
        throw Error("invalid baseline path");
}

void check_paths(const fs::path& manifest, const fs::path& store) {
    check_path(manifest);
    check_path(store);
    if (lower(manifest.extension().string()) != ".vsl") throw Error("expected .vsl baseline manifest");
    auto dir = store;
    while (dir.has_relative_path() && (dir.filename().empty() || dir.filename() == ".") && dir.has_parent_path())
        dir = dir.parent_path();
    const auto status = fs::symlink_status(dir);
    if (status.type() != fs::file_type::not_found && !fs::is_directory(status)) throw Error("invalid baseline store");
}

std::vector<File> read_manifest(const fs::path& manifest, const fs::path& store) {
    check_paths(manifest, store);
    const auto size = present(manifest) ? fs::file_size(manifest) : 0;
    if (!size || size > 4096) throw Error("missing or invalid baseline manifest");
    const auto source = read(manifest, size);
    return parse(std::string(source.begin(), source.end()));
}

Bytes read_object(const fs::path& store, const File& file, Use use) {
    auto data = read(store / file.hash, file.size);
    if (package_blake3(data) != file.hash) throw Error("baseline BLAKE3 mismatch");
    check_trailer(data, use);
    return data;
}

}

bool archive_baseline(const fs::path& input, const fs::path& store, const fs::path& manifest, std::string& error) {
    error.clear();
    try {
        check_path(input);
        check_paths(manifest, store);
        if (!present(input) || !fs::file_size(input)) throw Error("missing or empty baseline package");
        const auto paths = neighbors(input);
        if (paths.empty() || paths.begin()->first > 1 || !fs::equivalent(paths.begin()->second, input))
            throw Error("missing baseline package");
        std::vector<File> files;
        std::map<std::string, Bytes> blobs;
        std::vector<AtomicBatchItem> batch;
        for (const auto& [index, path] : paths) {
            auto data = read(path, fs::file_size(path));
            check_trailer(data, Use::Preserve);
            auto name = path.filename().string();
            files.push_back({name.substr(name.size() - extensions[index].size()), data.size(), package_blake3(data)});
            auto [item, added] = blobs.try_emplace(files.back().hash, std::move(data));
            if (!added) continue;
            const auto target = store / item->first;
            if (!present(target)) batch.push_back({target.string(), item->second});
            else if (read(target, item->second.size()) != item->second) throw Error("corrupt BLAKE3 store object");
        }
        const auto text = serialize(files);
        batch.push_back({manifest.string(), bytes(text)});
        return atomic_write_batch(batch, error);
    } catch (const std::exception& e) { error = e.what(); return false; }
}

bool restore_baseline(const fs::path& manifest, const fs::path& store, const fs::path& output, std::string& error) {
    error.clear();
    try {
        check_path(output);
        const auto files = read_manifest(manifest, store);
        if (role(output.extension().string()) != role(files.front().suffix)) throw Error("package extension mismatch");
        auto existing = neighbors(output);
        std::map<std::string, Bytes> blobs;
        std::vector<AtomicBatchItem> batch;
        for (const auto& file : files) {
            const auto index = role(file.suffix);
            auto target = output;
            if (index > 1) target.replace_extension(file.suffix);
            if (existing.erase(index) && !present(target)) throw Error("output casing conflict");
            auto [item, added] = blobs.try_emplace(file.hash);
            if (added) item->second = read_object(store, file, Use::Preserve);
            batch.push_back({target.string(), item->second});
        }
        if (!existing.empty()) throw Error("untracked sidecar at restore destination");
        std::reverse(batch.begin(), batch.end());
        return atomic_write_batch(batch, error);
    } catch (const std::exception& e) { error = e.what(); return false; }
}

bool read_baseline_asset(const fs::path& manifest, const fs::path& store, Bytes& bytes, std::string& error) {
    error.clear();
    try {
        const auto files = read_manifest(manifest, store);
        if (files.size() != 1 || role(files.front().suffix) != 0)
            throw Error("expected a single .uasset baseline without sidecars");
        bytes = read_object(store, files.front(), Use::Edit);
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}

}
