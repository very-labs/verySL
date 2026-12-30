#include "asset_rows.hpp"
#include "asset_names.hpp"
#include "vsl/text/parser.hpp"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::detail::asset {
namespace {

std::span<const u32> children(const Model& m, u32 id) {
    return m.container_entries(m.body_container_of(id));
}

std::string_view simple(const Model& m, u32 ref) {
    const auto& r = m.refs[ref];
    if (r.scope != RefScope::None || r.parts_cnt != 1) return {};
    const auto& p = m.parts[m.chld[r.parts_off]];
    return p.ordinal == kNoOrdinal ? m.str(p.name) : std::string_view{};
}

std::string path(const Model& m, u32 ref) {
    const auto& r = m.refs[ref];
    if (r.scope != RefScope::Abs && r.scope != RefScope::None && r.scope != RefScope::RelSelf) return {};
    std::string result = r.scope == RefScope::Abs ? "/" : "";
    for (u32 i = 0; i < r.parts_cnt; ++i) {
        const auto& p = m.parts[m.chld[r.parts_off + i]];
        const auto name = m.str(p.name);
        if (p.ordinal != kNoOrdinal || name.empty() || name.find_first_of("/.\r\n\0", 0, 5) != name.npos) return {};
        if (i) result += p.sep == PartSep::Dot ? '.' : '/';
        result += name;
    }
    return result;
}

std::string type(const Model& m, u32 id) {
    const auto& tail = m.tails[m.entries[id].tail];
    if (tail.kind != TailKind::Typed || m.types[tail.a].kind != TypeKind::Named) return {};
    return path(m, m.types[tail.a].a);
}

u32 child(const Model& m, u32 id, std::string_view key) {
    u32 found = 0;
    for (auto item : children(m, id)) {
        if (simple(m, m.entries[item].head) != key) continue;
        if (found) return 0;
        found = item;
    }
    return found;
}

std::string value(const Model& m, u32 id) {
    const auto& v = m.values[m.value_of_entry(id)];
    if (v.kind == ValueKind::String) return std::string(m.str(static_cast<u32>(v.payload)));
    if (v.kind == ValueKind::Ref) return path(m, static_cast<u32>(v.payload));
    return {};
}

std::string get(const Model& m, u32 id, std::string_view key) {
    return value(m, child(m, id, key));
}

bool valid_name(std::string_view name) {
    return !name.empty() && name.find_first_of("\n\r\0", 0, 3) == name.npos;
}

struct ObjectRef {
    const Model* model = nullptr;
    u32 id = 0;
};

using Objects = std::map<std::string, ObjectRef>;
using Names = std::map<std::string, std::string>;
using Counts = std::map<std::string, unsigned>;

Names enum_names(const ObjectRef& object) {
    const auto& [model, id] = object;
    if (!model || type(*model, id) != "/Script/Engine.UserDefinedEnum") return {};
    const auto& m = *model;
    const auto prefix = std::string(simple(m, m.entries[id].head)) + "::";
    Counts members, keys, labels;
    for (auto entry : children(m, id)) {
        if (m.values[m.value_of_entry(entry)].kind == ValueKind::Int)
            ++members[std::string(simple(m, m.entries[entry].head))];
    }
    Names result;
    for (auto item : children(m, child(m, id, "DisplayNameMap"))) {
        const auto key = get(m, item, "key");
        const auto label = get(m, child(m, item, "val"), "Source");
        ++keys[key];
        ++labels[label];
        if (valid_name(key) && valid_name(label) && members[prefix + key] == 1) result[key] = label;
    }
    std::erase_if(result, [&](const auto& pair) { return keys[pair.first] != 1 || labels[pair.second] != 1; });
    return result;
}

struct Field {
    u32 description;
    std::string name, category, object;
    const Names* labels = nullptr;

    std::string display(std::string key, bool is_default) const {
        const auto prefix = object.substr(object.rfind('.') + 1) + "::";
        if (key.starts_with(prefix)) key.erase(0, prefix.size());
        else if (!is_default) return {};
        const auto it = labels->find(key);
        return it == labels->end() ? std::string{} : it->second;
    }
};

using Fields = std::vector<std::pair<std::string, Field>>;

bool is_struct(const std::string& t) {
    return t == "/Script/Engine.UserDefinedStruct" || t == "/Script/CoreUObject.UserDefinedStruct";
}

struct Lookup {
    Objects objects;
    std::map<std::string, Names> enums;

    void index(const Model& m) {
        const auto package = path(m, m.package_ref);
        if (!package.starts_with('/') || package.find_first_of(".:") != package.npos) return;
        for (auto id : m.root_entries) {
            const auto name = simple(m, m.entries[id].head);
            if (!valid_name(name) || name.find_first_of("/.:") != name.npos) continue;
            auto [it, inserted] = objects.emplace(package + '.' + std::string(name), ObjectRef{&m, id});
            if (!inserted) it->second = {};
        }
    }

    Fields fields(const Model& m, u32 id) {
        const auto owner = std::string(simple(m, m.entries[id].head));
        const auto target = get(m, id, "EditorData");
        u32 editor = 0;
        for (auto item : children(m, id)) {
            if (type(m, item) != "/Script/UnrealEd.UserDefinedStructEditorData") continue;
            const auto name = std::string(simple(m, m.entries[item].head));
            if (name.empty() || (target != owner + '.' + name && target != name &&
                target != path(m, m.package_ref) + '.' + owner + '.' + name)) continue;
            if (editor) return {};
            editor = item;
        }
        const auto vars = children(m, child(m, editor, "VariablesDescriptions"));
        Counts names, guids, labels;
        for (auto item : vars) {
            ++names[get(m, item, "VarName")];
            ++guids[get(m, item, "VarGuid")];
            ++labels[get(m, item, "FriendlyName")];
        }
        const auto ids = child(m, id, "PropertyIDs");
        Names properties;
        std::set<std::string> property_ids;
        for (auto item : children(m, ids)) {
            const auto guid = get(m, item, "ID");
            if (!properties.emplace(get(m, item, "Name"), guid).second || !property_ids.insert(guid).second) return {};
        }
        Fields result;
        for (auto item : vars) {
            const auto key = get(m, item, "VarName"), guid = get(m, item, "VarGuid"), label = get(m, item, "FriendlyName");
            if (!valid_name(label) || names[key] != 1 || guids[guid] != 1 || labels[label] != 1 ||
                guid.size() != 32 || guid.find_first_not_of("0123456789abcdefABCDEF") != guid.npos ||
                guid.find_first_not_of('0') == guid.npos || !key.ends_with('_' + guid) || (ids && properties[key] != guid)) continue;
            const auto container = get(m, item, "ContainerType");
            if (child(m, item, "ContainerType") && container != "EPinContainerType::None" && container != "None") continue;
            const auto sub = child(m, item, "SubCategoryObject");
            if (!get(m, sub, "SubPath").empty()) continue;
            auto object = m.body_container_of(sub) ? get(m, sub, "AssetPath") : value(m, sub);
            if (sub && object.empty() && m.values[m.value_of_entry(sub)].kind != ValueKind::String) continue;
            if (object == "None") object.clear();
            Field f{item, label, get(m, item, "Category"), object};
            if (f.category.empty() || (f.category == "byte" && !sub)) continue;
            if (!object.empty() && (f.category == "int" || f.category == "float" || f.category == "bool")) continue;
            if (f.category == "byte" && !object.empty()) {
                auto [it, added] = enums.try_emplace(object);
                if (added) it->second = enum_names(objects[object]);
                if (it->second.empty()) continue;
                f.labels = &it->second;
            }
            result.emplace_back(key, std::move(f));
        }
        return result;
    }
};

void rows(Model& m, u32 table, Lookup& lookup) {
    const auto row_type = get(m, table, "RowStruct");
    const auto [model, id] = lookup.objects[row_type];
    if (!model || !is_struct(type(*model, id))) return;
    const auto short_name = get(m, table, "RowStructName");
    if (!short_name.empty() && short_name != simple(*model, model->entries[id].head)) return;
    const auto descriptions = lookup.fields(*model, id);
    if (descriptions.empty()) return;
    std::map<std::string_view, const Field*> fields;
    for (const auto& [name, field] : descriptions) fields.emplace(name, &field);
    std::map<std::string, u32> symbols;
    auto symbol = [&](const std::string& name) {
        auto& ref = symbols[name];
        if (!ref) {
            const auto part = m.add_part({.quoted = identifier(name) != name, .name = m.intern_string(name)});
            const auto [off, count] = m.push_chld({part});
            ref = m.add_ref({.parts_off = off, .parts_cnt = count});
        }
        return ref;
    };
    const auto list = child(m, table, "Rows");
    if (m.containers[m.body_container_of(list)].kind != ContainerKind::Brace || !type(m, list).empty()) return;
    const auto row_count = children(m, list).size();
    for (std::size_t i = 0; i < row_count; ++i) {
        const auto row = children(m, list)[i];
        if (type(m, row) != row_type) continue;
        Counts used;
        for (auto cell : children(m, row)) ++used[std::string(simple(m, m.entries[cell].head))];
        const auto cell_count = children(m, row).size();
        for (std::size_t j = 0; j < cell_count; ++j) {
            const auto cell = children(m, row)[j];
            if (m.tails[m.entries[cell].tail].kind != TailKind::Bind) continue;
            const auto key = std::string(simple(m, m.entries[cell].head));
            const auto it = fields.find(key);
            if (it == fields.end() || used[key] != 1 || used.contains(it->second->name)) continue;
            const auto& f = *it->second;
            const auto label = f.labels ? f.display(value(m, cell), false) : std::string{};
            if (f.labels && label.empty()) continue;
            m.entries[cell].head = symbol(f.name);
            if (label.empty()) continue;
            const auto val = m.add_value({.payload = symbol(label), .kind = ValueKind::Ref});
            m.entries[cell].tail = m.add_tail({TailKind::Bind, val});
        }
    }
}

template<class T> bool number(const std::string& s) {
    T parsed{};
    const auto end = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(s.data(), end, parsed);
    return ptr == end && ec == std::errc{} && std::isfinite(parsed);
}

bool script_type(std::string_view path) {
    if (!path.starts_with("/Script/")) return false;
    path.remove_prefix(8);
    const auto dot = path.find('.');
    return dot && dot != path.npos && dot + 1 < path.size() && path.find('.', dot + 1) == path.npos &&
           path.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") == path.npos;
}

void declarations(Model& m, u32 id, Lookup& lookup) {
    const auto fields = lookup.fields(m, id);
    std::string source;
    for (const auto& [key, f] : fields) {
        if (child(m, id, f.name) || child(m, id, key)) continue;
        const auto saved = get(m, f.description, "DefaultValue");
        if (child(m, f.description, "CurrentDefaultValue") && get(m, f.description, "CurrentDefaultValue") != saved) continue;
        std::string t, initial = saved;
        if (f.labels) {
            t = reference(f.object);
            if (!saved.empty()) {
                const auto label = f.display(saved, true);
                if (label.empty()) continue;
                initial = identifier(label);
            }
        } else if ((f.category == "softobject" || f.category == "softclass") &&
                   script_type(f.object) && (saved.empty() || saved == "None")) {
            t = (f.category == "softobject" ? "SoftObject<" : "SoftClass<") + reference(f.object) + '>';
            if (saved == "None") initial = "null";
        } else if (!f.object.empty()) continue;
        else if (f.category == "int" && (saved.empty() || number<std::int32_t>(saved))) t = "int32";
        else if (f.category == "float" && (saved.empty() || number<float>(saved))) t = "float";
        else if (f.category == "bool" && (saved.empty() || saved == "true" || saved == "false")) t = "bool";
        else continue;
        source += identifier(f.name) + " : " + t + (initial.empty() ? "" : " = " + initial) + '\n';
    }
    if (source.empty()) return;
    const auto parsed = text::parse_text(source);
    if (parsed.diags.has_errors()) return;
    std::vector<u32> items;
    for (auto field : parsed.model.root_entries) items.push_back(m.clone_entry_from(parsed.model, field));
    const auto original = children(m, id);
    items.insert(items.end(), original.begin(), original.end());
    const auto [off, count] = m.push_chld(items);
    auto& container = m.containers[m.body_container_of(id)];
    container.entries_off = off;
    container.entries_cnt = count;
}

}

void resolve_rows(Model& asset, std::span<const Model* const> dependencies) {
    Lookup lookup;
    bool indexed = false;
    for (auto id : asset.root_entries) {
        const auto t = type(asset, id);
        if (t != "/Script/Engine.DataTable" && !is_struct(t)) continue;
        if (!indexed) {
            lookup.index(asset);
            for (auto dep : dependencies) if (dep && dep != &asset) lookup.index(*dep);
            indexed = true;
        }
        if (t == "/Script/Engine.DataTable") rows(asset, id, lookup);
        else declarations(asset, id, lookup);
    }
}

}
