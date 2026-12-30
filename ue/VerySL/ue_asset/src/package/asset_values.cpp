#include "asset_inheritance.hpp"
#include "asset_imports.hpp"
#include "asset_links.hpp"
#include "asset_motion.hpp"
#include "asset_names.hpp"
#include "asset_rows.hpp"
#include "asset_view.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <algorithm>
#include <bit>
#include <cstddef>
#include <exception>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace detail::asset {
namespace {

struct Field {
    const Instance* owner;
    u32 id;
    std::string_view parameter{};
    const Model& model() const { return owner->doc.model; }
    std::span<const u32> items() const { return model().container_entries(model().body_container_of(id)); }
};

using Sources = std::map<std::string, std::vector<Field>>;

void replace_items(Model& m, u32 entry, const std::vector<u32>& items) {
    auto& body = m.containers[m.body_container_of(entry)];
    const auto [off, size] = m.push_chld(items);
    body.entries_off = off;
    body.entries_cnt = size;
}

void qualify(const Document& doc, u32 original, Model& out, u32 copy, bool external) {
    const auto& src = doc.model;
    const auto before = src.entry_references(original);
    const auto after = out.entry_references(copy);
    for (std::size_t i = 0; i < before.size(); ++i) {
        auto [ref, role] = before[i];
        if (role == RefRole::Head || src.refs[ref].scope == RefScope::Abs) continue;
        if (auto* target = doc.find(doc.object_path(original, '/'), ref))
            out.refs[after.at(i).ref_id] = doc.qualified(out, target->id, external);
    }
    const auto entries = src.container_entries(src.body_container_of(original));
    const auto block = out.body_container_of(copy);
    for (std::size_t i = 0; i < entries.size(); ++i)
        qualify(doc, entries[i], out, out.container_entries(block)[i], external);
}

bool material(std::string_view type) {
    return type == "/Script/Engine.MaterialInstance" || type == "/Script/Engine.MaterialInstanceConstant" ||
        type == "/Script/Engine.MaterialInstanceDynamic" || type == "/Script/Engine.MaterialFunctionInstance" ||
        type == "/Script/Landscape.LandscapeMaterialInstanceConstant";
}

bool parameters(std::string_view name) {
    return name == "ScalarParameterValues" || name == "VectorParameterValues" ||
        name == "TextureParameterValues" || name == "FontParameterValues" ||
        name == "RuntimeVirtualTextureParameterValues" || name == "SparseVolumeTextureParameterValues";
}

std::string parameter_group(const Model& m, const TailRec& tail) {
    if (tail.kind != TailKind::Typed || m.types[tail.a].kind != TypeKind::Named) return {};
    const auto type = m.format_ref(m.types[tail.a].a);
    if (type == "float") return "ScalarParameterValues";
    if (type == "/Script/CoreUObject.LinearColor") return "VectorParameterValues";
    if (type == "/Script/Engine.Texture") return "TextureParameterValues";
    return {};
}

const Instance* referenced(const Document& doc, u32 field) {
    const auto& m = doc.model;
    const auto& value = m.values[m.value_of_entry(field)];
    if (value.kind != ValueKind::Ref) return nullptr;
    return doc.find(doc.object_path(field, '/'), static_cast<u32>(value.payload));
}

using Key = std::tuple<std::string, std::string, i64>;

bool item_key(const Field& row, bool blackboard, Key& key, std::string& type) {
    const auto& m = row.model();
    if (blackboard) {
        const auto name = string_at(m, row.id, "EntryName");
        if (name.empty()) return false;
        key = {folded(name), {}, 0};
        const auto k = member(m, row.id, "KeyType");
        const auto v = m.value_of_entry(k);
        if (!k) return true;
        if (!v || m.values[v].kind != ValueKind::Ref) return false;
        const auto& doc = row.owner->doc;
        const auto ref = static_cast<u32>(m.values[v].payload);
        if (auto* object = referenced(doc, k)) {
            const auto* cls = object->type.target;
            type = cls ? cls->doc.object_path(cls->id) : object->type.name();
        } else if (m.refs[ref].scope == RefScope::Abs) type = m.format_ref(ref);
        else return false;
        return !type.empty();
    }
    const auto info = member(m, row.id, "ParameterInfo");
    if (!info || !member(m, row.id, "ParameterValue")) return false;
    const auto name = string_at(m, info, "Name"), association = string_at(m, info, "Association");
    const auto v = m.value_of_entry(member(m, info, "Index"));
    if (name.empty() || !v || m.values[v].kind != ValueKind::Int) return false;
    const auto index = std::bit_cast<i64>(m.values[v].payload);
    if (association == "GlobalParameter" ? index != -1 :
        ((association != "LayerParameter" && association != "BlendParameter") || index < 0)) return false;
    key = {folded(name), std::string(association), index};
    return true;
}

struct Values {
    ResolvedAsset& result;
    Model& out;
    std::size_t remaining = std::clamp<std::size_t>(out.entries.size(), 1'048'576, ValidateLimits::offline_max_nodes / 4);

    void consume(std::size_t count) {
        if (count > remaining) throw std::runtime_error("asset inheritance expansion limit exceeded");
        remaining -= count;
    }

    u32 copy(const Instance& n, const Field& field, const std::string& path) {
        if (field.owner == &n) return field.id;
        const auto& doc = field.owner->doc;
        const auto start = out.entries.size();
        const auto id = out.clone_entry_from(doc.model, field.id);
        consume(out.entries.size() - start);
        qualify(doc, field.id, out, id, &doc != &n.doc);
        result.inherited_from.emplace(path, doc.object_path(field.id));
        return id;
    }

    void defaults(const Instance& owner, bool function, Sources& sources) {
        const auto& doc = owner.doc;
        const auto& m = doc.model;
        auto data = owner.id;
        if (const auto editor = member(m, data, "EditorOnlyData")) {
            const auto* target = referenced(doc, editor);
            const auto type = function ? "/Script/Engine.MaterialFunctionEditorOnlyData" : "/Script/Engine.MaterialEditorOnlyData";
            if (!target || target->type.name() != type || doc.scopes[target->id].parent_id != owner.id) return;
            data = target->id;
        }
        const auto collection = member(m, data, "ExpressionCollection");
        const auto list = collection ? member(m, collection, "Expressions") : member(m, data, function ? "FunctionExpressions" : "Expressions");
        if (!list || m.containers[m.body_container_of(list)].kind != ContainerKind::Bracket) return;
        const auto refs = m.container_entries(m.body_container_of(list));
        consume(refs.size());
        for (auto item : refs) {
            const auto* node = referenced(doc, item);
            if (!node || doc.scopes[node->id].parent_id != owner.id) continue;
            const auto back = member(m, node->id, function ? "Function" : "Material");
            if (back && referenced(doc, back) != &owner) continue;
            const auto type = node->type.name();
            const bool scalar = type == "/Script/Engine.MaterialExpressionScalarParameter";
            if (!scalar && type != "/Script/Engine.MaterialExpressionVectorParameter") continue;
            const auto name = string_at(m, node->id, "ParameterName");
            const auto field = member(m, node->id, "DefaultValue");
            if (name.empty() || name == "None" || name.find_first_of("\n\r\0", 0, 3) != name.npos || !field ||
                m.tails[m.entries[field].tail].kind != TailKind::Bind) continue;
            const auto kind = m.values[m.value_of_entry(field)].kind;
            if (scalar ? kind != ValueKind::Float && kind != ValueKind::Int :
                !m.body_container_of(field) || m.containers[m.body_container_of(field)].kind != ContainerKind::Brace) continue;
            sources[scalar ? "ScalarParameterValues" : "VectorParameterValues"].push_back({&owner, field, name});
        }
    }

    bool combine(const Instance& n, const std::vector<Field>& fields, const std::string& group,
                 const std::string& object, std::vector<u32>& body, std::set<std::string>& present) {
        const bool keys = group == "Keys";
        std::map<Key, std::pair<std::size_t, std::string>> positions;
        std::vector<Field> rows;
        std::set<Key> local;
        const Instance* owner = nullptr;
        const Field* list = nullptr;
        auto add = [&](const Field& row, const Key& key, const std::string& type) {
            if (!local.insert(key).second) return false;
            const auto [it, inserted] = positions.try_emplace(key, rows.size(), type);
            if (inserted) rows.push_back(row);
            else {
                if (type != it->second.second || (keys && type.empty())) return false;
                rows[it->second.first] = row;
            }
            return true;
        };
        for (const auto& field : fields) {
            if (field.owner != owner) {
                owner = field.owner;
                local.clear();
            }
            if (!field.parameter.empty()) {
                if (!add(field, {folded(field.parameter), "GlobalParameter", -1}, {})) return false;
                continue;
            }
            list = &field;
            const auto& m = field.model();
            const auto block = m.body_container_of(field.id);
            if (!block || m.containers[block].kind != ContainerKind::Bracket ||
                m.tails[m.entries[field.id].tail].kind != TailKind::Bind) return false;
            consume(field.items().size());
            for (auto id : field.items()) {
                Field row{field.owner, id};
                Key key;
                std::string type;
                if (!item_key(row, keys, key, type) || !add(row, key, type)) return false;
            }
        }
        const auto path = object + '.' + group;
        std::vector<u32> items;
        for (const auto& row : rows) {
            if (row.parameter.empty()) {
                items.push_back(copy(n, row, path + ".#" + std::to_string(items.size())));
                continue;
            }
            if (row.owner == &n) continue;
            const auto name = identifier(row.parameter);
            if (!present.insert(name).second) {
                result.diagnostics.push_back(object + '.' + name + ": conflicting material parameter types or field names");
                continue;
            }
            const auto id = copy(n, row, object + '.' + name);
            if (out.tails[out.entries[id].tail].kind != TailKind::Typed) {
                const auto type = group == "ScalarParameterValues" ? "float" : "/Script/CoreUObject.LinearColor";
                const auto decl = text::parse_text(name + " : " + type);
                if (decl.diags.has_errors() || decl.model.root_entries.size() != 1) throw std::runtime_error("invalid material parameter name");
                const auto& e = decl.model.entries[decl.model.root_entries.front()];
                out.entries[id].head = out.clone_ref_from(decl.model, e.head);
                const auto t = out.clone_type_from(decl.model, decl.model.tails[e.tail].a);
                out.entries[id].tail = out.add_tail({TailKind::Typed, t, out.entries[id].tail});
            }
            body.push_back(id);
        }
        if (!list || (items.empty() && list->owner != &n && !list->items().empty())) return true;
        auto target = list->id;
        if (list->owner != &n) {
            if (!present.insert(group).second) return true;
            target = out.clone_entry_shell_from(list->model(), list->id);
            const auto block = out.add_container({ContainerKind::Bracket, ContainerRole::List});
            const auto value = out.add_value({.payload = block, .kind = ValueKind::Container});
            out.entries[target].tail = out.add_tail({TailKind::Bind, value});
            body.push_back(target);
        }
        replace_items(out, target, items);
        return true;
    }

    void apply(const Instance& n) {
        const auto type = n.type.name();
        const bool mi = material(type), blackboard = type == "/Script/AIModule.BlackboardData";
        std::vector<const Instance*> chain;
        for (auto* o = &n; o; o = o->base.target) {
            if (o->declaration) break;
            consume(1);
            chain.push_back(o);
        }
        Sources fields;
        std::set<std::string> present;
        std::vector<u32> body;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const auto* owner = *it;
            const auto& m = owner->doc.model;
            if (mi && owner != &n && !material(owner->type.name())) {
                const bool function = type == "/Script/Engine.MaterialFunctionInstance";
                if (owner->type.name() == (function ? "/Script/Engine.MaterialFunction" : "/Script/Engine.Material"))
                    defaults(*owner, function, fields);
                continue;
            }
            const auto items = m.container_entries(m.body_container_of(owner->id));
            consume(items.size());
            for (auto id : items) {
                const auto& e = m.entries[id];
                const auto name = m.format_ref(e.head);
                if (owner == &n) {
                    present.insert(name);
                    body.push_back(id);
                }
                if (name.empty() || name == "Template" || name == "Outer" || name == "SuperStruct" ||
                    name == "ClassDefaultObject" || name == "ClassGeneratedBy") continue;
                const auto init = m.initializer_of(e);
                const bool keyed = (mi && parameters(name)) || (blackboard && name == "Keys");
                if (!init || m.tails[init].kind != TailKind::Bind) {
                    fields.erase(name);
                    continue;
                }
                if (mi && !keyed) {
                    const auto group = parameter_group(m, m.tails[e.tail]);
                    const auto& ref = m.refs[e.head];
                    if (group.empty() || ref.scope != RefScope::None || ref.parts_cnt != 1) continue;
                    const auto& part = m.parts[m.chld[ref.parts_off]];
                    if (part.ordinal == kNoOrdinal) fields[group].push_back({owner, id, m.str(part.name)});
                    continue;
                }
                if (blackboard && !keyed) continue;
                auto& sources = fields[name];
                if (!keyed) sources.clear();
                sources.push_back({owner, id});
            }
        }
        const auto object = n.doc.object_path(n.id);
        for (const auto& [name, sources] : fields) {
            const auto& last = sources.back();
            const auto path = object + '.' + name;
            if (mi || blackboard) {
                if (!combine(n, sources, name, object, body, present))
                    result.diagnostics.push_back(path + ": ambiguous inherited entries or incompatible key types");
            } else if (last.owner != &n && !present.contains(name)) body.push_back(copy(n, last, path));
        }
        replace_items(out, n.id, body);
    }
};
}

void resolve_values(const Hierarchy& graph, ResolvedAsset& result) {
    Values values{result, result.model};
    std::set<std::string> missing;
    std::set<const Instance*> visited;
    std::vector<const Instance*> pending;
    for (const auto* n : graph.order) {
        if (&n->doc != &graph.docs.front()) continue;
        pending.push_back(n);
        if (!n->declaration && n->base.target) values.apply(*n);
    }
    while (!pending.empty()) {
        const auto* n = pending.back();
        pending.pop_back();
        if (&n->doc != &graph.docs.front() && !visited.insert(n).second) continue;
        for (const auto* ref : {&n->head, &n->base, &n->defaults}) {
            if (!ref->id) continue;
            if (ref->target) {
                if (&ref->target->doc != &graph.docs.front()) pending.push_back(ref->target);
                continue;
            }
            if (ref->origin->model.refs[ref->id].scope != RefScope::Abs) continue;
            const auto name = ref->name();
            if (!name.starts_with("/Script/") && !name.starts_with("/vsl/") && missing.insert(name).second)
                result.diagnostics.push_back(n->doc.object_path(n->id) + ": unresolved asset " + name);
        }
    }
}
}

bool resolve_asset(const Model& asset, std::span<const Model* const> dependencies,
                   ResolvedAsset& result, std::string& error) {
    try {
        ResolvedAsset next;
        {
            const detail::asset::Hierarchy graph(asset, dependencies);
            next.model = graph.docs.front().model;
            auto& model = next.model;
            if (model.package_mounts_cnt) {
                std::vector<u32> kept;
                for (u32 i = 0; i < model.package_mounts_cnt; ++i) {
                    const auto id = model.chld[model.package_mounts_off + i];
                    if (model.ref_simple_name(model.mounts[id].path) != "UEAssetSource") kept.push_back(id);
                }
                std::tie(model.package_mounts_off, model.package_mounts_cnt) = model.push_chld(kept);
            }
            detail::asset::resolve_values(graph, next);
            std::vector<const Model*> rows;
            for (std::size_t i = 1; i < graph.docs.size(); ++i) rows.push_back(&graph.docs[i].model);
            detail::asset::resolve_rows(next.model, rows);
        }
        detail::asset::resolve_motion(next.model);
        detail::asset::resolve_links(next.model, next.diagnostics);
        if (!asset.usings.empty()) {
            detail::asset::Imports imports;
            for (const auto* doc : dependencies) imports.include(*doc);
            imports.shorten(next.model, nullptr, &asset);
        }
        if (!validate(next.model, &error, {.max_depth = 256, .max_nodes = ValidateLimits::offline_max_nodes})) return false;
        next.model = next.model.compact();
        result = std::move(next);
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}
}
