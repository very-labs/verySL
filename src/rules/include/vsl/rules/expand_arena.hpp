#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/sema/sema.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::rules {

class CommandStreamWriter;

using PoolNodeId = u32;
using PoolStrId = u32;
inline constexpr u32 kPoolInvalidId = 0xFFFFFFFFu;

/// Bounded scoped bump allocator (64 KB default slabs, mobile-safe, zero 2 GB VA reservation).
/// Existing allocations never invalidate on growth; Reset() is O(1) and retains the primary slab.
class ExpandBumpArena {
public:
    static constexpr size_t kDefaultChunkBytes = 64u * 1024u;

    explicit ExpandBumpArena(size_t chunk_bytes = kDefaultChunkBytes)
        : chunk_bytes_(std::max<size_t>(4096u, chunk_bytes)) {}

    ExpandBumpArena(const ExpandBumpArena&) = delete;
    ExpandBumpArena& operator=(const ExpandBumpArena&) = delete;
    ExpandBumpArena(ExpandBumpArena&&) noexcept = default;
    ExpandBumpArena& operator=(ExpandBumpArena&&) noexcept = default;

    void* alloc_bytes(size_t size, size_t align = 8u);

    template <typename T>
    T* alloc_array(size_t count) {
        if (count == 0u) return nullptr;
        if (count > SIZE_MAX / sizeof(T)) return nullptr;
        return static_cast<T*>(alloc_bytes(sizeof(T) * count, alignof(T)));
    }

    /// Copy UTF-8 string into arena as NUL-terminated bytes; view stays valid until Reset().
    std::string_view copy_string(std::string_view s);

    /// O(1) rewind retaining primary slab (zero malloc on subsequent passes).
    void reset(bool release_extra_slabs = false) noexcept;

    size_t used_bytes() const noexcept { return total_used_bytes_; }
    size_t slab_count() const noexcept { return chunks_.size(); }

private:
    struct Chunk {
        std::unique_ptr<u8[]> data;
        size_t capacity = 0u;
        size_t used = 0u;
    };

    size_t chunk_bytes_ = kDefaultChunkBytes;
    std::vector<Chunk> chunks_;
    size_t active_chunk_ = 0u;
    size_t total_used_bytes_ = 0u;
};

/// Compact 32-bit pool-handle intermediate graph backed by ExpandBumpArena,
/// with Destination-Passing emission directly into an L0 vsl::Model.
class ExpandGraphPool {
public:
    struct Node {
        PoolStrId name = kPoolInvalidId;
        PoolStrId type_name = kPoolInvalidId;
        PoolStrId origin_path = kPoolInvalidId;
        PoolStrId rule_id = kPoolInvalidId;
        u8 replaced = 0u;
        u8 pad[3] = {0, 0, 0};
    };

    struct Edge {
        PoolNodeId from = kPoolInvalidId;
        PoolNodeId to = kPoolInvalidId;
        sema::EdgeKind kind = sema::EdgeKind::FlowOut;
    };

    explicit ExpandGraphPool(size_t chunk_bytes = ExpandBumpArena::kDefaultChunkBytes)
        : arena_(chunk_bytes) {}

    void reset(bool release_extra_slabs = false);

    PoolStrId intern(std::string_view s);
    std::string_view str(PoolStrId id) const noexcept;

    PoolNodeId add_node(std::string_view name,
                        std::string_view type_name,
                        std::string_view origin_path = {},
                        std::string_view rule_id = {});
    PoolNodeId find_node(std::string_view name) const noexcept;
    void mark_replaced(PoolNodeId id) noexcept;
    void add_edge(PoolNodeId from, PoolNodeId to, sema::EdgeKind kind);

    size_t node_count() const noexcept { return nodes_.size(); }
    size_t edge_count() const noexcept { return edges_.size(); }
    const Node& node_at(PoolNodeId id) const noexcept { return nodes_[id]; }
    const std::vector<Edge>& edges() const noexcept { return edges_; }
    const ExpandBumpArena& arena() const noexcept { return arena_; }

    /// Destination-Passing emission: write active (non-replaced) nodes and edges directly
    /// into `out` as a canonical L0 Model (package `/lowered` if `out.package_ref` is unset).
    void emit_to_model(Model& out, std::string_view package_path = "/lowered") const;

    /// Destination-Passing emission: write active (non-replaced) nodes and edges directly
    /// into a compact sequential variable-length inline command stream (zero intermediate Model).
    void emit_to_command_stream(CommandStreamWriter& out) const;

private:
    struct StrEntry {
        std::string_view view;
        u32 hash = 0u;
    };

    static u32 fnv1a_32(std::string_view s) noexcept;
    void rebuild_str_index(size_t new_cap);
    void rebuild_node_index(size_t new_cap);

    ExpandBumpArena arena_;
    std::vector<StrEntry> strings_;
    std::vector<u32> str_buckets_;  // stores index + 1 (0 = empty)
    std::vector<Node> nodes_;
    std::vector<u32> node_buckets_;  // keyed by node.name PoolStrId; stores node_id + 1
    std::vector<Edge> edges_;
};

// ---------------------------------------------------------------------------
// Precompiled declarative Profile rule bytecode (zero per-node template scanning)
// ---------------------------------------------------------------------------

enum class TplPartKind : u8 {
    Literal = 0,
    HostName = 1,
    HostType = 2,
    HostPath = 3,
    ItemName = 4,
    ItemType = 5,
    ItemDir = 6,
    HostField = 7,
};

struct CompiledTplPart {
    TplPartKind kind = TplPartKind::Literal;
    std::string text;  // literal bytes or HostField name
};

struct CompiledTemplate {
    std::vector<CompiledTplPart> parts;
    bool has_dynamic = false;
};

enum class ExpandOpKind : u8 {
    Unknown = 0,
    DerivePort = 1,
    DeriveFieldsFrom = 2,
    EmitNode = 3,
    EmitEdge = 4,
    RewireIn = 5,
    RewireOut = 6,
    ReplaceSelf = 7,
    Diagnostic = 8,
};

enum class ExpandEachKind : u8 {
    None = 0,
    Fields = 1,
    Incoming = 2,
    Outgoing = 3,
    Unknown = 4,
    PinRows = 5,
    InputRows = 6,
    OutputRows = 7,
};

enum class ExpandFilterField : u8 {
    None = 0,
    Dir = 1,
    Type = 2,
    Name = 3,
};

struct CompiledExpandOp {
    ExpandOpKind kind = ExpandOpKind::Unknown;
    ExpandEachKind each = ExpandEachKind::None;
    ExpandFilterField filter_field = ExpandFilterField::None;
    std::string filter_value;
    CompiledTemplate name;
    CompiledTemplate type;
    CompiledTemplate from;
    CompiledTemplate to;
    CompiledTemplate message;
    std::string raw_name;
    std::string source;
    profile::FieldDir dir = profile::FieldDir::In;
    sema::EdgeKind edge_kind = sema::EdgeKind::FlowOut;
};

struct CompiledRule {
    const profile::RuleDef* def = nullptr;
    CompiledTemplate diagnostic_tpl;
    std::vector<CompiledExpandOp> ops;
    struct PinRow {
        std::string name, type;
        profile::FieldDir direction = profile::FieldDir::In;
    };
    std::vector<PinRow> pin_rows;
};

/// Precompiled declarative rules for a Profile stage, sorted deterministically by qname.
struct CompiledRuleProgram {
    std::vector<CompiledRule> rules;

    static CompiledTemplate compile_template(std::string_view tpl);
    static CompiledRuleProgram compile_stage(const profile::ProfileIndex& prof,
                                             profile::RuleStage stage);
};

/// Reusable precompiled rule programs for all 4 stages (R1–R4), compiled once per Profile
/// and shared across many document expansions without re-parsing templates or sorting rules.
struct CompiledRuleSet {
    CompiledRuleProgram r1;
    CompiledRuleProgram r2;
    CompiledRuleProgram r3;
    CompiledRuleProgram r4;

    static CompiledRuleSet compile(const profile::ProfileIndex& prof);
    const CompiledRuleProgram& for_stage(profile::RuleStage st) const noexcept;
};

}  // namespace vsl::rules
