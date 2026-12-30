#include "asset_imports.hpp"
#include "asset_names.hpp"
#include "../graph/asset_families.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::detail::asset {
namespace {

bool intrinsic(const Model& m, const PartRec& p) {
    if (p.quoted) return false;
    static constexpr std::string_view names[]{"Type", "true", "false", "null", "bool", "float", "double", "string",
        "text", "name", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "exec", "ref"};
    return std::ranges::any_of(names, [&](auto name) { return m.str(p.name) == name; });
}

const PartRec& part(const Model& m, const RefRec& ref, u32 index) {
    return m.parts[m.chld[ref.parts_off + index]];
}

std::string package_path(const Model& m, const RefRec& ref, u32& count) {
    std::string path;
    if (ref.scope != RefScope::Abs) return path;
    for (count = 0; count < ref.parts_cnt; ++count) {
        const auto& p = part(m, ref, count);
        if (p.sep == PartSep::Dot) break;
        if (p.ordinal != kNoOrdinal || m.str(p.name).find('/') != std::string_view::npos) return {};
        path += '/';
        path += m.str(p.name);
    }
    return path;
}

struct Scopes {
    std::vector<Model::ScopeEntry> entries;
    std::vector<u32> parent;
    std::set<std::pair<u32, u32>> declared;
    std::set<u32> constructors;

    explicit Scopes(const Model& m) : entries(m.scope_entries()), parent(m.entries.size()) {
        for (auto [id, owner, ordinal] : entries) {
            parent[id] = owner;
            const auto& head = m.refs[m.entries[id].head];
            if (ordinal == kNoOrdinal && head.scope == RefScope::None && head.parts_cnt == 1)
                declared.emplace(owner, part(m, head, 0).name);
        }
        for (const auto& t : m.types) {
            if (t.kind == TypeKind::Apply && t.a < m.types.size() && m.types[t.a].kind == TypeKind::Named)
                constructors.insert(m.types[t.a].a);
        }
    }

    bool visible(u32 id, u32 name) const {
        for (;;) {
            if (declared.contains({id, name})) return true;
            if (!id) return false;
            id = parent[id];
        }
    }

    bool object_reference(const Model& m, u32 entry, u32 id, RefRole role) const {
        const auto& tail = m.tails[m.entries[entry].tail];
        if (role == RefRole::Type)
            return tail.kind == TailKind::Typed && m.types[tail.a].kind == TypeKind::Named &&
                   m.types[tail.a].a == id && m.body_container_of(entry);
        if (role != RefRole::Value) return false;
        const auto owner = parent[entry];
        if (m.ref_simple_name(m.entries[parent[owner]].head) == "Rows") return false;
        const auto& outer = m.tails[m.entries[owner].tail];
        if (tail.kind != TailKind::Typed || outer.kind != TailKind::Typed || m.types[outer.a].kind != TypeKind::Named) return true;
        const auto& type = m.refs[m.types[outer.a].a];
        return !type.parts_cnt || m.str(part(m, type, type.parts_cnt - 1).name) != "UserDefinedStruct";
    }
};

std::vector<u32> segments(const Model& m, const RefRec& r, u32 begin, u32 end) {
    return {m.chld.begin() + r.parts_off + begin, m.chld.begin() + r.parts_off + end};
}

void replace(Model& m, u32 id, RefScope scope, const std::vector<u32>& parts) {
    const auto [off, count] = m.push_chld(parts);
    m.refs[id] = {.scope = scope, .parts_off = off, .parts_cnt = count};
}

}

void Imports::add(std::string_view name, std::string_view package) {
    auto [it, added] = owners.try_emplace(folded(name), package);
    if (!added && it->second != package) it->second.clear();
}

void Imports::package(std::string_view path) {
    if (!path.starts_with("/Script/")) {
        const auto name = std::string(path.substr(path.rfind('/') + 1));
        add(name, path);
        add(name + "_C", path);
        add("Default__" + name + "_C", path);
        return;
    }
    auto types = [&](std::initializer_list<std::string_view> names) {
        for (auto name : names) {
            add(name, path);
            add("Default__" + std::string(name), path);
        }
    };
    for (const auto& family : asset_families()) {
        for (auto type : family.classes) {
            const auto dot = type.find('.');
            if (type.substr(0, dot) == path) types({type.substr(dot + 1)});
        }
    }
    if (path == "/Script/CoreUObject") types({"Class", "Function", "ScriptStruct", "LinearColor", "MetaData"});
    if (path == "/Script/Engine") types({"Actor", "BlueprintGeneratedClass", "MirrorTableRow", "EdGraph",
        "SimpleConstructionScript", "SCS_Node", "Texture", "MaterialInstanceDynamic", "MaterialInstanceEditorOnlyData",
        "MaterialEditorOnlyData", "MaterialFunctionEditorOnlyData", "MaterialExpressionScalarParameter", "MaterialExpressionVectorParameter"});
    if (path == "/Script/UnrealEd") types({"UserDefinedStructEditorData"});
    if (path == "/Script/UMG") types({"WidgetTree", "UserWidget", "WidgetBlueprintGeneratedClass"});
    if (path == "/Script/PhysicsCore") types({"PhysicalMaterial"});
    if (path == "/Script/Landscape") types({"LandscapeMaterialInstanceConstant"});
    if (path == "/Script/NiagaraEditor") types({"NiagaraScriptSource", "NiagaraGraph"});
    if (path == "/Script/MovieScene") types({"MovieScene"});
}

void Imports::include(const PackageData& pkg) {
    for (const auto& item : pkg.imports) {
        if (item.outer_index > 0 || item.object_name.starts_with('/')) continue;
        std::string_view package = item.package_name;
        if (item.outer_index < 0) {
            const auto index = static_cast<std::size_t>(-(item.outer_index + 1));
            if (index >= pkg.imports.size() || pkg.imports[index].outer_index) continue;
            package = pkg.imports[index].object_name;
        }
        if (package.starts_with('/')) add(item.object_name, package);
    }
}

void Imports::include(const Model& m) {
    u32 count = 0;
    const auto package = package_path(m, m.refs[m.package_ref], count);
    for (auto id : m.root_entries) {
        const auto& head = m.refs[m.entries[id].head];
        if (head.parts_cnt == 1) add(m.str(part(m, head, 0).name), package);
    }
}

void Imports::shorten(Model& m, const BootstrapRegistry* reflection, const Model* original) {
    if (!m.usings.empty()) return;
    struct Use { u32 ref, count; std::string package; bool object; };
    std::vector<Use> uses;
    std::set<std::string> candidates;
    std::set<std::string> blocked;
    std::set<u32> keep;
    const Scopes scopes(m);
    u32 count = 0;
    const auto self = package_path(m, m.refs[m.package_ref], count);
    for (const auto& entry : scopes.entries) {
        for (auto [id, role] : m.entry_references(entry.entry_id)) {
            const auto& r = m.refs[id];
            if (role == RefRole::Head || scopes.constructors.contains(id)) {
                if (r.scope == RefScope::Abs) keep.insert(id);
                continue;
            }
            if (!r.parts_cnt) continue;
            if (r.scope == RefScope::None) {
                const auto& root = part(m, r, 0);
                if (!intrinsic(m, root) && !scopes.visible(entry.parent_id, root.name)) {
                    if (scopes.object_reference(m, entry.entry_id, id, role)) return;
                    blocked.insert(folded(m.str(root.name)));
                }
                continue;
            }
            if (r.scope != RefScope::Abs) continue;
            auto package = package_path(m, r, count);
            if (package.empty() || count == r.parts_cnt || package == self || package.starts_with("/vsl/")) continue;
            const auto& root = part(m, r, count);
            if (root.ordinal != kNoOrdinal) continue;
            add(m.str(root.name), package);
            if (original && id < original->refs.size() && original->refs[id].scope == RefScope::Abs) continue;
            if (intrinsic(m, root) || scopes.visible(entry.entry_id, root.name)) {
                keep.insert(id);
                continue;
            }
            candidates.insert(package);
            uses.push_back({id, count, std::move(package), scopes.object_reference(m, entry.entry_id, id, role)});
        }
    }
    Imports known;
    std::set<std::string> modules;
    for (const auto& path : candidates) {
        known.package(path);
        if (reflection && path.starts_with("/Script/")) modules.insert(path);
    }
    for (const auto& name : blocked) if (known.owners.contains(name)) return;
    if (!modules.empty()) {
        std::set<u32> checked;
        for (const auto& use : uses) {
            const auto name = part(m, m.refs[use.ref], use.count).name;
            if (!checked.insert(name).second) continue;
            for (const auto& module : modules) {
                if (module == use.package || !reflection->find_type(module + '.' + std::string(m.str(name)))) continue;
                blocked.insert(folded(m.str(name)));
                break;
            }
        }
    }
    std::map<std::string, u32> packages;
    for (const auto& [id, prefix, package, object] : uses) {
        const auto r = m.refs[id];
        if (r.scope != RefScope::Abs || keep.contains(id)) continue;
        auto first = part(m, r, prefix);
        const auto key = folded(m.str(first.name));
        if (blocked.contains(key) || owners.at(key) != package) continue;
        const auto owner = known.owners.find(key);
        if (owner == known.owners.end()) {
            if (candidates.size() != 1 || !object) continue;
        } else if (owner->second != package) continue;
        auto [it, added] = packages.try_emplace(package);
        if (added) {
            const auto [off, size] = m.push_chld(segments(m, r, 0, prefix));
            it->second = m.add_ref({.scope = RefScope::Abs, .parts_off = off, .parts_cnt = size});
        }
        auto parts = segments(m, r, prefix, r.parts_cnt);
        first.sep = PartSep::First;
        parts.front() = m.add_part(first);
        replace(m, id, RefScope::None, parts);
    }
    for (const auto& [path, ref] : packages) m.usings.push_back({ref});
    if (!packages.empty()) m.source.clear();
}

void Imports::qualify(Model& m, std::span<const Model* const> documents) {
    if (m.usings.empty()) return;
    u32 count = 0;
    std::map<std::string, u32> packages;
    for (const auto& use : m.usings) {
        const auto& r = m.refs[use.ref];
        const auto path = package_path(m, r, count);
        if (path.empty() || count != r.parts_cnt || use.mounts_cnt || !packages.emplace(path, use.ref).second)
            throw std::runtime_error("invalid or duplicate asset using: " + m.format_ref(use.ref));
    }
    Imports known;
    std::set<std::string> loaded;
    for (const auto* doc : documents) {
        auto path = package_path(*doc, doc->refs[doc->package_ref], count);
        if (!packages.contains(path)) continue;
        known.include(*doc);
        loaded.insert(std::move(path));
    }
    for (const auto& [path, ref] : packages) if (!loaded.contains(path)) known.package(path);
    const Scopes scopes(m);
    auto binding = [&](u32 entry, u32 id, RefRole role) -> u32 {
        if (role == RefRole::Head || scopes.constructors.contains(id)) return 0;
        const auto& root = part(m, m.refs[id], 0);
        if (root.ordinal != kNoOrdinal || intrinsic(m, root) || scopes.visible(scopes.parent[entry], root.name)) return 0;
        const auto it = known.owners.find(folded(m.str(root.name)));
        if (it == known.owners.end()) {
            if (!scopes.object_reference(m, entry, id, role)) return 0;
            if (packages.size() == 1 && loaded.empty()) return packages.begin()->second;
            throw std::runtime_error("unresolved asset reference; use a full path: " + m.format_ref(id));
        }
        if (it->second.empty()) throw std::runtime_error("ambiguous asset reference: " + m.format_ref(id));
        return packages.at(it->second);
    };
    std::vector<u32> prefixes(m.refs.size(), kNoOrdinal);
    for (const auto& entry : scopes.entries) {
        for (auto [id, role] : m.entry_references(entry.entry_id)) {
            if (m.refs[id].scope != RefScope::None || !m.refs[id].parts_cnt) continue;
            const auto prefix = binding(entry.entry_id, id, role);
            if (prefixes[id] != kNoOrdinal && prefixes[id] != prefix)
                throw std::runtime_error("ambiguous shared asset reference: " + m.format_ref(id));
            prefixes[id] = prefix;
        }
    }
    for (u32 id = 1; id < prefixes.size(); ++id) {
        if (!prefixes[id] || prefixes[id] == kNoOrdinal) continue;
        const auto& r = m.refs[id];
        const auto& prefix = m.refs[prefixes[id]];
        auto parts = segments(m, prefix, 0, prefix.parts_cnt);
        auto root = part(m, r, 0);
        root.sep = PartSep::Dot;
        parts.push_back(m.add_part(root));
        parts.insert(parts.end(), m.chld.begin() + r.parts_off + 1, m.chld.begin() + r.parts_off + r.parts_cnt);
        replace(m, id, RefScope::Abs, parts);
    }
    m.usings.clear();
    m.source.clear();
}

}
