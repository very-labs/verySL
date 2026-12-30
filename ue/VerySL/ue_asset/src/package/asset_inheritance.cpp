#include "asset_inheritance.hpp"
#include "asset_imports.hpp"
#include "asset_view.hpp"
#include "vsl/model/validate.hpp"

#include <algorithm>
#include <exception>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace detail::asset {
namespace {

u32 reference_value(const Model& m, u32 id, std::string_view name) {
    const auto value = m.value_of_entry(member(m, id, name));
    if (!value || m.values[value].kind != ValueKind::Ref) return 0;
    return static_cast<u32>(m.values[value].payload);
}

struct ObjectClass {
    u32 ref = 0;
    bool declaration = false;
};

ObjectClass object_class(const Model& m, u32 id) {
    const auto& entry = m.entries[id];
    ObjectClass result;
    auto set = [&](ObjectClass info) {
        if (result.ref) throw std::runtime_error("multiple class references on " + m.format_ref(entry.head));
        result = info;
    };
    if (member(m, id, "class") || member(m, id, "metaclass"))
        throw std::runtime_error("use anonymous Class or MetaClass metadata on " + m.format_ref(entry.head));
    for (u32 i = 0; i < entry.mounts_cnt; ++i) {
        const auto& mount = m.mounts[m.chld[entry.mounts_off + i]];
        if (mount.path || mount.payload_kind != MountPayloadKind::Container) continue;
        for (auto field : m.container_entries(mount.payload)) {
            const auto& e = m.entries[field];
            const auto key = m.format_ref(e.head);
            if (key != "Class" && key != "MetaClass") continue;
            const auto& t = m.tails[e.tail];
            const auto ref = t.kind == TailKind::Bind && m.values[t.a].kind == ValueKind::Ref
                ? static_cast<u32>(m.values[t.a].payload) : 0;
            const auto name = m.ref_simple_name(ref);
            if (e.params || e.typeargs_cnt || !ref || name == "true" || name == "false")
                throw std::runtime_error("expected a " + key + " reference on " + m.format_ref(entry.head));
            set({ref, key == "MetaClass"});
        }
    }
    return result;
}

bool field(const Model& m, u32 id) {
    const auto& e = m.entries[id];
    return e.head && e.tail && m.tails[e.tail].kind == TailKind::Typed && !m.tails[e.tail].b;
}

bool field_description(const Model& m, u32 id, u32 parent) {
    if (!parent) return false;
    const auto& e = m.entries[parent];
    const auto& t = m.tails[e.tail];
    if (t.kind == TailKind::Bare) return m.ref_simple_name(e.head) == "NewVariables";
    return t.kind == TailKind::Typed && m.types[t.a].kind == TypeKind::Named &&
           m.format_ref(m.types[t.a].a) == "/Script/CoreUObject.Function" && reference_value(m, id, "Role");
}

std::string field_type(const Model& m, u32 id) {
    const auto& t = m.types[id];
    if (t.kind == TypeKind::Named) return m.format_ref(t.a);
    if (t.kind == TypeKind::Seq) {
        auto type = '[' + field_type(m, t.a) + ']';
        if (t.b) type += '[' + std::to_string(t.b) + ']';
        return type;
    }
    if (t.kind != TypeKind::Apply) throw std::runtime_error("unsupported asset field type");
    auto type = field_type(m, t.a) + '<';
    for (u32 i = 0; i < t.c; ++i) {
        if (i) type += ", ";
        type += field_type(m, m.chld[t.b + i]);
    }
    return type + '>';
}

u32 symbol(Model& m, std::string_view name) {
    auto [off, count] = m.push_chld({m.add_part({.name = m.intern_string(name)})});
    return m.add_ref({.parts_off = off, .parts_cnt = count});
}

u32 binding(Model& m, std::string_view key, ValueKind kind, u32 payload) {
    const auto head = key.empty() ? 0 : symbol(m, key);
    const auto value = m.add_value({.payload = payload, .kind = kind});
    const auto tail = m.add_tail({head ? TailKind::Bind : TailKind::Bare, value});
    return m.add_entry({.head = head, .tail = tail});
}

u32 group(Model& m, std::string_view key, const std::vector<u32>& items) {
    auto [off, count] = m.push_chld(items);
    const auto container = m.add_container({key.empty() ? ContainerKind::Brace : ContainerKind::Bracket,
        key.empty() ? ContainerRole::Object : ContainerRole::List, off, count});
    return binding(m, key, ValueKind::Container, container);
}

void lower_type(const Model& src, Model& m, const Instance& node, u32 id, std::vector<u32>& body) {
    const auto type = node.head.name();
    if (node.base.id) body.push_back(group(m, "base", {binding(m, {}, ValueKind::Ref, node.base.at(m, node.path, true))}));
    if (type == "/Script/Engine.UserDefinedEnum") {
        body.push_back(binding(m, "kind", ValueKind::Ref, symbol(m, "enum")));
        std::vector<u32> values;
        for (auto item : src.container_entries(src.body_container_of(id))) {
            const auto v = src.value_of_entry(item);
            if (v && src.values[v].kind == ValueKind::Int)
                values.push_back(binding(m, {}, ValueKind::String, m.intern_string(src.format_ref(src.entries[item].head))));
        }
        body.push_back(group(m, "values", values));
    }
    std::vector<u32> fields;
    for (auto item : src.container_entries(src.body_container_of(id))) {
        if (!field(src, item)) continue;
        const auto& e = src.entries[item];
        const auto name = m.intern_string(src.format_ref(e.head));
        const auto value = m.intern_string(field_type(src, src.tails[e.tail].a));
        fields.push_back(group(m, {}, {binding(m, "name", ValueKind::String, name), binding(m, "type", ValueKind::String, value)}));
    }
    if (!fields.empty()) {
        if (member(src, id, "fields")) throw std::runtime_error("mixed direct and explicit asset fields");
        body.push_back(group(m, "fields", fields));
    }
}
}

Document::Document(const Model& m)
    : model(m), resolver(m), package(m.format_ref(m.package_ref)), scopes(m.entries.size()), objects(m.entries.size()) {
    const auto entries = m.scope_entries();
    for (auto item : entries) scopes[item.entry_id] = item;
    if (entries.size() == resolver.by_path().size()) return;
    for (auto item : entries) {
        const auto id = item.entry_id;
        const auto& tail = m.tails[m.entries[id].tail];
        if (tail.kind != TailKind::Typed || !tail.b || !m.body_container_of(id)) continue;
        const auto path = object_path(id, '/');
        if (resolver.by_path().at(path) != id) throw std::runtime_error("ambiguous asset object: " + path);
    }
}

std::string Document::object_path(u32 id, char separator) const {
    std::string path;
    for (; id; id = scopes[id].parent_id) path = separator + model.scope_name(scopes[id]) + path;
    return package + path;
}

RefRec Document::qualified(Model& out, u32 id, bool external) const {
    std::vector<u32> parts, chain;
    auto append = [&](u32 ref) {
        const auto& r = model.refs[ref];
        for (u32 i = 0; i < r.parts_cnt; ++i) {
            auto p = model.parts[model.chld[r.parts_off + i]];
            if (!i && !parts.empty()) p.sep = PartSep::Dot;
            p.name = out.intern_string(model.str(p.name));
            parts.push_back(out.add_part(p));
        }
    };
    if (external) append(model.package_ref);
    for (; id; id = scopes[id].parent_id) chain.push_back(id);
    for (auto i = chain.rbegin(); i != chain.rend(); ++i) {
        if (scopes[*i].ordinal == kNoOrdinal) append(model.entries[*i].head);
        else parts.push_back(out.add_part({.sep = PartSep::Dot, .ordinal = scopes[*i].ordinal}));
    }
    const auto [off, count] = out.push_chld(parts);
    return {.scope = external ? RefScope::Abs : RefScope::RelSelf, .parts_off = off, .parts_cnt = count};
}

Instance* Document::find(std::string_view path, u32 ref) const {
    std::string to;
    return resolver.resolve(path, ref, to) ? objects[resolver.by_path().at(to)] : nullptr;
}

std::string Reference::name() const {
    return id ? origin->model.format_ref(id) : std::string{};
}

u32 Reference::at(Model& out, std::string_view path, bool in_body) const {
    if (!id || origin->model.refs[id].scope == RefScope::Abs) return id;
    if (origin->find(path, id) == target && (!in_body || origin->find(std::string(path) + "/base", id) == target)) return id;
    if (!target) throw std::runtime_error("ambiguous inherited reference: " + name());
    return out.add_ref(origin->qualified(out, target->id, false));
}

Reference Hierarchy::bind(const Instance& n, u32 ref, std::string_view key) const {
    if (!ref) return {};
    const auto& doc = n.doc;
    if (doc.model.refs[ref].scope == RefScope::Abs && !external.empty()) {
        const auto it = external.find(doc.model.format_ref(ref));
        return {&doc, ref, it == external.end() ? nullptr : it->second};
    }
    if (key.empty()) return {&doc, ref, doc.find(n.path, ref)};
    return {&doc, ref, doc.find(std::string(n.path) + '/' + std::string(key), ref)};
}

Hierarchy::Hierarchy(const Model& src, std::span<const Model* const> dependencies) {
    std::set<std::string> packages;
    std::vector<const Model*> documents{&src};
    documents.insert(documents.end(), dependencies.begin(), dependencies.end());
    for (auto* input : documents) {
        if (!input) throw std::runtime_error("null asset dependency");
        std::string error;
        if (!validate(*input, &error, {.max_depth = 256, .max_nodes = ValidateLimits::offline_max_nodes}))
            throw std::runtime_error(error);
    }
    for (auto* input : documents) {
        if (!input->usings.empty() || !input->metadata_decls.empty()) {
            auto& copy = qualified.emplace_back(*input);
            copy.materialize_metadata();
            Imports::qualify(copy, documents);
            input = &copy;
        }
        const auto& model = *input;
        auto& doc = docs.emplace_back(model);
        if (!dependencies.empty() && (doc.package.empty() || !doc.package.starts_with('/') || !packages.insert(doc.package).second))
            throw std::runtime_error("missing or duplicate asset package: " + doc.package);
        for (const auto& [path, id] : doc.resolver.by_path()) {
            const auto& tail = model.tails[model.entries[id].tail];
            if (tail.kind != TailKind::Typed || model.types[tail.a].kind != TypeKind::Named ||
                !tail.b || model.tails[tail.b].kind != TailKind::Bare || !model.body_container_of(id) ||
                model.containers[model.body_container_of(id)].kind != ContainerKind::Brace ||
                field_description(model, id, doc.scopes[id].parent_id)) continue;
            auto& n = nodes.emplace_back(doc, path, id);
            doc.objects[id] = &n;
            if (!dependencies.empty() && !external.emplace(doc.object_path(id), &n).second)
                throw std::runtime_error("ambiguous asset object: " + path);
        }
    }
    std::vector<Instance*> types;
    std::multimap<Instance*, Instance*> derived;
    for (auto& n : nodes) {
        const auto& m = n.doc.model;
        const auto& tail = m.tails[m.entries[n.id].tail];
        n.head = bind(n, m.types[tail.a].a);
        const auto cls = object_class(m, n.id);
        if (cls.declaration) n.base = n.head;
        else n.type = bind(n, cls.ref);
        n.defaults = bind(n, reference_value(m, n.id, "ClassDefaultObject"), "ClassDefaultObject");
        const auto type = n.head.name();
        const bool declared = type == "Type" || type == "/vsl/meta/Type";
        n.declaration = declared || n.base.id || n.defaults.id || type == "/Script/CoreUObject.Class" ||
            type == "/Script/CoreUObject.ScriptStruct" || type == "/Script/Engine.UserDefinedEnum" ||
            type == "/Script/Engine.UserDefinedStruct" || type == "/Script/CoreUObject.UserDefinedStruct";
        if (n.declaration && n.type.id) throw std::runtime_error("unexpected instance class on " + std::string(n.path));
        if (declared) types.push_back(&n);
        if (!n.declaration && !n.type.id && n.head.target) {
            const auto items = m.container_entries(m.body_container_of(n.id));
            if (!items.empty() && std::ranges::all_of(items, [&](u32 child) { return field(m, child); }))
                derived.emplace(n.head.target, &n);
        }
    }
    while (!types.empty()) {
        auto [it, end] = derived.equal_range(types.back());
        types.pop_back();
        for (; it != end; ++it) {
            auto* n = it->second;
            n->declaration = true;
            n->base = n->head;
            types.push_back(n);
        }
    }
    std::vector<Instance*> chain;
    auto visit = [&](Instance& start) {
        for (auto* n = &start; n && n->state != 2; n = n->base.target) {
            if (n->state) throw std::runtime_error("E0307: cyclic asset inheritance at " + std::string(n->path));
            n->state = 1;
            chain.push_back(n);
        }
        while (!chain.empty()) {
            auto& n = *chain.back();
            chain.pop_back();
            if (n.base.id && member(n.doc.model, n.id, "base"))
                throw std::runtime_error("duplicate asset base: " + std::string(n.path));
            if (auto* parent = n.base.target) {
                if (n.declaration && !n.defaults.id) n.defaults = parent->defaults;
                if (!n.declaration && !n.type.id) n.type = parent->type;
            }
            n.state = 2;
            order.push_back(&n);
        }
    };
    for (auto& n : nodes) {
        if (!n.declaration) continue;
        if (n.base.target && !n.base.target->declaration)
            throw std::runtime_error("expected asset parent type: " + std::string(n.path));
        if (n.defaults.id && !n.defaults.target && n.doc.model.refs[n.defaults.id].scope != RefScope::Abs)
            throw std::runtime_error("unresolved default object: " + std::string(n.path));
        if (n.defaults.target && (n.defaults.target->head.target != &n || n.defaults.target->declaration))
            throw std::runtime_error("wrong class for default object: " + std::string(n.path));
    }
    for (auto& n : nodes) if (n.declaration) visit(n);
    for (auto& n : nodes) {
        if (n.declaration) continue;
        const auto* target = n.head.target;
        if (n.type.id && target && target->declaration)
            throw std::runtime_error("expected asset prototype: " + std::string(n.path));
        if (n.type.id || (target && !target->declaration)) n.base = n.head;
        else {
            n.type = n.head;
            if (!target) continue;
            n.base = bind(n, reference_value(n.doc.model, n.id, "Template"), "Template");
            if (n.base.id) {
                if (n.base.target ? n.base.target->declaration : n.doc.model.refs[n.base.id].scope != RefScope::Abs)
                    throw std::runtime_error("invalid asset template: " + std::string(n.path));
            } else if (target->defaults.target == &n) {
                if (target->base.target) n.base = target->base.target->defaults;
            } else n.base = target->defaults;
        }
    }
    for (auto& n : nodes) if (!n.declaration) visit(n);
}
}

bool lower_asset_inheritance(const Model& asset, Model& lowered, std::string& error) {
    using namespace detail::asset;
    try {
        const Hierarchy graph(asset);
        const auto& src = graph.docs.front().model;
        Model m = src;
        for (const auto& n : graph.nodes) {
            const auto id = n.id;
            if (!n.declaration && !n.base.id) continue;
            std::vector<u32> body;
            if (n.declaration) lower_type(src, m, n, id, body);
            else body.push_back(binding(m, "base", ValueKind::Ref, n.base.at(m, n.path, true)));
            const auto children = src.container_entries(src.body_container_of(id));
            body.insert(body.end(), children.begin(), children.end());
            auto [off, count] = m.push_chld(body);
            auto& block = m.containers[m.body_container_of(id)];
            block.entries_off = off;
            block.entries_cnt = count;
            const auto type = n.declaration ? symbol(m, "Type") : n.type.at(m, n.path, false);
            if (!type) throw std::runtime_error("missing class for asset prototype");
            auto tail = src.tails[src.entries[id].tail];
            tail.a = m.add_type({TypeKind::Named, type});
            m.entries[id].tail = m.add_tail(tail);
        }
        if (!validate(m, &error, {.max_depth = 256, .max_nodes = ValidateLimits::offline_max_nodes})) return false;
        lowered = m.compact();
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}
}
