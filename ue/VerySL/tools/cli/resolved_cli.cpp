#include "resolved_cli.hpp"
#include "package/asset_imports.hpp"
#include "package/asset_view.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"

#include <cstddef>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace vsl;
using namespace vsl::ext::ue_asset;

bool path_part(std::string_view part) {
    return !part.empty() && part.find_first_of("/\\:.`\n\r") == part.npos && part.find('\0') == part.npos;
}

std::string package_name(const Model& m, u32 ref) {
    const auto& r = m.refs[ref];
    if (r.scope != RefScope::Abs) return {};
    std::string package;
    for (u32 i = 0; i < r.parts_cnt; ++i) {
        const auto& part = m.parts[m.chld[r.parts_off + i]];
        if (i && part.sep == PartSep::Dot) return package;
        const auto name = m.str(part.name);
        if (part.ordinal != kNoOrdinal || !path_part(name)) return {};
        package += '/';
        package += name;
    }
    return ref == m.package_ref ? package : std::string{};
}

std::string mounted_name(const fs::path& file, const AssetMounts& mounts) {
    if (mounts.empty()) return {};
    const auto source = fs::canonical(file);
    std::string name;
    for (const auto& [root, dir] : mounts) {
        auto rel = source.lexically_relative(dir);
        if (rel.empty() || *rel.begin() == "..") continue;
        if (!name.empty()) return {};
        name = root + '/' + rel.replace_extension().generic_string();
    }
    return name;
}

void dependencies(const Model& m, std::set<std::string>& packages) {
    auto add = [&](u32 ref) {
        auto name = package_name(m, ref);
        if (!name.empty() && !name.starts_with("/Script/")) packages.insert(std::move(name));
    };
    auto add_string = [&](std::string_view path) {
        if (!path.starts_with('/') || path.starts_with("/Script/")) return;
        const auto dot = path.find('.');
        if (dot == path.npos) return;
        path = path.substr(0, dot);
        for (std::size_t i = 1;;) {
            const auto slash = path.find('/', i);
            if (!path_part(path.substr(i, slash - i))) return;
            if (slash == path.npos) break;
            i = slash + 1;
        }
        packages.emplace(path);
    };
    for (const auto& scope : m.scope_entries()) {
        const auto& e = m.entries[scope.entry_id];
        const auto& tail = m.tails[e.tail];
        if (tail.kind == TailKind::Typed && tail.b && m.tails[tail.b].kind == TailKind::Bare &&
            m.types[tail.a].kind == TypeKind::Named) {
            const auto& parent = m.entries[scope.parent_id];
            const auto& owner = m.tails[parent.tail];
            if (owner.kind == TailKind::Bare && m.ref_simple_name(parent.head) == "NewVariables") continue;
            if (owner.kind == TailKind::Typed && m.types[owner.a].kind == TypeKind::Named &&
                m.format_ref(m.types[owner.a].a) == "/Script/CoreUObject.Function") continue;
            add(m.types[tail.a].a);
        }
        const auto key = m.ref_simple_name(e.head);
        if (key != "RowStruct" && key != "Template" && key != "ClassDefaultObject" && key != "SubCategoryObject") continue;
        auto value = m.value_of_entry(e);
        if (key == "SubCategoryObject" && m.body_container_of(e)) {
            for (auto item : m.container_entries(m.body_container_of(e)))
                if (m.ref_simple_name(m.entries[item].head) == "AssetPath") value = m.value_of_entry(item);
        }
        const auto& v = m.values[value];
        if (v.kind == ValueKind::Ref) add(static_cast<u32>(v.payload));
        else if (key == "SubCategoryObject" && v.kind == ValueKind::String) add_string(m.str(static_cast<u32>(v.payload)));
    }
}
}

bool add_resolved_mount(AssetMounts& mounts, const std::string& spec) {
    const auto eq = spec.find('=');
    if (eq == spec.npos || !spec.starts_with('/') || !path_part(spec.substr(1, eq - 1)) || spec.substr(0, eq) == "/Script")
        return false;
    const fs::path dir(spec.substr(eq + 1));
    return fs::is_directory(dir) && mounts.emplace(spec.substr(0, eq), fs::canonical(dir)).second;
}

bool export_resolved(std::span<const vsl::u8> bytes, const fs::path& file, const std::string& package,
                     const AssetMounts& mounts, const PackageReadOptions& options,
                     const CodecRegistry* codecs, Model& model, std::string& error) {
    detail::asset::Imports imports;
    auto read = [&](std::span<const u8> data, const std::string& path, Model& out) {
        PackageData pkg;
        if (!read_ue_uasset(data, pkg, error, options)) return false;
        SerializationContext context;
        context.keep_exports = false;
        if (!detail::project_asset(pkg, path, {}, codecs, out, error, nullptr, &context, true, detail::AssetNames::Qualified))
            return false;
        imports.include(pkg);
        imports.include(out);
        for (const auto& message : context.diagnostics) std::cerr << "warning: " << message << '\n';
        return true;
    };
    Model source;
    if (!read(bytes, package.empty() ? mounted_name(file, mounts) : package, source)) return false;
    std::deque<Model> loaded;
    std::vector<const Model*> docs;
    std::set<std::string> seen{package_name(source, source.package_ref)}, pending;
    if (!mounts.empty()) dependencies(source, pending);
    std::size_t budget = 128u << 20;
    while (!pending.empty()) {
        auto path = pending.extract(pending.begin()).value();
        if (!seen.insert(path).second) continue;
        const auto slash = path.find('/', 1);
        if (slash == path.npos) continue;
        const auto mount = mounts.find(path.substr(0, slash));
        if (mount == mounts.end()) continue;
        const auto target = mount->second / (path.substr(slash + 1) + ".uasset");
        std::error_code ec;
        if (!fs::is_regular_file(target, ec) || fs::canonical(target, ec) != target || ec) {
            std::cerr << "warning: missing or unsafe dependency " << path << '\n';
            continue;
        }
        const auto size = fs::file_size(target, ec);
        if (ec || size > budget || loaded.size() == 128) { error = "asset dependency limit exceeded"; return false; }
        budget -= size;
        std::vector<u8> data(size);
        std::ifstream input(target, std::ios::binary);
        if (!input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size)) ||
            !read(data, path, loaded.emplace_back())) {
            error = "cannot read dependency " + path + ": " + error;
            return false;
        }
        docs.push_back(&loaded.back());
        dependencies(loaded.back(), pending);
    }
    ResolvedAsset result;
    if (!resolve_asset(source, docs, result, error)) return false;
    imports.shorten(result.model, options.reflection.get());
    for (const auto& message : result.diagnostics) std::cerr << "warning: " << message << '\n';
    model = std::move(result.model);
    return true;
}
