#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/profile/profile.hpp"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsl::sema {

struct SemaDiag {
    std::string code;
    std::string path;
    std::string message;
};

enum class EvalKind : u8 {
    None = 0,
    Int = 1,
    Float = 2,
    Bool = 3,
    String = 4,
    Ref = 5,
};

struct EvalValue {
    EvalKind kind = EvalKind::None;
    i64 int_val = 0;
    double float_val = 0.0;
    bool bool_val = false;
    std::string str_val;

    static EvalValue from_int(i64 v) {
        EvalValue e; e.kind = EvalKind::Int; e.int_val = v; return e;
    }
    static EvalValue from_float(double v) {
        EvalValue e; e.kind = EvalKind::Float; e.float_val = v; return e;
    }
    static EvalValue from_bool(bool v) {
        EvalValue e; e.kind = EvalKind::Bool; e.bool_val = v; return e;
    }
    static EvalValue from_string(std::string v) {
        EvalValue e; e.kind = EvalKind::String; e.str_val = std::move(v); return e;
    }

    std::string to_string() const;
};

/// External variables injected for `${/env/...}` or `${/config/...}` evaluation.
struct EvalContext {
    std::unordered_map<std::string, EvalValue> vars;
};

enum class EdgeKind : u8 {
    DataIn = 0,    // A <- B
    FlowOut = 1,   // A -> B
    InOut = 2,     // A <-> B
    Decorate = 3,  // #[!theme] A
};

struct GraphNode {
    u32 id = 0;                 // 1-based node id
    u32 entry_id = 0;           // L0 Model EntryId
    u32 parent_node = 0;        // 0 = document root child
    std::string name;           // short name or "#k"
    std::string canonical_path; // e.g. "/demo/scope/A/B/C/Health"
    std::string type_name;      // declared type if any
};

struct GraphEdge {
    u32 from_node = 0;
    u32 to_node = 0;            // 0 if external/workspace target
    std::string to_path;        // resolved canonical path or raw ref text
    EdgeKind kind = EdgeKind::DataIn;
};

class Graph {
public:
    std::vector<GraphNode> nodes; // index 0 = sentinel
    std::vector<GraphEdge> edges;
    /// Node index keyed by the PACKAGE-LOCAL path, i.e. the canonical path with
    /// `package` stripped. Every node in a graph shares one package prefix, so
    /// storing it once here instead of repeating it in every key keeps the
    /// per-node strings short; measured ~40% of L3 time is prefix cost
    /// (docs/19 14.7d). Callers still pass and receive FULL canonical paths.
    std::unordered_map<std::string, u32> path_to_node;
    std::vector<u32> entry_to_node;  // indexed by L0 EntryId; 0 = absent
    /// Package prefix shared by every node's canonical_path; empty when the
    /// document declares no package.
    std::string package;

    Graph() { nodes.emplace_back(); }

    /// Package-local key for a canonical path, or nullopt when the path does
    /// not belong to this graph's package.
    std::optional<std::string_view> local_key(std::string_view canonical_path) const;

    /// Resolve a FULL canonical path to a node id.
    bool lookup(std::string_view canonical_path, u32& out) const;

    const GraphNode* find_node(std::string_view canonical_path) const;
    std::vector<const GraphEdge*> outgoing(u32 node_id) const;
    std::vector<const GraphEdge*> incoming(u32 node_id) const;

    /// Detect directed cycles among resolved internal edges. Returns paths in cycles.
    std::vector<std::string> detect_cycles() const;
};

struct WorkspaceSnapshot {
    struct Doc {
        std::string doc_id;
        std::string package;
        std::vector<std::string> using_pkgs;
        u64 model_hash = 0;
        u64 export_hash = 0;
        std::shared_ptr<const Model> metadata;
    };
    struct Symbol {
        std::string doc_id;
        std::string package;
        std::string canonical_path;
        std::string type_name;
        EvalValue value;
    };
    std::vector<Doc> docs;
    std::vector<Symbol> symbols;
};

/// Multi-file package symbol table with incremental dependency tracking & export-signature early-cutoff.
class Workspace {
public:
    struct ExportedSymbol {
        std::string doc_id;
        std::string package;
        std::string canonical_path;
        std::string type_name;
        EvalValue value;
    };

    struct DocUpdateResult {
        bool model_changed = true;   // false => identical L0 Merkle hash (comment/whitespace-only edit)
        bool export_changed = true;  // false => public export signature unchanged (early-cutoff!)
        std::vector<std::string> changed_entries;         // added/modified/removed top-level entry paths
        std::vector<std::string> invalidated_dependents;  // transitive dependent doc_ids (empty on early-cutoff)
    };

    /// Incrementally update a document in the Workspace, computing Merkle & export hashes
    /// and returning the minimal set of invalidated transitive dependent doc_ids.
    DocUpdateResult update_document(const std::string& doc_id, const Model& m);

    /// Same as update_document, but with a precomputed document hash and per-root
    /// Merkle hashes aligned with m.root_entries (avoids a full re-hash).
    DocUpdateResult update_document_hashed(const std::string& doc_id, const Model& m,
                                           u64 model_hash,
                                           const std::vector<u64>& root_hashes);

    /// Backward-compatible wrapper around `update_document`.
    void add_document(const std::string& doc_id, const Model& m) { (void)update_document(doc_id, m); }

    /// Remove a document and return the transitive dependent doc_ids that should be invalidated.
    std::vector<std::string> remove_document(const std::string& doc_id);

    const ExportedSymbol* find(std::string_view canonical_path) const;
    const Model* find_metadata(std::string_view absolute_path) const;
    std::string metadata_document(std::string_view absolute_path) const;
    const ExportedSymbol* find_via_usings(const std::vector<std::string>& using_pkgs,
                                          std::string_view short_name) const;

    /// Project-wide symbol name index queries (O(1) exact short-name lookup & substring search).
    std::vector<const ExportedSymbol*> find_by_name(std::string_view short_name) const;
    std::vector<const ExportedSymbol*> search_symbols(std::string_view query,
                                                      size_t limit = 64) const;

    /// Direct and transitive reverse dependents (docs importing this doc's package via `using`).
    std::vector<std::string> direct_dependents(std::string_view doc_id) const;
    std::vector<std::string> transitive_dependents(std::string_view doc_id) const;

    /// All distinct package paths currently registered across workspace documents.
    std::vector<std::string> known_packages() const;

    /// Export a serializable snapshot of closed-document symbols/dependency metadata.
    WorkspaceSnapshot snapshot() const;
    /// Restore a snapshot without re-reading/parsing files. Root shards are represented
    /// by one synthetic shard per document so updates/removals still replace them.
    void restore(const WorkspaceSnapshot& snapshot);

    u64 document_model_hash(std::string_view doc_id) const;
    u64 document_export_hash(std::string_view doc_id) const;
    u64 generation() const { return generation_; }

private:
    struct RootExport {
        std::string path;
        u64 root_hash = 0;
        std::vector<std::string> symbol_keys;
        std::vector<std::string> export_rows;
        u64 row_sum1 = 0;
        u64 row_xor1 = 0;
        u64 row_sum2 = 0;
        u64 row_xor2 = 0;
    };

    struct DocRecord {
        std::string doc_id;
        std::string package;
        std::vector<std::string> using_pkgs;
        // Aligned with root_entries; unchanged shards are reused by index.
        std::vector<RootExport> root_exports;
        std::shared_ptr<const Model> metadata;
        std::unordered_map<std::string, size_t> metadata_counts;
        u64 model_hash = 0;
        u64 export_hash = 0;
    };

    std::vector<std::string> collect_transitive_dependents_for_pkgs(
        const std::vector<std::string>& pkgs,
        std::string_view exclude_doc) const;

    void index_symbol_name(const std::string& canonical_path);
    void unindex_symbol_name(const std::string& canonical_path);
    const DocRecord* metadata_owner(std::string_view absolute_path) const;

    std::unordered_map<std::string, ExportedSymbol> symbols_;
    std::unordered_map<std::string, std::unordered_set<std::string>> name_index_;  // short_name -> canonical_paths
    std::unordered_map<std::string, DocRecord> docs_;
    std::unordered_map<std::string, std::unordered_set<std::string>> pkg_to_docs_;
    std::unordered_map<std::string, std::unordered_set<std::string>> pkg_importers_;
    u64 generation_ = 1;
};

struct SemaResult {
    std::vector<SemaDiag> diags;
    Graph graph;
    /// Map from canonical entry path -> evaluated value (for `${ref}`, `"${ref}"`, or coerced int).
    std::unordered_map<std::string, EvalValue> evaluated;
    /// Resolved paths; a `#[!ref]` site uses the internal key canonical_path + "@!" + ref.
    std::unordered_map<std::string, std::string> resolved_targets;
    /// Overlay materialized fields: canonical_path -> (field_name -> string value repr).
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> materialized_fields;
    /// Merged decorator bags: canonical_path + "@" + TypeName -> (field_name -> string value repr).
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> merged_decorators;

    bool has_errors() const { return !diags.empty(); }
};

/// Pluggable L3 validation rule interface (Host extends validation strategy, never syntax truth).
struct ValidationContext {
    const Model& model;
    const profile::ProfileIndex& profile;
    const Workspace* workspace = nullptr;
    SemaResult& result;
};

class IValidationRule {
public:
    virtual ~IValidationRule() = default;
    virtual std::string id() const = 0;
    virtual int priority() const { return 100; }
    virtual void validate(ValidationContext& ctx) const = 0;
};

class ValidationRegistry {
public:
    void register_rule(std::shared_ptr<IValidationRule> rule);
    bool unregister_rule(std::string_view id);
    u64 generation() const { return generation_; }
    const std::vector<std::shared_ptr<IValidationRule>>& rules() const { return rules_; }

private:
    std::vector<std::shared_ptr<IValidationRule>> rules_;
    u64 generation_ = 1;
};

/// Entry-level incremental Sema cache (keyed per top-level root Entry by Merkle hash +
/// reverse dependency closure). Guarantees semantic equivalence with fresh `analyze()`.
struct SemaEntryCache {
    struct CachedEdge {
        std::string from_path;
        std::string to_path;
        EdgeKind kind = EdgeKind::DataIn;
        bool target_is_local = false;
    };
    struct RootShard {
        std::string root_path;
        u64 root_hash = 0;
        std::vector<SemaDiag> diags;
        std::vector<std::pair<std::string, EvalValue>> evaluated;
        std::vector<std::pair<std::string, std::string>> resolved_targets;
        std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>> materialized_fields;
        std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>> merged_decorators;
        std::vector<CachedEdge> edges;
        std::unordered_set<std::string> dep_root_paths;
        bool has_unresolved_ref = false;
        bool has_workspace_ref = false;
    };

    u64 profile_gen = 0;
    u64 workspace_gen = 0;
    u64 eval_ctx_hash = 0;
    u64 metadata_hash = 0;
    std::string package_path;
    std::vector<std::string> using_pkgs;
    std::unordered_map<std::string, RootShard> shards;

    // Diagnostics / telemetry counters
    u64 last_cached_roots = 0;
    u64 last_recomputed_roots = 0;
    u64 total_cached_roots = 0;
    u64 total_recomputed_roots = 0;

    void clear() {
        shards.clear();
        profile_gen = 0;
        workspace_gen = 0;
        eval_ctx_hash = 0;
        metadata_hash = 0;
        package_path.clear();
        using_pkgs.clear();
    }
};

/// Run L3 Resolve & Graph:
///   Pass 1: Scope & Unified Addressing (+ cross-file Workspace `using`)
///   Pass 2: Domain / Decorator merge & target / Record fields / [T][N] / Scalar & Coercion / Overlay
///   Pass 3: `${ref}` & `"${ref}"` Eval
///   Pass 4: Neutral Graph Build, Cycle Check & Pluggable IValidationRule passes
/// When `entry_cache` is provided, unchanged top-level root subtrees whose transitive dependencies
/// are also unchanged are replayed directly from cache while preserving exact equivalence with
/// a fresh full `analyze()`.
SemaResult analyze(const Model& m,
                   const profile::ProfileIndex& prof,
                   const EvalContext& ctx = {},
                   const Workspace* workspace = nullptr,
                   const ValidationRegistry* validators = nullptr,
                   SemaEntryCache* entry_cache = nullptr,
                   const std::vector<u64>* precomputed_root_hashes = nullptr);

}  // namespace vsl::sema
