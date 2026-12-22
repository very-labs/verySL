#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/rules/command_stream.hpp"
#include "vsl/rules/compile_ops.hpp"
#include "vsl/rules/expand_arena.hpp"
#include "vsl/rules/pipeline.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/wire/vslb.hpp"

#include <string>
#include <vector>

namespace vsl::rules {

/// Options for offline AOT specialized expansion baking.
///
/// Runs Sema + R1..max_stage rule expansion at build time and freezes the lowered
/// output into a 16B-aligned, indexed, hashed `.vslb` (for Shipping zero-copy
/// `VslbView::open_verified()` with 0 runtime rule evaluation) and/or a compact
/// sequential variable-length `.vslc` command stream.
struct AotBakeOptions {
    Stage max_stage = Stage::R4_Lower;
    u32 max_expand_rounds = 16;
    bool fail_on_sema_error = true;
    bool fail_on_rule_error = true;

    bool emit_vslb = true;
    bool emit_command_stream = true;
    bool strip_provenance = false;

    bool include_hashes = true;
    bool include_index = true;
    wire::IndexKind index_kind = wire::IndexKind::Sorted;
    bool aligned_arrays = true;

    /// Optional backend target passed to `compile_ops` when emitting the command stream.
    std::string target;
    /// Optional procedural compile operators invoked during lowering.
    const CompileOpRegistry* compile_ops = nullptr;
    /// Optional custom RuleRegistry; when null, runs declarative Profile rules only.
    const RuleRegistry* rules = nullptr;
    /// Optional precompiled rule set (avoids recompiling Profile rules across documents).
    const CompiledRuleSet* compiled = nullptr;
};

struct AotBakeResult {
    bool ok = false;
    std::string error;

    Model lowered_model;
    std::vector<u8> vslb_bytes;
    std::vector<u8> command_stream_bytes;

    sema::SemaResult sema;
    std::vector<RuleDiag> rule_diags;

    u32 active_node_count = 0;
    u32 replaced_node_count = 0;
    u32 active_edge_count = 0;
    u32 command_count = 0;
};

/// Execute offline AOT specialized expansion and freeze the result for Shipping consumption.
AotBakeResult bake_aot_expansion(const Model& source,
                                 const profile::ProfileIndex& profile,
                                 const AotBakeOptions& opts = {});

}  // namespace vsl::rules
