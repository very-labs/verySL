#include "vsl/rules/command_stream.hpp"

#include <cstring>
#include <limits>
#include <stdexcept>

namespace vsl::rules {

namespace {

static_assert(sema::EdgeKind::DataIn == command_wire::kDataIn &&
              sema::EdgeKind::FlowOut == command_wire::kFlowOut &&
              sema::EdgeKind::InOut == command_wire::kInOut &&
              sema::EdgeKind::Decorate == command_wire::kDecorate);
static_assert(Stage::R1_Normalize == command_wire::kNormalize &&
              Stage::R2_Preview == command_wire::kPreview &&
              Stage::R3_Expand == command_wire::kExpand &&
              Stage::R4_Lower == command_wire::kLower);

void write_u16_le(u8* p, u16 v) noexcept {
    p[0] = static_cast<u8>(v & 0xFFu);
    p[1] = static_cast<u8>((v >> 8u) & 0xFFu);
}

void write_u32_le(u8* p, u32 v) noexcept {
    p[0] = static_cast<u8>(v & 0xFFu);
    p[1] = static_cast<u8>((v >> 8u) & 0xFFu);
    p[2] = static_cast<u8>((v >> 16u) & 0xFFu);
    p[3] = static_cast<u8>((v >> 24u) & 0xFFu);
}

struct BufferRollbackGuard {
    std::vector<u8>& buf;
    size_t mark;
    bool committed = false;

    explicit BufferRollbackGuard(std::vector<u8>& b) noexcept : buf(b), mark(b.size()) {}
    ~BufferRollbackGuard() noexcept {
        if (!committed) buf.resize(mark);
    }
    void commit() noexcept { committed = true; }
};

}  // namespace

// ---------------------------------------------------------------------------
// CommandStreamWriter
// ---------------------------------------------------------------------------

CommandStreamWriter::CommandStreamWriter() {
    reset();
}

void CommandStreamWriter::reset() {
    buf_.clear();
    buf_.resize(kCommandStreamHeaderBytes, 0u);
    std::memcpy(buf_.data(), command_wire::kCommandMagic, 4);
    write_u16_le(buf_.data() + 4, kCommandStreamVersion);
    write_u16_le(buf_.data() + 6, 0u);
    op_count_ = 0;
}

void CommandStreamWriter::write_u8(u8 v) {
    buf_.push_back(v);
}

void CommandStreamWriter::write_uleb32(u32 v) {
    while (v >= 0x80u) {
        buf_.push_back(static_cast<u8>((v & 0x7Fu) | 0x80u));
        v >>= 7u;
    }
    buf_.push_back(static_cast<u8>(v));
}

void CommandStreamWriter::write_str(std::string_view s) {
    if (s.size() > std::numeric_limits<u32>::max()) {
        throw std::length_error("command stream string exceeds u32 length");
    }
    write_uleb32(static_cast<u32>(s.size()));
    if (!s.empty()) {
        const size_t off = buf_.size();
        buf_.resize(off + s.size());
        std::memcpy(buf_.data() + off, s.data(), s.size());
    }
}

void CommandStreamWriter::patch_header() {
    const size_t payload_bytes = buf_.size() - kCommandStreamHeaderBytes;
    if (payload_bytes > std::numeric_limits<u32>::max()) {
        throw std::length_error("command stream payload exceeds 4 GiB");
    }
    write_u32_le(buf_.data() + 8, op_count_);
    write_u32_le(buf_.data() + 12, static_cast<u32>(payload_bytes));
}

void CommandStreamWriter::emit_node(u32 node_id,
                                    std::string_view name,
                                    std::string_view type_name,
                                    std::string_view origin_path,
                                    std::string_view rule_id) {
    if (op_count_ == std::numeric_limits<u32>::max()) {
        throw std::length_error("command stream op_count overflow");
    }
    BufferRollbackGuard guard(buf_);
    write_u8(static_cast<u8>(CommandOpKind::EmitNode));
    write_uleb32(node_id);
    write_str(name);
    write_str(type_name);
    write_str(origin_path);
    write_str(rule_id);
    guard.commit();
    ++op_count_;
}

void CommandStreamWriter::emit_edge(u32 from_id, u32 to_id, sema::EdgeKind kind) {
    if (op_count_ == std::numeric_limits<u32>::max()) {
        throw std::length_error("command stream op_count overflow");
    }
    const u8 raw_kind = static_cast<u8>(kind);
    if (!command_wire::valid_command_edge(raw_kind)) {
        throw std::invalid_argument("invalid EdgeKind for CommandStreamWriter::emit_edge");
    }
    BufferRollbackGuard guard(buf_);
    write_u8(static_cast<u8>(CommandOpKind::EmitEdge));
    write_uleb32(from_id);
    write_uleb32(to_id);
    write_u8(raw_kind);
    guard.commit();
    ++op_count_;
}

void CommandStreamWriter::set_param(u32 node_id, std::string_view key, std::string_view value) {
    if (op_count_ == std::numeric_limits<u32>::max()) {
        throw std::length_error("command stream op_count overflow");
    }
    BufferRollbackGuard guard(buf_);
    write_u8(static_cast<u8>(CommandOpKind::SetParam));
    write_uleb32(node_id);
    write_str(key);
    write_str(value);
    guard.commit();
    ++op_count_;
}

void CommandStreamWriter::emit_lower_op(
    u32 node_id,
    std::string_view target_op,
    std::span<const std::pair<std::string, std::string>> params) {
    if (op_count_ == std::numeric_limits<u32>::max() ||
        params.size() > std::numeric_limits<u32>::max()) {
        throw std::length_error("command stream LowerOp count overflow");
    }
    BufferRollbackGuard guard(buf_);
    write_u8(static_cast<u8>(CommandOpKind::LowerOp));
    write_uleb32(node_id);
    write_str(target_op);
    write_uleb32(static_cast<u32>(params.size()));
    for (const auto& [k, v] : params) {
        write_str(k);
        write_str(v);
    }
    guard.commit();
    ++op_count_;
}

void CommandStreamWriter::emit_diagnostic(std::string_view code,
                                          std::string_view rule_id,
                                          std::string_view origin_path,
                                          std::string_view message) {
    if (op_count_ == std::numeric_limits<u32>::max()) {
        throw std::length_error("command stream op_count overflow");
    }
    BufferRollbackGuard guard(buf_);
    write_u8(static_cast<u8>(CommandOpKind::Diagnostic));
    write_str(code);
    write_str(rule_id);
    write_str(origin_path);
    write_str(message);
    guard.commit();
    ++op_count_;
}

void CommandStreamWriter::emit_stage_marker(Stage stage, std::string_view label) {
    if (op_count_ == std::numeric_limits<u32>::max()) {
        throw std::length_error("command stream op_count overflow");
    }
    const u8 raw_stage = static_cast<u8>(stage);
    if (!command_wire::valid_command_stage(raw_stage)) {
        throw std::invalid_argument("invalid Stage for CommandStreamWriter::emit_stage_marker");
    }
    BufferRollbackGuard guard(buf_);
    write_u8(static_cast<u8>(CommandOpKind::StageMarker));
    write_u8(raw_stage);
    write_str(label);
    guard.commit();
    ++op_count_;
}

std::span<const u8> CommandStreamWriter::finalize_view() {
    patch_header();
    return std::span<const u8>(buf_.data(), buf_.size());
}

std::vector<u8> CommandStreamWriter::finish() {
    patch_header();
    std::vector<u8> out = std::move(buf_);
    reset();
    return out;
}

// ---------------------------------------------------------------------------
// Direct emission from RuleContext
// ---------------------------------------------------------------------------

void emit_lowered_command_stream(const RuleContext& ctx,
                                 CommandStreamWriter& out,
                                 const CompileOpRegistry* compile_ops,
                                 std::string_view target,
                                 Stage stage,
                                 std::vector<RuleDiag>* extra_diags_out) {
    out.emit_stage_marker(stage, target.empty() ? std::string_view("lowered") : target);

    for (u32 nid = 1; nid < ctx.graph.nodes.size(); ++nid) {
        if (ctx.is_replaced(nid)) continue;
        const auto& gn = ctx.graph.nodes[nid];
        std::string_view origin_path;
        std::string_view rule_id;
        if (auto pit = ctx.node_provenance.find(nid); pit != ctx.node_provenance.end()) {
            origin_path = pit->second.origin_path;
            rule_id = pit->second.rule_id;
        }
        out.emit_node(nid, gn.canonical_path, gn.type_name, origin_path, rule_id);

        if (compile_ops != nullptr && !compile_ops->ops().empty()) {
            CompileOpInput in;
            in.model = &ctx.model;
            in.profile = &ctx.profile;
            in.sema = &ctx.sema;
            in.ctx = &ctx;
            in.node = &gn;
            in.target = std::string(target);
            CompileOpResult res = compile_ops->lower(in);
            if (res.handled) {
                out.emit_lower_op(nid, res.target_op, res.params);
            }
            for (const auto& d : res.diags) {
                out.emit_diagnostic(d.code, d.rule_id, d.origin_path, d.message);
                if (extra_diags_out) extra_diags_out->push_back(d);
            }
        }
    }

    for (const auto& e : ctx.graph.edges) {
        if (e.from_node == 0 || e.from_node >= ctx.graph.nodes.size()) continue;
        if (e.to_node == 0 || e.to_node >= ctx.graph.nodes.size()) continue;
        if (ctx.is_replaced(e.from_node) || ctx.is_replaced(e.to_node)) continue;
        out.emit_edge(e.from_node, e.to_node, e.kind);
    }

    for (const auto& d : ctx.diags) {
        out.emit_diagnostic(d.code, d.rule_id, d.origin_path, d.message);
    }
}

}  // namespace vsl::rules
