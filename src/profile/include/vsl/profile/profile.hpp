#pragma once

#include "vsl/model/arena.hpp"

#include <optional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::profile {

enum class TypeKind : u8 {
    Scalar = 0,
    Record = 1,
    Enum = 2,
    Node = 3,
    Decorator = 4,
    Alias = 5,
};

enum class FieldDir : u8 {
    None = 0,
    In = 1,
    Out = 2,
    InOut = 3,
};

enum class MergePolicy : u8 {
    Conflict = 0,
    Shallow = 1,
    Deep = 2,
    Replace = 3,
};

enum class TargetKind : u8 {
    Entry = 0,
    Member = 1,
    Type = 2,
    Frame = 3,
    Param = 4,
};

enum class RuleStage : u8 {
    Check = 0,
    R1 = 1,
    R2 = 2,
    R3 = 3,
    R4 = 4,
};

enum class Connective : u8 {
    Typed = 0,
    Bind = 1,
    In = 2,
    Out = 3,
    InOut = 4,
    Body = 5,
    Bare = 6,
};

struct FieldDef {
    std::string name;
    std::string type;
    FieldDir dir = FieldDir::None;
    bool required = false;
    std::string default_repr;
    std::vector<std::string> traits;
};

struct TypeDef {
    std::string name;         // short name within package
    std::string qname;        // qualified path, e.g. "/vsl/meta/int32" or "Widget"
    TypeKind kind = TypeKind::Record;
    std::vector<std::string> bases;
    std::string domain;
    std::vector<FieldDef> fields;
    std::vector<std::string> enum_values;
    std::vector<std::string> traits;
    bool open = false;
    MergePolicy merge = MergePolicy::Conflict;
    std::vector<TargetKind> targets;
};

struct DomainDef {
    std::string name;
    std::string qname;
    std::vector<Connective> allows;
    bool ordered = false;
    std::string default_type;
};

struct TraitDef {
    std::string name;
    std::string qname;
    std::vector<std::string> implies;
    std::vector<std::string> conflicts;
    std::vector<TypeKind> applies_to;
};

struct OverlayDef {
    std::string name;
    std::string qname;
    std::string base_field = "base";
    MergePolicy merge = MergePolicy::Deep;
    bool preserve_delta = true;
};

struct EmitAction {
    std::string kind;      // derive_port | derive_fields_from | emit_node | emit_edge
                           // | rewire_in | rewire_out | replace_self | diagnostic
    std::string name;      // port or derived node name (supports ${.name}, ${.item.name}, ${.Field})
    std::string type;      // port or derived node type
    FieldDir dir = FieldDir::Out;
    std::string source;    // field name for derive_fields_from
    std::string from;      // derived node name or "." (current host)
    std::string to;        // derived node name or "." (current host)
    std::string edge_kind; // in | out | inout
    std::string each;      // optional iteration source: "fields" | "incoming" | "outgoing"
    std::string filter;    // optional filter: "dir==out" | "type==float"
    std::string message;   // optional diagnostic message
};

struct RuleDef {
    std::string name;
    std::string qname;
    std::string id;
    RuleStage stage = RuleStage::Check;
    std::string match;     // "TypeName" | "trait:TraitName" | "@DecoratorName"
    std::string guard;
    std::vector<EmitAction> emits;
    std::string diagnostic;
};

/// Declarative `.vsl` backend operator binding (L2 pure data; host consumes it).
struct BindingDef {
    std::string name;
    std::string qname;
    std::string op;        // source node type / op name
    std::string target;    // backend target name, e.g. "wasm", "blueprint", "cpp"
    std::string lower_to;  // target instruction / symbol, e.g. "wasm.i32.add"
    std::unordered_map<std::string, std::string> params_map;
};

struct ProfileDiag {
    std::string code;
    std::string message;
};

struct LoadOptions {
    /// When true, loading `/vsl/meta` may overwrite built-in bootstrap entries (for self-hosting test).
    bool allow_bootstrap_redefine = false;
};

/// L2 Profile Index: pure data lookup table loaded from bootstrap + L0 Models.
class ProfileIndex {
public:
    /// Create an index pre-populated with `/vsl/meta` (14 scalars, 7 meta-types, 5 domains).
    static ProfileIndex with_bootstrap();

    /// Load all Type / Domain / Trait / Overlay / Rule definitions from an L0 Model.
    /// Returns true if no errors occurred.
    bool load_model(const Model& m, std::vector<ProfileDiag>& diags,
                    const LoadOptions& opts = {});

    /// Validate all Type inheritance chains for cycles (E0307).
    bool validate(std::vector<ProfileDiag>& diags) const;

    const TypeDef* find_type(std::string_view name) const;
    const DomainDef* find_domain(std::string_view name) const;
    const TraitDef* find_trait(std::string_view name) const;
    const OverlayDef* find_overlay(std::string_view name) const;
    const RuleDef* find_rule(std::string_view name) const;
    const BindingDef* find_binding(std::string_view target, std::string_view op) const;

    bool is_scalar(std::string_view name) const;
    bool is_integer_scalar(std::string_view name) const;

    /// Flatten inherited fields along `base` chain (base fields first, derived overrides).
    /// Flattened field list of `type_name`, bases first.
    ///
    /// Memoized: the result depends only on the type table, which changes only
    /// through `load_model`. The returned reference stays valid until the next
    /// `load_model` on this ProfileIndex, so callers must not hold it across a
    /// profile load.
    const std::vector<FieldDef>& resolve_fields(std::string_view type_name) const;

    u64 generation() const { return generation_; }

    std::unordered_map<std::string, TypeDef> types;
    std::unordered_map<std::string, DomainDef> domains;
    std::unordered_map<std::string, TraitDef> traits;
    std::unordered_map<std::string, OverlayDef> overlays;
    std::unordered_map<std::string, RuleDef> rules;
    std::unordered_map<std::string, BindingDef> bindings;

    // Short-name lookup aliases (e.g. "int32" -> "/vsl/meta/int32")
    std::unordered_map<std::string, std::string> type_aliases;
    std::unordered_map<std::string, std::string> domain_aliases;
    std::unordered_map<std::string, std::string> trait_aliases;
    std::unordered_map<std::string, std::string> overlay_aliases;
    std::unordered_map<std::string, std::string> rule_aliases;
    std::unordered_map<std::string, std::string> binding_aliases;

    // A copy may hold a different type table than the source, so it must not
    // share the memo; each copy starts with an empty one.
    ProfileIndex() = default;
    ProfileIndex(const ProfileIndex& o)
        : types(o.types),
          domains(o.domains),
          traits(o.traits),
          overlays(o.overlays),
          rules(o.rules),
          bindings(o.bindings),
          type_aliases(o.type_aliases),
          domain_aliases(o.domain_aliases),
          trait_aliases(o.trait_aliases),
          overlay_aliases(o.overlay_aliases),
          rule_aliases(o.rule_aliases),
          binding_aliases(o.binding_aliases),
          generation_(o.generation_),
          resolve_cache_(std::make_shared<ResolveCache>()) {}
    ProfileIndex& operator=(const ProfileIndex& o) {
        if (this == &o) return *this;
        types = o.types;
        domains = o.domains;
        traits = o.traits;
        overlays = o.overlays;
        rules = o.rules;
        bindings = o.bindings;
        type_aliases = o.type_aliases;
        domain_aliases = o.domain_aliases;
        trait_aliases = o.trait_aliases;
        overlay_aliases = o.overlay_aliases;
        rule_aliases = o.rule_aliases;
        binding_aliases = o.binding_aliases;
        generation_ = o.generation_;
        resolve_cache_ = std::make_shared<ResolveCache>();
        return *this;
    }
    ProfileIndex(ProfileIndex&&) noexcept = default;
    ProfileIndex& operator=(ProfileIndex&&) noexcept = default;

private:
    struct ResolveCache {
        std::mutex mu;
        std::unordered_map<std::string, std::vector<FieldDef>> map;
    };

    u64 generation_ = 1;
    mutable std::shared_ptr<ResolveCache> resolve_cache_ = std::make_shared<ResolveCache>();
};

}  // namespace vsl::profile
