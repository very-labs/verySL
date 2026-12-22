#include "vsl/rules/aot_bake.hpp"
#include "vsl/rules/command_stream.hpp"
#include "vsl/rules/expand_arena.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::cerr << "FAIL: " << msg << "\n";
    }
}

class DemoCompileOp final : public vsl::rules::ICompileOp {
public:
    std::string id() const override { return "demo.lower_step"; }
    int priority() const override { return 10; }
    bool matches(const vsl::rules::CompileOpInput& in) const override {
        return in.node && in.node->type_name == "Step";
    }
    vsl::rules::CompileOpResult apply(const vsl::rules::CompileOpInput& in) const override {
        vsl::rules::CompileOpResult r;
        r.handled = true;
        r.target_op = in.target.empty() ? "emit_step" : (in.target + ".step");
        r.params.push_back({"name", in.node->name});
        r.params.push_back({"path", in.node->canonical_path});
        return r;
    }
};

void test_command_stream_roundtrip_and_zero_copy() {
    using namespace vsl::rules;
    CommandStreamWriter w;
    w.emit_stage_marker(Stage::R3_Expand, "expand");
    w.emit_node(1, "/app/Start", "Entry", "/app/Start", "");
    w.emit_node(2, "/app/Macro/$s1", "Step", "/app/Macro", "demo.expand_macro");
    w.emit_edge(1, 2, vsl::sema::EdgeKind::FlowOut);
    w.emit_edge(2, 1, vsl::sema::EdgeKind::DataIn);
    w.emit_edge(1, 2, vsl::sema::EdgeKind::Decorate);
    w.set_param(2, "weight", "0.75");
    std::vector<std::pair<std::string, std::string>> params = {
        {"op", "add"},
        {"lanes", "4"},
    };
    w.emit_lower_op(2, "gpu.step", params);
    w.emit_diagnostic("W1001", "demo.expand_macro", "/app/Macro", "hint");

    check(w.op_count() == 9, "writer op_count == 9");
    const std::vector<vsl::u8> bytes = w.finish();
    check(CommandStreamView::is_command_stream(bytes), "is_command_stream true");
    check(w.op_count() == 0, "writer resets after finish()");

    CommandStreamView view;
    std::string err;
    check(CommandStreamView::open_verified(bytes, view, &err), "open_verified succeeds");
    check(view.verified(), "view.verified() == true");
    check(view.version() == kCommandStreamVersion, "view.version() == 1");
    check(view.op_count() == 9, "view.op_count() == 9");

    const auto* buf_begin = reinterpret_cast<const char*>(bytes.data());
    const auto* buf_end = buf_begin + bytes.size();
    auto is_zero_copy = [&](std::string_view sv) {
        if (sv.empty()) return true;
        return sv.data() >= buf_begin && (sv.data() + sv.size()) <= buf_end;
    };

    std::vector<CommandOpKind> kinds;
    int lower_param_hits = 0;
    const vsl::u32 visited = view.for_each([&](const CommandView& c) {
        kinds.push_back(c.kind);
        check(is_zero_copy(c.name), "name is zero-copy slice");
        check(is_zero_copy(c.type_name), "type_name is zero-copy slice");
        check(is_zero_copy(c.origin_path), "origin_path is zero-copy slice");
        check(is_zero_copy(c.rule_id), "rule_id is zero-copy slice");
        check(is_zero_copy(c.code), "code is zero-copy slice");
        check(is_zero_copy(c.message), "message is zero-copy slice");

        if (c.kind == CommandOpKind::StageMarker) {
            check(c.stage == Stage::R3_Expand && c.name == "expand", "StageMarker fields match");
        } else if (c.kind == CommandOpKind::EmitNode && c.node_id == 2) {
            check(c.name == "/app/Macro/$s1" && c.type_name == "Step" &&
                      c.origin_path == "/app/Macro" && c.rule_id == "demo.expand_macro",
                  "EmitNode fields match");
        } else if (c.kind == CommandOpKind::SetParam) {
            check(c.node_id == 2 && c.name == "weight" && c.type_name == "0.75",
                  "SetParam fields match");
        } else if (c.kind == CommandOpKind::LowerOp) {
            check(c.node_id == 2 && c.name == "gpu.step" && c.param_count == 2,
                  "LowerOp header matches");
            const bool ok = c.for_each_param([&](std::string_view k, std::string_view v) {
                check(is_zero_copy(k) && is_zero_copy(v), "LowerOp param is zero-copy slice");
                if (k == "op" && v == "add") ++lower_param_hits;
                if (k == "lanes" && v == "4") ++lower_param_hits;
            });
            check(ok, "LowerOp for_each_param succeeds");
        } else if (c.kind == CommandOpKind::Diagnostic) {
            check(c.code == "W1001" && c.message == "hint", "Diagnostic fields match");
        }
    });

    check(visited == 9, "for_each visits all 9 ops");
    check(lower_param_hits == 2, "LowerOp params decoded");
    check(kinds.size() == 9 && kinds[0] == CommandOpKind::StageMarker &&
              kinds[3] == CommandOpKind::EmitEdge && kinds[7] == CommandOpKind::LowerOp,
          "command order preserved");

    // Compactness check: EmitEdge with small IDs takes exactly 4 bytes (1B tag + 1B + 1B + 1B).
    CommandStreamWriter edge_only;
    edge_only.emit_edge(1, 2, vsl::sema::EdgeKind::FlowOut);
    const auto edge_bytes = edge_only.finish();
    check(edge_bytes.size() == kCommandStreamHeaderBytes + 4u,
          "variable-length EmitEdge takes exactly 4 payload bytes");
}

void test_command_stream_corruption_rejection() {
    using namespace vsl::rules;
    CommandStreamWriter w;
    w.emit_node(1, "A", "T", "", "");
    w.emit_edge(1, 1, vsl::sema::EdgeKind::FlowOut);
    const std::vector<vsl::u8> good = w.finish();

    auto expect_fail = [](std::span<const vsl::u8> buf, const char* label) {
        CommandStreamView v;
        std::string err;
        const bool ok = CommandStreamView::open_verified(buf, v, &err);
        check(!ok && !v.verified() && !err.empty(), label);
    };

    // 1. Truncated header
    expect_fail(std::span<const vsl::u8>(good.data(), 8), "reject truncated header");

    // 2. Bad magic
    {
        auto b = good;
        b[0] = 'X';
        expect_fail(b, "reject bad magic");
    }

    // 3. Unsupported version
    {
        auto b = good;
        b[4] = 99;
        expect_fail(b, "reject bad version");
    }

    // 4. Unknown flags
    {
        auto b = good;
        b[6] = 1;
        expect_fail(b, "reject unknown header flags");
    }

    // 5. Trailing bytes
    {
        auto b = good;
        b.push_back(0x00);
        expect_fail(b, "reject trailing bytes mismatching payload_bytes");
    }

    // 6. Unknown op tag
    {
        auto b = good;
        b[kCommandStreamHeaderBytes] = 0xFE;
        expect_fail(b, "reject unknown CommandOpKind tag");
    }

    // 7. Invalid EdgeKind
    {
        auto b = good;
        b.back() = 99;
        expect_fail(b, "reject invalid EdgeKind");
    }

    // 8. Truncated payload at every prefix
    for (size_t cut = kCommandStreamHeaderBytes; cut < good.size(); ++cut) {
        std::vector<vsl::u8> b(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(cut));
        const vsl::u32 pbytes = static_cast<vsl::u32>(b.size() - kCommandStreamHeaderBytes);
        b[12] = static_cast<vsl::u8>(pbytes & 0xFFu);
        b[13] = static_cast<vsl::u8>((pbytes >> 8u) & 0xFFu);
        b[14] = static_cast<vsl::u8>((pbytes >> 16u) & 0xFFu);
        b[15] = static_cast<vsl::u8>((pbytes >> 24u) & 0xFFu);
        CommandStreamView v;
        std::string err;
        check(!CommandStreamView::open_verified(b, v, &err), "reject truncated payload prefix");
    }

    // 9. Overflowing 5-byte ULEB128
    {
        std::vector<vsl::u8> b = {
            'V', 'S', 'L', 'C', 1, 0, 0, 0,
            1, 0, 0, 0,  // op_count = 1
            7, 0, 0, 0,  // payload_bytes = 7
            static_cast<vsl::u8>(CommandOpKind::EmitEdge),
            0x80, 0x80, 0x80, 0x80, 0x10,  // overflows u32
            0x01
        };
        expect_fail(b, "reject overflowing 5-byte ULEB128");
    }

    // 10. Overlong non-canonical ULEB128 (0x80 0x00 for 0)
    {
        std::vector<vsl::u8> b = {
            'V', 'S', 'L', 'C', 1, 0, 0, 0,
            1, 0, 0, 0,  // op_count = 1
            5, 0, 0, 0,  // payload_bytes = 5
            static_cast<vsl::u8>(CommandOpKind::EmitEdge),
            0x80, 0x00,  // overlong 0
            0x01,
            static_cast<vsl::u8>(vsl::sema::EdgeKind::FlowOut)
        };
        expect_fail(b, "reject non-canonical overlong ULEB128");
    }
}

void test_expand_pool_dps_to_command_stream() {
    using namespace vsl::rules;
    ExpandGraphPool pool;
    const PoolNodeId n0 = pool.add_node("Start", "Entry");
    const PoolNodeId n1 = pool.add_node("Macro", "MacroType");
    const PoolNodeId n2 = pool.add_node("Step1", "Step", "/Macro", "r.expand");
    pool.mark_replaced(n1);
    pool.add_edge(n0, n1, vsl::sema::EdgeKind::FlowOut);  // dropped: n1 replaced
    pool.add_edge(n0, n2, vsl::sema::EdgeKind::FlowOut);  // kept

    CommandStreamWriter w;
    pool.emit_to_command_stream(w);
    const auto bytes = w.finish();

    CommandStreamView view;
    std::string err;
    check(CommandStreamView::open_verified(bytes, view, &err), "pool DPS stream verified");
    check(view.op_count() == 3, "pool DPS emitted 2 active nodes + 1 active edge");

    int nodes = 0;
    int edges = 0;
    view.for_each([&](const CommandView& c) {
        if (c.kind == CommandOpKind::EmitNode) ++nodes;
        if (c.kind == CommandOpKind::EmitEdge) ++edges;
    });
    check(nodes == 2 && edges == 1, "pool DPS skipped replaced node and its edge");
}

void test_offline_aot_bake_and_shipping_view() {
    const std::string prof_src = R"vsl(
package /demo/aot_prof

Entry : Type { kind = .node }
Macro : Type { kind = .node }
Step  : Type { kind = .node }

expand_macro : Rule {
    stage = .R3
    match = "Macro"
    emit = [
        { kind = .emit_node, name = "${.name}_s1", type = "Step" }
        { kind = .emit_node, name = "${.name}_s2", type = "Step" }
        { kind = .emit_edge, from = "${.name}_s1", to = "${.name}_s2", edge_kind = .out }
        { kind = .rewire_in,  to = "${.name}_s1" }
        { kind = .rewire_out, from = "${.name}_s2" }
        { kind = .replace }
    ]
}
)vsl";

    const std::string doc_src = R"vsl(
package /demo/game

Begin : Entry => [ -> Work ]
Work  : Macro => [ -> End ]
End   : Step {}
)vsl";

    auto pm = vsl::text::parse_text(prof_src);
    check(!pm.diags.has_errors(), "profile parses cleanly");
    auto prof = vsl::profile::ProfileIndex::with_bootstrap();
    std::vector<vsl::profile::ProfileDiag> pdiags;
    prof.load_model(pm.model, pdiags);
    prof.validate(pdiags);
    check(pdiags.empty(), "profile validates cleanly");

    auto dm = vsl::text::parse_text(doc_src);
    check(!dm.diags.has_errors(), "doc parses cleanly");

    vsl::rules::CompileOpRegistry cops;
    cops.register_op(std::make_shared<DemoCompileOp>());

    const auto compiled = vsl::rules::CompiledRuleSet::compile(prof);

    vsl::rules::AotBakeOptions opts;
    opts.target = "shipping";
    opts.compile_ops = &cops;
    opts.compiled = &compiled;

    const auto res = vsl::rules::bake_aot_expansion(dm.model, prof, opts);
    check(res.ok, "bake_aot_expansion succeeds");
    check(res.replaced_node_count == 1, "Macro replaced once");
    check(res.active_node_count == 6, "6 active nodes (Begin, Begin/#0, Work/#0, End, Work_s1, Work_s2)");
    check(res.active_edge_count == 3, "3 active edges after rewire");
    check(!res.vslb_bytes.empty(), "baked .vslb non-empty");
    check(!res.command_stream_bytes.empty(), "baked .vslc non-empty");

    // Shipping zero-copy open of baked .vslb (no rule execution at runtime!)
    auto view = vsl::wire::VslbView::open_verified(res.vslb_bytes);
    check(view.verified(), "baked .vslb passes O(n) open_verified()");
    check(view.has_hashes(), "baked .vslb carries HASH");
    check(view.has_index(), "baked .vslb carries INDX");
    check(!view.has_spans() && !view.has_source(), "baked .vslb strips cold spans/source");
    check(view.root_entry_count() == 6, "baked .vslb has 6 lowered root entries");

    bool saw_work_s1 = false;
    bool saw_work_s2 = false;
    bool saw_replaced_work = false;
    view.for_each_entry_preorder_verified([&](vsl::u32 eid, vsl::u32 depth) {
        if (depth != 0) return true;
        const std::string_view n = view.entry_name(eid);
        if (n == "/demo/game/Work/$Work_s1") saw_work_s1 = true;
        if (n == "/demo/game/Work/$Work_s2") saw_work_s2 = true;
        if (n == "/demo/game/Work") saw_replaced_work = true;
        return true;
    });
    check(saw_work_s1 && saw_work_s2, "derived Step nodes present in verified zero-copy .vslb");
    check(!saw_replaced_work, "replaced Macro absent from baked .vslb");

    // Verify baked .vslc command stream
    vsl::rules::CommandStreamView cview;
    std::string cerr;
    check(vsl::rules::CommandStreamView::open_verified(res.command_stream_bytes, cview, &cerr),
          "baked .vslc passes open_verified()");
    check(cview.op_count() == res.command_count, "baked .vslc op_count matches result");

    int emit_nodes = 0;
    int emit_edges = 0;
    int lower_ops = 0;
    cview.for_each([&](const vsl::rules::CommandView& c) {
        if (c.kind == vsl::rules::CommandOpKind::EmitNode) ++emit_nodes;
        if (c.kind == vsl::rules::CommandOpKind::EmitEdge) ++emit_edges;
        if (c.kind == vsl::rules::CommandOpKind::LowerOp) {
            ++lower_ops;
            check(c.name == "shipping.step", "CompileOp target_op lowered into .vslc");
        }
    });
    check(emit_nodes == 6, "baked .vslc emits 6 active nodes");
    check(emit_edges == 3, "baked .vslc emits 3 active edges");
    check(lower_ops == 3, "baked .vslc emits 3 LowerOps for Step nodes (End, Work_s1, Work_s2)");

    // Determinism: baking a second time with uncompiled fallback produces bit-identical artifacts.
    vsl::rules::AotBakeOptions opts2 = opts;
    opts2.compiled = nullptr;
    const auto res2 = vsl::rules::bake_aot_expansion(dm.model, prof, opts2);
    check(res2.ok, "second bake succeeds");
    check(res2.vslb_bytes == res.vslb_bytes, "baked .vslb is bit-identical");
    check(res2.command_stream_bytes == res.command_stream_bytes, "baked .vslc is bit-identical");

    // StageMarker matches opts.max_stage (R2_Preview does not run R3 expansion).
    vsl::rules::AotBakeOptions opts_r2;
    opts_r2.max_stage = vsl::rules::Stage::R2_Preview;
    opts_r2.emit_vslb = false;
    opts_r2.emit_command_stream = true;
    const auto res_r2 = vsl::rules::bake_aot_expansion(dm.model, prof, opts_r2);
    check(res_r2.ok && res_r2.replaced_node_count == 0, "R2 bake skips R3 replacement");
    vsl::rules::CommandStreamView r2_view;
    check(vsl::rules::CommandStreamView::open_verified(res_r2.command_stream_bytes, r2_view, &cerr),
          "R2 .vslc verified");
    vsl::rules::CommandView first_cmd;
    auto cur = r2_view.cursor();
    check(cur.next(first_cmd) && first_cmd.kind == vsl::rules::CommandOpKind::StageMarker &&
              first_cmd.stage == vsl::rules::Stage::R2_Preview,
          "R2 bake StageMarker records R2_Preview");
}

}  // namespace

int main() {
    test_command_stream_roundtrip_and_zero_copy();
    test_command_stream_corruption_rejection();
    test_expand_pool_dps_to_command_stream();
    test_offline_aot_bake_and_shipping_view();

    std::cout << "test_aot_command_stream: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
