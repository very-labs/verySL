#pragma once

#include "vsl/rules/command_view.hpp"
#include "vsl/rules/compile_ops.hpp"
#include "vsl/rules/pipeline.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::rules {

/// Compact variable-length inline command stream builder (VSLC v1).
class CommandStreamWriter {
public:
    CommandStreamWriter();

    void reset();

    void emit_node(u32 node_id,
                   std::string_view name,
                   std::string_view type_name,
                   std::string_view origin_path = {},
                   std::string_view rule_id = {});

    void emit_edge(u32 from_id, u32 to_id, sema::EdgeKind kind);

    void set_param(u32 node_id, std::string_view key, std::string_view value);

    void emit_lower_op(u32 node_id,
                       std::string_view target_op,
                       std::span<const std::pair<std::string, std::string>> params);

    void emit_diagnostic(std::string_view code,
                         std::string_view rule_id,
                         std::string_view origin_path,
                         std::string_view message);

    void emit_stage_marker(Stage stage, std::string_view label);

    /// Finalize header (`op_count`, `payload_bytes`) and return the completed byte vector.
    std::vector<u8> finish();

    /// Finalize header in-place and return a view over the stream bytes.
    std::span<const u8> finalize_view();

    u32 op_count() const noexcept { return op_count_; }
    size_t byte_size() const noexcept { return buf_.size(); }

private:
    void write_u8(u8 v);
    void write_uleb32(u32 v);
    void write_str(std::string_view s);
    void patch_header();

    std::vector<u8> buf_;
    u32 op_count_ = 0;
};

/// Emit active (non-replaced) nodes, edges, optional `CompileOpRegistry` lowering ops,
/// and rule diagnostics from `ctx` directly into a compact sequential command stream.
/// When `extra_diags_out` is non-null, diagnostics produced by `compile_ops` are appended to it.
void emit_lowered_command_stream(const RuleContext& ctx,
                                 CommandStreamWriter& out,
                                 const CompileOpRegistry* compile_ops = nullptr,
                                 std::string_view target = {},
                                 Stage stage = Stage::R4_Lower,
                                 std::vector<RuleDiag>* extra_diags_out = nullptr);

}  // namespace vsl::rules
