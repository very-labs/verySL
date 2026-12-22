#include "vsl/host/host.hpp"
#include "vsl/lsp/session.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

using namespace vsl;

// ---------------------------------------------------------------------------
// 1. Multi-round Fixpoint R3 Expansion + Rewire/Replace + Keyword-free `.` DSL
// ---------------------------------------------------------------------------
static void test_fixpoint_expansion_and_rewire() {
    const std::string prof_src = R"VSL(
package /demo/expand

HighNode : Type {
    kind = .node
    fields = [
        { name = "Tag",     type = string, dir = .in }
        { name = "Payload", type = int32,  dir = .in }
        { name = "Out",     type = int32,  dir = .out }
    ]
}
MidNode : Type {
    kind = .node
    fields = [
        { name = "In",  type = int32, dir = .in }
        { name = "Out", type = int32, dir = .out }
    ]
}
LowNode : Type {
    kind = .node
    fields = [
        { name = "In",  type = int32, dir = .in }
        { name = "Out", type = int32, dir = .out }
    ]
}
Source : Type {
    kind = .node
    fields = [ { name = "Out", type = int32, dir = .out } ]
}
Sink : Type {
    kind = .node
    fields = [ { name = "In", type = int32, dir = .in } ]
}

// Round 1: HighNode -> MidNode (rewire incoming/outgoing, replace HighNode)
ExpandHigh : Rule {
    stage = .R3
    match = "HighNode"
    emit = [
        { kind = .emit_node,  name = "${.name}_${.Tag}_Mid", type = "MidNode" }
        { kind = .rewire_in,  to   = "${.name}_${.Tag}_Mid" }
        { kind = .rewire_out, from = "${.name}_${.Tag}_Mid" }
        { kind = .replace }
    ]
}

// Round 2 (fixpoint): MidNode -> LowNode (derived from MidNode!)
ExpandMid : Rule {
    stage = .R3
    match = "MidNode"
    emit = [
        { kind = .emit_node,  name = "${.name}_Low", type = "LowNode" }
        { kind = .rewire_in,  to   = "${.name}_Low" }
        { kind = .rewire_out, from = "${.name}_Low" }
        { kind = .replace }
    ]
}
)VSL";

    const std::string doc_src = R"VSL(
package /demo/app

Src -> H1
H1 : HighNode { Tag = "T1", Payload = 42 }
Dst : Sink {}
)VSL";

    auto pp = text::parse_text(prof_src);
    check(!pp.diags.has_errors(), "fixpoint profile parses cleanly");
    auto prof = profile::ProfileIndex::with_bootstrap();
    std::vector<profile::ProfileDiag> pdiags;
    check(prof.load_model(pp.model, pdiags), "fixpoint profile loads");

    auto dp = text::parse_text(doc_src);
    check(!dp.diags.has_errors(), "fixpoint doc parses cleanly");
    auto sema_res = sema::analyze(dp.model, prof);
    check(!sema_res.has_errors(), "fixpoint doc sema clean");

    // Attach an outgoing edge from H1 -> Dst to exercise multi-round rewire_outgoing alongside Src -> H1 rewire_incoming
    if (const auto* h1_pre = sema_res.graph.find_node("/demo/app/H1");
        const auto* dst_pre = sema_res.graph.find_node("/demo/app/Dst")) {
        if (h1_pre && dst_pre) {
            sema_res.graph.edges.push_back(
                sema::GraphEdge{h1_pre->id, dst_pre->id, dst_pre->canonical_path, sema::EdgeKind::FlowOut});
        }
    }

    rules::RuleRegistry reg;
    auto rctx = reg.run(dp.model, prof, sema_res, rules::Stage::R4_Lower);
    check(!rctx.has_errors(), "fixpoint expansion has no errors");

    const sema::GraphNode* h1 = rctx.graph.find_node("/demo/app/H1");
    const sema::GraphNode* mid = rctx.graph.find_node("/demo/app/H1/$H1_T1_Mid");
    const sema::GraphNode* low = rctx.graph.find_node("/demo/app/H1/$H1_T1_Mid/$H1_T1_Mid_Low");
    const sema::GraphNode* src = rctx.graph.find_node("/demo/app/Src");
    const sema::GraphNode* dst = rctx.graph.find_node("/demo/app/Dst");

    check(h1 != nullptr && rctx.is_replaced(h1->id), "HighNode H1 marked replaced");
    check(mid != nullptr && rctx.is_replaced(mid->id), "MidNode derived & marked replaced in round 2");
    check(low != nullptr && !rctx.is_replaced(low->id), "LowNode derived in round 2 and stays active");

    if (low && src && dst) {
        bool src_to_low = false;
        bool low_to_dst = false;
        for (const auto& e : rctx.graph.edges) {
            if (e.from_node == src->id && e.to_node == low->id) src_to_low = true;
            if (e.from_node == low->id && e.to_node == dst->id) low_to_dst = true;
        }
        check(src_to_low, "incoming edge rewired Src -> LowNode across 2 rounds");
        check(low_to_dst, "outgoing edge rewired LowNode -> Dst across 2 rounds");

        auto pit = rctx.node_provenance.find(low->id);
        check(pit != rctx.node_provenance.end() && !pit->second.chain.empty(),
              "LowNode carries multi-hop provenance chain");
    }
}

// ---------------------------------------------------------------------------
// 2. Expansion Cycle Detection (E0402)
// ---------------------------------------------------------------------------
static void test_expansion_cycle_error() {
    const std::string prof_src = R"VSL(
package /demo/cycle

NodeA : Type { kind = .node }
NodeB : Type { kind = .node }

AtoB : Rule {
    stage = .R3
    match = "NodeA"
    emit = [
        { kind = .emit_node, name = "${.name}_B", type = "NodeB" }
    ]
}

BtoA : Rule {
    stage = .R3
    match = "NodeB"
    emit = [
        { kind = .emit_node, name = "${.name}_A", type = "NodeA" }
    ]
}
)VSL";

    const std::string doc_src = R"VSL(
package /demo/cycle_app
Start : NodeA {}
)VSL";

    auto pp = text::parse_text(prof_src);
    auto prof = profile::ProfileIndex::with_bootstrap();
    std::vector<profile::ProfileDiag> pdiags;
    prof.load_model(pp.model, pdiags);

    auto dp = text::parse_text(doc_src);
    auto sema_res = sema::analyze(dp.model, prof);
    rules::RuleRegistry reg;
    auto rctx = reg.run(dp.model, prof, sema_res, rules::Stage::R4_Lower);

    bool found_e0402 = false;
    for (const auto& d : rctx.diags) {
        if (d.code == "E0402") found_e0402 = true;
    }
    check(found_e0402, "A -> B -> A expansion cycle triggers E0402");
}

// ---------------------------------------------------------------------------
// 3. `trait:` / `@Decorator` Match + `each` / `filter` + `.` Host Ref
// ---------------------------------------------------------------------------
static void test_trait_decorator_and_each_filter() {
    const std::string prof_src = R"VSL(
package /demo/dsl

EmitPorts : Trait {}

Tracked : Type {
    kind = .decorator
    target = [.entry]
}

Worker : Type {
    kind = .node
    traits = [EmitPorts]
    fields = [
        { name = "InPort",  type = int32,  dir = .in }
        { name = "OutPort", type = int32,  dir = .out }
        { name = "OutMeta", type = string, dir = .out }
    ]
}
PortProxy : Type { kind = .node }
AuditHook : Type { kind = .node }

ExpandOutPorts : Rule {
    stage = .R3
    match = "trait:EmitPorts"
    emit = [
        { kind = .emit_node, each = "fields", filter = "dir==out",
          name = "${.name}_${.item.name}", type = "PortProxy" }
    ]
}

AttachAudit : Rule {
    stage = .R3
    match = "@Tracked"
    emit = [
        { kind = .emit_node, name = "${.name}_Audit", type = "AuditHook" }
        { kind = .emit_edge, from = ".", to = "${.name}_Audit", edge_kind = .out }
    ]
}
)VSL";

    const std::string doc_src = R"VSL(
package /demo/dsl_app

#[Tracked]
W1 : Worker {}
)VSL";

    auto pp = text::parse_text(prof_src);
    check(!pp.diags.has_errors(), "dsl profile parses cleanly");
    auto prof = profile::ProfileIndex::with_bootstrap();
    std::vector<profile::ProfileDiag> pdiags;
    check(prof.load_model(pp.model, pdiags), "dsl profile loads");

    auto dp = text::parse_text(doc_src);
    check(!dp.diags.has_errors(), "dsl doc parses cleanly");
    auto sema_res = sema::analyze(dp.model, prof);
    rules::RuleRegistry reg;
    auto rctx = reg.run(dp.model, prof, sema_res, rules::Stage::R4_Lower);
    check(!rctx.has_errors(), "trait/@/each/filter expansion has no errors");

    check(rctx.graph.find_node("/demo/dsl_app/W1/$W1_OutPort") != nullptr, "each+filter emitted W1_OutPort");
    check(rctx.graph.find_node("/demo/dsl_app/W1/$W1_OutMeta") != nullptr, "each+filter emitted W1_OutMeta");
    check(rctx.graph.find_node("/demo/dsl_app/W1/$W1_InPort") == nullptr, "filter dir==out skipped InPort");
    check(rctx.graph.find_node("/demo/dsl_app/W1/$W1_Audit") != nullptr, "@Tracked match emitted W1_Audit");

    const auto* w1 = rctx.graph.find_node("/demo/dsl_app/W1");
    const auto* audit = rctx.graph.find_node("/demo/dsl_app/W1/$W1_Audit");
    bool has_dot_edge = false;
    if (w1 && audit) {
        for (const auto& e : rctx.graph.edges) {
            if (e.from_node == w1->id && e.to_node == audit->id) has_dot_edge = true;
        }
    }
    check(has_dot_edge, "emit_edge with from='.' wired matched host W1 -> W1_Audit");
}

// ---------------------------------------------------------------------------
// 4. L4 Lowered Model Projection -> L0 Print / VSLB / Diff Roundtrip
// ---------------------------------------------------------------------------
static void test_lowered_model_projection() {
    const std::string prof_src = R"VSL(
package /demo/proj

HighOp : Type { kind = .node }
LowOp  : Type { kind = .node }

LowerHigh : Rule {
    stage = .R3
    match = "HighOp"
    emit = [
        { kind = .emit_node, name = "${.name}_low", type = "LowOp" }
        { kind = .replace }
    ]
}
)VSL";

    auto pp = text::parse_text(prof_src);
    auto prof = profile::ProfileIndex::with_bootstrap();
    std::vector<profile::ProfileDiag> pdiags;
    prof.load_model(pp.model, pdiags);

    auto dp1 = text::parse_text("package /demo/p\nA : HighOp {}\n");
    auto s1 = sema::analyze(dp1.model, prof);
    rules::RuleRegistry reg;
    auto ctx1 = reg.run(dp1.model, prof, s1, rules::Stage::R4_Lower);
    Model lowered1 = rules::export_lowered_model(ctx1);

    std::string printed = text::print_model(lowered1);
    check(printed.find("A_low") != std::string::npos, "lowered model prints derived node A_low");
    check(printed.find("#[Provenance") != std::string::npos, "lowered model preserves #[Provenance]");

    auto reparsed = text::parse_text(printed);
    check(!reparsed.diags.has_errors(), "lowered model text reparses cleanly");

    auto bin = wire::encode(lowered1, {.include_hashes = true});
    auto decoded = wire::decode(bin);
    check(hash_model(lowered1) == hash_model(decoded),
          "lowered model VSLB roundtrip preserves Merkle hash");

    auto dp2 = text::parse_text("package /demo/p\nA : HighOp {}\nB : HighOp {}\n");
    auto s2 = sema::analyze(dp2.model, prof);
    auto ctx2 = reg.run(dp2.model, prof, s2, rules::Stage::R4_Lower);
    Model lowered2 = rules::export_lowered_model(ctx2);

    Patch delta = diff_models(lowered1, lowered2);
    check(!delta.ops.empty(), "diff_models detects structural delta between lowered models");
    Model patched = apply_patch(lowered1, delta);
    check(hash_model(patched) == hash_model(lowered2),
          "apply_patch on lowered model matches target lowered Merkle hash");
}

// ---------------------------------------------------------------------------
// 5. C5 Hosted End-to-End Demo: Modular IExtension + .vsl Binding + C++ Fallback
// ---------------------------------------------------------------------------
class DemoBackendEmitter final : public host::IBackendEmitter {
public:
    std::string target_name() const override { return "demo_vm"; }

    host::BackendOutput emit(const rules::RuleContext& ctx,
                             const profile::ProfileIndex& profile) const override {
        // Hybrid strategy: declarative `.vsl` Binding first, host callback fallback for complex logic!
        auto out = host::emit_with_bindings(
            ctx, profile, "demo_vm",
            [](const sema::GraphNode& node,
               const rules::RuleContext& rctx,
               host::BackendOutput& bo) -> bool {
                if (node.type_name == "CustomLogicOp") {
                    host::EmittedOp op;
                    op.target_op = "vm.custom_dispatch";
                    op.node_path = node.canonical_path;
                    op.source_type = node.type_name;
                    op.via_vsl_binding = false;  // C++ procedural fallback
                    op.params.emplace_back("handler", "cpp_fallback::" + node.name);
                    if (auto it = rctx.node_provenance.find(node.id);
                        it != rctx.node_provenance.end()) {
                        op.provenance = it->second;
                    }
                    bo.ops.push_back(std::move(op));
                    return true;
                }
                return false;
            });

        std::ostringstream oss;
        for (const auto& op : out.ops) {
            oss << op.target_op << " " << op.node_path
                << (op.via_vsl_binding ? " [vsl-binding]" : " [cpp-fallback]") << "\n";
        }
        out.artifact_text = oss.str();
        return out;
    }
};

class BaseCoreExtension final : public host::IExtension {
public:
    host::ExtensionMeta meta() const override {
        return {"demo.core", "0.1.0", {}};
    }
    bool register_into(host::ExtensionHost& h, std::string& err) override {
        const std::string prof = R"VSL(
package /demo/core

EventNode : Type {
    kind = .node
    fields = [ { name = "Topic", type = string, dir = .in } ]
}
LowReg : Type {
    kind = .node
    fields = [ { name = "Topic", type = string, dir = .in } ]
}
CustomLogicOp : Type { kind = .node }

LowerEvent : Rule {
    stage = .R3
    match = "EventNode"
    emit = [
        { kind = .emit_node, name = "${.name}_Reg", type = "LowReg" }
        { kind = .replace }
    ]
}

BindLowReg : Binding {
    op = "LowReg"
    target = "demo_vm"
    lower_to = "vm.register_event"
    params_map {
        name = ".name"
    }
}
)VSL";
        std::vector<profile::ProfileDiag> diags;
        if (!h.load_profile_text(prof, diags)) {
            err = "failed to load core profile";
            return false;
        }
        return true;
    }
    void unregister_from(host::ExtensionHost&) override {}
};

class DemoVmBackendExtension final : public host::IExtension {
public:
    host::ExtensionMeta meta() const override {
        return {"demo.vm_backend", "0.1.0", {"demo.core"}};
    }
    bool register_into(host::ExtensionHost& h, std::string&) override {
        h.register_backend(std::make_shared<DemoBackendEmitter>());
        return true;
    }
    void unregister_from(host::ExtensionHost& h) override {
        h.unregister_backend("demo_vm");
    }
};

static void test_host_c5_extension_and_hybrid_backend() {
    host::ExtensionHost h;
    std::string err;

    // Dependency check: loading backend before core must fail
    auto vm_ext = std::make_shared<DemoVmBackendExtension>();
    check(!h.load_extension(vm_ext, err), "loading extension with missing dependency fails");

    auto core_ext = std::make_shared<BaseCoreExtension>();
    check(h.load_extension(core_ext, err), "loading base core extension succeeds");
    check(h.load_extension(vm_ext, err), "loading dependent vm backend extension succeeds");
    check(h.loaded_extensions().size() == 2, "2 extensions loaded");

    // Cannot unload core while vm_backend depends on it
    check(!h.unload_extension("demo.core", err), "unloading required dependency is blocked");

    // Compile model with both a .vsl-bound op (EventNode -> LowReg) and a C++-fallback op (CustomLogicOp)
    auto dp = text::parse_text(R"VSL(
package /demo/game
OnHit : EventNode { Topic = "Damage" }
AiThink : CustomLogicOp {}
)VSL");
    check(!dp.diags.has_errors(), "C5 demo doc parses cleanly");

    auto res = h.compile(dp.model, "demo_vm");
    check(!res.has_errors(), "C5 host compile succeeds cleanly");
    check(res.backend.has_value(), "backend output produced");
    if (res.backend) {
        bool has_vsl_binding_op = false;
        bool has_cpp_fallback_op = false;
        for (const auto& op : res.backend->ops) {
            if (op.target_op == "vm.register_event" && op.via_vsl_binding) {
                has_vsl_binding_op = true;
            }
            if (op.target_op == "vm.custom_dispatch" && !op.via_vsl_binding) {
                has_cpp_fallback_op = true;
            }
        }
        check(has_vsl_binding_op, "LowReg emitted declaratively via .vsl Binding");
        check(has_cpp_fallback_op, "CustomLogicOp emitted via C++ IBackendEmitter fallback");
    }

    // Proper reverse-order unload
    check(h.unload_extension("demo.vm_backend", err), "unloading dependent extension succeeds");
    check(h.unload_extension("demo.core", err), "unloading core extension succeeds after dependent unloaded");
    check(h.find_backend("demo_vm") == nullptr, "backend unregistered on extension unload");
}

// ---------------------------------------------------------------------------
// 6. LSP Rule Template Validation (`W2002`) & `.` / `trait:` / `@` Hints
// ---------------------------------------------------------------------------
static void test_lsp_rule_validation_and_hints() {
    lsp::DocumentSession session;
    std::vector<profile::ProfileDiag> pdiags;
    check(session.load_profile_text(R"VSL(
package /demo/lsp_prof

Taggable : Trait {}

Hot : Type {
    kind = .decorator
    target = [.entry]
}

Task : Type {
    kind = .node
    traits = [Taggable]
    fields = [
        { name = "Label", type = string, dir = .in }
    ]
}
)VSL", pdiags), "LSP profile loaded");

    session.open_document("file:///rules.vsl", R"VSL(
package /demo/lsp_rules

BadRule : Rule {
    stage = .R3
    match = "Task"
    emit = [
        { kind = .emit_node, name = "${self.name}_${.MissingField}", type = "Task" }
        { kind = .emit_edge, from = "self", to = "A" }
    ]
}
)VSL");

    auto diags = session.diagnostics("file:///rules.vsl");
    int w2002_count = 0;
    for (const auto& d : diags) {
        if (d.code == "W2002") ++w2002_count;
    }
    check(w2002_count == 3, "LSP flags self template, unknown .MissingField, and from='self' (3 W2002 warnings)");

    auto comps = session.completions("file:///rules.vsl", "/demo/lsp_rules/BadRule");
    bool has_dot_name = false;
    bool has_dot_label = false;
    bool has_trait_hint = false;
    bool has_dec_hint = false;
    for (const auto& c : comps) {
        if (c.label == "${.name}") has_dot_name = true;
        if (c.label == "${.Label}") has_dot_label = true;
        if (c.label == "trait:Taggable") has_trait_hint = true;
        if (c.label == "@Hot") has_dec_hint = true;
    }
    check(has_dot_name, "LSP Rule completions include ${.name}");
    check(has_dot_label, "LSP Rule completions include matched type field ${.Label}");
    check(has_trait_hint, "LSP Rule completions include trait:Taggable");
    check(has_dec_hint, "LSP Rule completions include @Hot");
}

static void test_host_conveniences() {
    host::ExtensionHost h;
    h.register_backend("fn_target", [](const rules::RuleContext&, const profile::ProfileIndex&) {
        host::BackendOutput bo;
        bo.target = "fn_target";
        bo.artifact_text = "ok";
        return bo;
    });
    check(h.find_backend("fn_target") != nullptr, "lambda backend registered");
    auto res = h.compile(text::parse_text("package /demo\nItem = 1\n").model, "fn_target");
    check(res.backend.has_value() && res.backend->artifact_text == "ok", "lambda backend executes");
    check(h.unregister_backend("fn_target") && !h.find_backend("fn_target"), "lambda backend unregistered");

    class NoopExt final : public host::IExtension {
    public:
        host::ExtensionMeta meta() const override { return {"scoped_noop", "1.0", {}}; }
        bool register_into(host::ExtensionHost&, std::string&) override { return true; }
        void unregister_from(host::ExtensionHost&) override {}
    };
    {
        std::string err;
        check(h.load_extension(std::make_shared<NoopExt>(), err), "load scoped ext");
        host::ScopedExtension guard(h, "scoped_noop");
        check(h.is_loaded("scoped_noop"), "scoped ext is loaded in scope");
    }
    check(!h.is_loaded("scoped_noop"), "ScopedExtension unloads on scope exit");

    std::vector<profile::ProfileDiag> pdiags;
    check(!h.load_profile_file("nonexistent_profile_12345.vsl", pdiags), "missing profile file fails cleanly");
}

int main() {
    test_fixpoint_expansion_and_rewire();
    test_expansion_cycle_error();
    test_trait_decorator_and_each_filter();
    test_lowered_model_projection();
    test_host_c5_extension_and_hybrid_backend();
    test_lsp_rule_validation_and_hints();
    test_host_conveniences();

    std::cout << "Host C5 / Expansion / LSP Rule tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
