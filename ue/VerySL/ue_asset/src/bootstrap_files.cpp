#include "vsl/ext/ue_asset/bootstrap_files.hpp"
#include "vsl/text/parser.hpp"
#include <blake3.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
namespace fs = std::filesystem;
using Paths = std::vector<std::string>;
using Error = std::runtime_error;

std::string blake3_hex(std::string_view bytes) {
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, bytes.data(), bytes.size());
    unsigned char digest[BLAKE3_OUT_LEN];
    blake3_hasher_finalize(&hasher, digest, sizeof digest);
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(2 * sizeof digest);
    for (auto b : digest) { result += hex[b >> 4]; result += hex[b & 15]; }
    return result;
}

u32 field(const Model& m, u32 row, std::string_view name) {
    auto body = m.body_container_of(row);
    if (!body || m.containers[body].kind != ContainerKind::Brace) throw Error("expected manifest record");
    u32 found = 0;
    for (auto id : m.container_entries(body)) {
        if (m.format_ref(m.entries[id].head) != name) continue;
        if (found) throw Error("duplicate manifest field " + std::string(name));
        found = id;
    }
    if (!found) throw Error("missing manifest field " + std::string(name));
    return found;
}

auto scalar(const Model& m, u32 row, std::string_view name, ValueKind kind) {
    auto value = m.value_of_entry(field(m, row, name));
    if (!value || m.values[value].kind != kind) throw Error("invalid manifest field " + std::string(name));
    return m.values[value].payload;
}

std::string string_field(const Model& m, u32 row, std::string_view name) {
    return std::string(m.str(static_cast<u32>(scalar(m, row, name, ValueKind::String))));
}

void bundle(const fs::path& path, Paths& paths, std::string& engine) {
    std::string source, error;
    if (!read_bootstrap_file(path.string(), source, error)) throw Error(error);
    auto parsed = text::parse_text(source);
    const auto& m = parsed.model;
    if (parsed.diags.has_errors() || m.root_entries.size() != 1) throw Error("invalid bootstrap manifest " + path.string());
    auto root = m.root_entries.front();
    const u32 tail_id = m.entries[root].tail;
    if (tail_id == kNullId || tail_id >= m.tails.size())
        throw Error("unsupported bootstrap manifest (rebuild in full mode) " + path.string());
    const auto& tail = m.tails[tail_id];
    if (tail.kind != TailKind::Typed || tail.a == kNullId || tail.a >= m.types.size() ||
        m.types[tail.a].kind != TypeKind::Named ||
        m.format_ref(m.types[tail.a].a) != "UEBootstrapBundle" || scalar(m, root, "Version", ValueKind::Int) != 2)
        throw Error("unsupported bootstrap manifest (rebuild in full mode) " + path.string());
    auto version = string_field(m, root, "Engine");
    if (version.empty() || (!engine.empty() && engine != version)) throw Error("incompatible bootstrap engine in " + path.string());
    engine = version;
    auto files = m.body_container_of(field(m, root, "Files"));
    if (!files || m.containers[files].kind != ContainerKind::Bracket || m.container_entries(files).empty())
        throw Error("empty or invalid bootstrap manifest Files");
    const auto base = fs::canonical(path.parent_path().empty() ? fs::path(".") : path.parent_path());
    std::unordered_set<std::string> seen;
    for (auto row : m.container_entries(files)) {
        auto rel = string_field(m, row, "Path");
        auto hash = string_field(m, row, "Blake3");
        constexpr std::string_view prefix = "modules/";
        const auto suffix = "/" + hash + ".vsl";
        if (hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != hash.npos ||
            !rel.starts_with(prefix) || !rel.ends_with(suffix) || rel.size() <= prefix.size() + suffix.size() ||
            !seen.insert(rel).second)
            throw Error("invalid or duplicate bootstrap shard " + rel);
        const auto module = std::string_view(rel).substr(prefix.size(), rel.size() - prefix.size() - suffix.size());
        if (module.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != module.npos)
            throw Error("invalid bootstrap shard module " + rel);
        auto file = base / fs::path(rel).make_preferred();
        if (fs::canonical(file) != file || file.lexically_normal() != file || !fs::is_regular_file(file) ||
            fs::file_size(file) != scalar(m, row, "Bytes", ValueKind::Int)) throw Error("invalid bootstrap shard " + rel);
        paths.push_back(file.string());
    }
}

void expand(const Paths& input, Paths& out, bool override_layer, std::string& engine) {
    for (const auto& name : input) {
        fs::path path(name);
        if (!fs::is_directory(path)) {
            if (path.filename() == "manifest.vsl") bundle(path, out, engine);
            else out.push_back(name);
        } else if (fs::exists(path / "manifest.vsl")) {
            bundle(path / "manifest.vsl", out, engine);
        } else if (override_layer && !fs::exists(path / "modules")) {
            Paths overrides;
            for (const auto& item : fs::recursive_directory_iterator(path)) {
                if (item.is_symlink() || !item.is_regular_file() || item.path().extension() != ".vsl") continue;
                if (item.path().filename() == "manifest.vsl") throw Error("pass nested bootstrap bundles separately");
                overrides.push_back(item.path().string());
            }
            std::sort(overrides.begin(), overrides.end());
            out.insert(out.end(), overrides.begin(), overrides.end());
        } else throw Error("missing manifest.vsl in " + name);
    }
}
} // namespace

bool read_bootstrap_file(const std::string& path, std::string& text, std::string& error) {
    try {
        std::ifstream stream(fs::path(path), std::ios::binary | std::ios::ate);
        auto size = stream.tellg();
        if (size < 0) throw Error("cannot open bootstrap file");
        text.resize(static_cast<size_t>(size));
        if (!stream.seekg(0).read(text.data(), size)) throw Error("cannot read bootstrap file");
        const auto hash = fs::path(path).stem().string();
        if (hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == hash.npos && blake3_hex(text) != hash)
            throw Error("bootstrap BLAKE3 mismatch");
        return true;
    } catch (const std::exception& e) { error = std::string(e.what()) + ": " + path; return false; }
}

bool expand_bootstrap_files(const BootstrapLayers& input, BootstrapLayers& expanded, std::string& error,
                            std::string* manifest_engine) {
    try {
        BootstrapLayers next;
        std::string engine;
        expand(input.engine, next.engine, false, engine);
        expand(input.fork_overrides, next.fork_overrides, true, engine);
        expand(input.project_overrides, next.project_overrides, true, engine);
        if (manifest_engine) *manifest_engine = std::move(engine);
        expanded = std::move(next);
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
} // namespace vsl::ext::ue_asset
