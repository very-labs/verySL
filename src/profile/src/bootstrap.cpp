#include "vsl/profile/profile.hpp"

#include <unordered_set>

namespace vsl::profile {

namespace {

void add_scalar(ProfileIndex& idx, const char* name) {
    TypeDef td;
    td.name = name;
    td.qname = std::string("/vsl/meta/") + name;
    td.kind = TypeKind::Scalar;
    idx.type_aliases[td.name] = td.qname;
    idx.types.emplace(td.qname, std::move(td));
}

void add_domain(ProfileIndex& idx, const char* name, std::vector<Connective> allows, bool ordered) {
    DomainDef dd;
    dd.name = name;
    dd.qname = std::string("/vsl/meta/") + name;
    dd.allows = std::move(allows);
    dd.ordered = ordered;
    idx.domain_aliases[dd.name] = dd.qname;
    idx.domains.emplace(dd.qname, std::move(dd));
}

void add_meta_type(ProfileIndex& idx, const char* name, std::vector<FieldDef> fields,
                   TypeKind kind = TypeKind::Record, bool open = false) {
    TypeDef td;
    td.name = name;
    td.qname = std::string("/vsl/meta/") + name;
    td.kind = kind;
    td.domain = "object";
    td.fields = std::move(fields);
    td.open = open;
    idx.type_aliases[td.name] = td.qname;
    idx.types.emplace(td.qname, std::move(td));
}

}  // namespace

ProfileIndex ProfileIndex::with_bootstrap() {
    ProfileIndex idx;

    // 14 built-in scalars (VSL-D049; uint8 aliases byte)
    for (const char* s : {"bool", "byte", "int8", "int16", "int32", "int64",
                          "uint8", "uint16", "uint32", "uint64",
                          "float", "double", "string", "ref"}) {
        add_scalar(idx, s);
    }
    idx.types["/vsl/meta/uint8"].kind = TypeKind::Alias;
    idx.types["/vsl/meta/uint8"].bases = {"byte"};

    // Built-in decorators
    add_meta_type(idx, "Extend", {}, TypeKind::Decorator, false);
    add_meta_type(idx, "Doc", {FieldDef{"text", "string", FieldDir::None, false, "", {}}},
                  TypeKind::Decorator, true);
    // Stable entity identity. An explicit `#[Uid{ id = "..." }]` is what lets an
    // entity survive rename/move, which path-based addressing cannot do.
    add_meta_type(idx, "Uid", {FieldDef{"id", "string", FieldDir::None, true, "", {}}},
                  TypeKind::Decorator, true);

    // 7 core bootstrap meta-types
    add_meta_type(idx, "Profile", {
        FieldDef{"name", "string", FieldDir::None, true, "", {}},
        FieldDef{"version", "string", FieldDir::None, true, "", {}},
        FieldDef{"imports", "[ref]", FieldDir::None, false, "", {}},
        FieldDef{"namespaces", "[ref]", FieldDir::None, false, "", {}},
    });
    add_meta_type(idx, "Domain", {
        FieldDef{"allows", "[Connective]", FieldDir::None, true, "", {}},
        FieldDef{"ordered", "bool", FieldDir::None, false, "false", {}},
        FieldDef{"default_type", "ref", FieldDir::None, false, "", {}},
    });
    add_meta_type(idx, "Field", {
        FieldDef{"name", "string", FieldDir::None, true, "", {}},
        FieldDef{"type", "ref", FieldDir::None, true, "", {}},
        FieldDef{"dir", "FieldDir", FieldDir::None, false, ".none", {}},
        FieldDef{"required", "bool", FieldDir::None, false, "false", {}},
        FieldDef{"default", "ref", FieldDir::None, false, "", {}},
        FieldDef{"traits", "[ref]", FieldDir::None, false, "", {}},
    });
    add_meta_type(idx, "Type", {
        FieldDef{"kind", "TypeKind", FieldDir::None, false, ".record", {}},
        FieldDef{"base", "[ref]", FieldDir::None, false, "", {}},
        FieldDef{"domain", "ref", FieldDir::None, false, "", {}},
        FieldDef{"fields", "[Field]", FieldDir::None, false, "", {}},
        FieldDef{"values", "[string]", FieldDir::None, false, "", {}},
        FieldDef{"traits", "[ref]", FieldDir::None, false, "", {}},
        FieldDef{"open", "bool", FieldDir::None, false, "false", {}},
        FieldDef{"merge", "MergePolicy", FieldDir::None, false, ".conflict", {}},
        FieldDef{"target", "[TargetKind]", FieldDir::None, false, "", {}},
    });
    add_meta_type(idx, "Trait", {
        FieldDef{"name", "string", FieldDir::None, false, "", {}},
        FieldDef{"implies", "[ref]", FieldDir::None, false, "", {}},
        FieldDef{"conflicts", "[ref]", FieldDir::None, false, "", {}},
        FieldDef{"applies_to", "[TypeKind]", FieldDir::None, false, "", {}},
    });
    add_meta_type(idx, "Overlay", {
        FieldDef{"base_field", "string", FieldDir::None, false, "base", {}},
        FieldDef{"merge", "MergePolicy", FieldDir::None, false, ".deep", {}},
        FieldDef{"preserve_delta", "bool", FieldDir::None, false, "true", {}},
    });
    add_meta_type(idx, "Rule", {
        FieldDef{"id", "string", FieldDir::None, false, "", {}},
        FieldDef{"stage", "RuleStage", FieldDir::None, true, "", {}},
        FieldDef{"match", "string", FieldDir::None, true, "", {}},
        FieldDef{"guard", "string", FieldDir::None, false, "", {}},
        FieldDef{"emit", "[ref]", FieldDir::None, false, "", {}},
        FieldDef{"diagnostic", "string", FieldDir::None, false, "", {}},
    });
    add_meta_type(idx, "Binding", {
        FieldDef{"op", "string", FieldDir::None, true, "", {}},
        FieldDef{"target", "string", FieldDir::None, true, "", {}},
        FieldDef{"lower_to", "string", FieldDir::None, true, "", {}},
    });

    // 5 predefined domains
    add_domain(idx, "object", {Connective::Typed, Connective::Bind, Connective::Bare}, false);
    add_domain(idx, "call", {Connective::Bind, Connective::In, Connective::Out, Connective::InOut, Connective::Bare}, false);
    add_domain(idx, "flow", {Connective::Typed, Connective::Bind, Connective::In, Connective::Out, Connective::InOut, Connective::Body, Connective::Bare}, true);
    add_domain(idx, "attribute", {Connective::Typed, Connective::Bind}, false);
    add_domain(idx, "schema", {Connective::Typed, Connective::Bind, Connective::Bare}, false);

    return idx;
}

const TypeDef* ProfileIndex::find_type(std::string_view name) const {
    std::string key(name);
    if (auto it = types.find(key); it != types.end()) return &it->second;
    if (auto ait = type_aliases.find(key); ait != type_aliases.end()) {
        if (auto it = types.find(ait->second); it != types.end()) return &it->second;
    }
    return nullptr;
}

const DomainDef* ProfileIndex::find_domain(std::string_view name) const {
    std::string key(name);
    if (auto it = domains.find(key); it != domains.end()) return &it->second;
    if (auto ait = domain_aliases.find(key); ait != domain_aliases.end()) {
        if (auto it = domains.find(ait->second); it != domains.end()) return &it->second;
    }
    return nullptr;
}

const TraitDef* ProfileIndex::find_trait(std::string_view name) const {
    std::string key(name);
    if (auto it = traits.find(key); it != traits.end()) return &it->second;
    if (auto ait = trait_aliases.find(key); ait != trait_aliases.end()) {
        if (auto it = traits.find(ait->second); it != traits.end()) return &it->second;
    }
    return nullptr;
}

const OverlayDef* ProfileIndex::find_overlay(std::string_view name) const {
    std::string key(name);
    if (auto it = overlays.find(key); it != overlays.end()) return &it->second;
    if (auto ait = overlay_aliases.find(key); ait != overlay_aliases.end()) {
        if (auto it = overlays.find(ait->second); it != overlays.end()) return &it->second;
    }
    return nullptr;
}

const RuleDef* ProfileIndex::find_rule(std::string_view name) const {
    std::string key(name);
    if (auto it = rules.find(key); it != rules.end()) return &it->second;
    if (auto ait = rule_aliases.find(key); ait != rule_aliases.end()) {
        if (auto it = rules.find(ait->second); it != rules.end()) return &it->second;
    }
    return nullptr;
}

const BindingDef* ProfileIndex::find_binding(std::string_view target, std::string_view op) const {
    for (const auto& [_, b] : bindings) {
        if (b.target == target && b.op == op) return &b;
    }
    return nullptr;
}

bool ProfileIndex::is_scalar(std::string_view name) const {
    std::unordered_set<std::string_view> seen;
    std::string_view cur = name;
    while (true) {
        const auto* t = find_type(cur);
        if (!t) return false;
        if (t->kind == TypeKind::Scalar) return true;
        if (t->kind == TypeKind::Alias && !t->bases.empty()) {
            if (!seen.insert(t->qname).second) return false;
            cur = t->bases[0];
            continue;
        }
        return false;
    }
}

bool ProfileIndex::is_integer_scalar(std::string_view name) const {
    std::unordered_set<std::string_view> seen;
    std::string_view cur = name;
    while (true) {
        const auto* t = find_type(cur);
        if (!t) return false;
        if (t->kind == TypeKind::Alias && !t->bases.empty()) {
            if (!seen.insert(t->qname).second) return false;
            cur = t->bases[0];
            continue;
        }
        std::string_view n = t->name;
        return n == "byte" || n == "int8" || n == "int16" || n == "int32" || n == "int64" ||
               n == "uint8" || n == "uint16" || n == "uint32" || n == "uint64";
    }
}

const std::vector<FieldDef>& ProfileIndex::resolve_fields(std::string_view type_name) const {
    const std::string key(type_name);
    {
        std::lock_guard<std::mutex> lk(resolve_cache_->mu);
        auto it = resolve_cache_->map.find(key);
        if (it != resolve_cache_->map.end()) return it->second;
    }

    // Flatten the base chain, first definition of a field name wins.
    std::vector<FieldDef> out;
    std::unordered_map<std::string, size_t> pos;
    std::unordered_set<std::string> visited;

    auto dfs = [&](auto&& self, std::string_view tn) -> void {
        const auto* td = find_type(tn);
        if (!td || !visited.insert(td->qname).second) return;
        for (const auto& b : td->bases) {
            self(self, b);
        }
        for (const auto& f : td->fields) {
            auto it = pos.find(f.name);
            if (it != pos.end()) {
                out[it->second] = f;
            } else {
                pos.emplace(f.name, out.size());
                out.push_back(f);
            }
        }
    };
    dfs(dfs, type_name);

    std::lock_guard<std::mutex> lk(resolve_cache_->mu);
    auto [it, _] = resolve_cache_->map.emplace(key, std::move(out));
    return it->second;
}

}  // namespace vsl::profile
