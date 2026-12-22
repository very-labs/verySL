#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/sema/sema.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsl::rules {

enum class Stage : u8 {
    R1_Normalize = 1,
    R2_Preview = 2,
    R3_Expand = 3,
    R4_Lower = 4,
};

/// First-class derivation trace: every synthesized node, edge, or preview port
/// must point back to its originating rule and source node.
struct Provenance {
    std::string rule_id;
    Stage stage = Stage::R1_Normalize;
    std::string origin_path;
    u32 origin_entry_id = 0;
    std::vector<std::string> chain;  // upstream rule ids if derived from a derived node
};

/// Dynamic surface item computed in R2 Preview (for LSP completion & validation).
struct DerivedPort {
    std::string name;
    std::string type;
    profile::FieldDir dir = profile::FieldDir::In;
    Provenance provenance;
    u32 emit_index = 0;
    std::string source_item;
};

struct RuleDiag {
    std::string code;
    std::string rule_id;
    std::string origin_path;
    std::string message;
};

/// Mutable execution context flowing through R1 -> R2 -> R3 -> R4.
struct RuleContext {
    const Model& model;
    const profile::ProfileIndex& profile;
    const sema::SemaResult& sema;

    sema::Graph graph;                                               // starts as copy of sema.graph
    std::unordered_map<u32, std::vector<DerivedPort>> preview_ports; // node_id -> dynamic ports
    std::unordered_map<u32, Provenance> node_provenance;             // derived node_id -> provenance
    std::unordered_map<size_t, Provenance> edge_provenance;          // derived edge idx -> provenance
    std::unordered_set<u32> replaced_nodes;                          // high-level nodes replaced by subgraph
    std::vector<RuleDiag> diags;

    bool has_errors() const {
        for (const auto& d : diags) {
            if (!d.code.empty() && d.code[0] == 'E') return true;
        }
        return false;
    }

    bool is_replaced(u32 node_id) const { return replaced_nodes.count(node_id) > 0; }

    /// Synthesize a derived GraphNode with mandatory provenance.
    u32 emit_derived_node(u32 origin_node_id,
                          const std::string& rule_id,
                          Stage stage,
                          const std::string& name,
                          const std::string& type_name);

    /// Synthesize a derived GraphEdge with mandatory provenance.
    size_t emit_derived_edge(u32 origin_node_id,
                             const std::string& rule_id,
                             Stage stage,
                             u32 from_node,
                             u32 to_node,
                             sema::EdgeKind kind);

    /// Attach an R2 Preview dynamic port to an existing node with mandatory provenance.
    void emit_preview_port(u32 target_node_id,
                           const std::string& rule_id,
                           const std::string& port_name,
                           const std::string& port_type,
                           profile::FieldDir dir);

    /// Rewire all incoming edges targeting `old_node` to `new_target` (preserving edge provenance).
    size_t rewire_incoming(u32 old_node, u32 new_target);

    /// Rewire all outgoing edges originating from `old_node` to `new_source`.
    size_t rewire_outgoing(u32 old_node, u32 new_source);

    /// Mark a high-level node as replaced (kept in graph for provenance, skipped by Lower/Host).
    void mark_replaced(u32 node_id) { replaced_nodes.insert(node_id); }

    Provenance make_provenance(u32 origin_node_id, const std::string& rule_id, Stage stage) const;

    /// Edges leaving / entering `node_id`, using the adjacency index.
    ///
    /// `Graph::outgoing` / `Graph::incoming` scan the whole edge list, so
    /// calling them once per node is O(nodes x edges): measured on
    /// `export_lowered_model` at 0.066 -> 0.190 -> 1.900 us per node for
    /// 100 / 1000 / 10000 chains. These return the same edges in O(degree).
    std::vector<const sema::GraphEdge*> outgoing_edges(u32 node_id) const;
    std::vector<const sema::GraphEdge*> incoming_edges(u32 node_id) const;

    /// Rebuild the edge adjacency index after mutating `graph.edges` directly.
    ///
    /// `emit_derived_edge` and the rewire helpers maintain the index themselves,
    /// so this is only needed when a rule pass edits edges by hand. Forgetting it
    /// leaves the index stale and silently skips rewires.
    void rebuild_edge_index() const;

    /// Edge adjacency, built lazily on the first rewire.
    ///
    /// `rewire_incoming` / `rewire_outgoing` previously scanned every edge, which
    /// made R3 expansion O(nodes x edges): measured at ~61x time for 10x input.
    /// With the index each rewire costs O(degree) instead.
    mutable std::vector<std::vector<u32>> in_edges_;   // node -> edge indices
    mutable std::vector<std::vector<u32>> out_edges_;  // node -> edge indices
    mutable bool edge_index_built_ = false;

private:
    void ensure_edge_index() const;
    void grow_edge_index(u32 node_count) const;
};

/// Pluggable rule strategy interface (Host extends strategy, never truth).
class IRulePass {
public:
    virtual ~IRulePass() = default;
    virtual std::string id() const = 0;
    virtual Stage stage() const = 0;
    virtual int priority() const { return 100; }  // lower runs first; ties broken by id()
    virtual void run(RuleContext& ctx) const = 0;
};

struct CompiledRuleSet;

/// Deterministic registry with priority ordering, hot-unload, fixpoint R3 expansion with cycle guard.
class RuleRegistry {
public:
    void register_pass(std::shared_ptr<IRulePass> pass);
    bool unregister_pass(std::string_view id);
    u64 generation() const { return generation_; }

    /// Execute registered passes + declarative Profile rules from R1 up to `max_stage`.
    /// R3_Expand iterates to a fixpoint and rejects expansion cycles with E0402.
    RuleContext run(const Model& m,
                    const profile::ProfileIndex& prof,
                    const sema::SemaResult& sema,
                    Stage max_stage = Stage::R4_Lower,
                    u32 max_expand_rounds = 16) const;

    /// Same as `run()`, reusing a precompiled `CompiledRuleSet` across multiple documents.
    RuleContext run_with_compiled(const Model& m,
                                  const profile::ProfileIndex& prof,
                                  const sema::SemaResult& sema,
                                  const CompiledRuleSet& precompiled,
                                  Stage max_stage = Stage::R4_Lower,
                                  u32 max_expand_rounds = 16) const;

private:
    std::vector<std::shared_ptr<IRulePass>> passes_;
    u64 generation_ = 1;
};

/// Project the lowered Graph + Provenance back into a standard L0 Model
/// (can be printed as canonical `.vsl`, packed to `.vslb`, or diffed via `diff_models`).
Model export_lowered_model(const RuleContext& ctx, bool provenance = true);

}  // namespace vsl::rules
