#include "vsl/rules/pipeline.hpp"
#include "vsl/text/parser.hpp"

#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const std::string& msg) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

class MessagePreviewPass final : public vsl::rules::IRulePass {
public:
    std::string id() const override { return "message.preview.ports"; }
    vsl::rules::Stage stage() const override { return vsl::rules::Stage::R2_Preview; }
    int priority() const override { return 10; }

    void run(vsl::rules::RuleContext& ctx) const override {
        for (vsl::u32 i = 1; i < ctx.graph.nodes.size(); ++i) {
            const auto& gn = ctx.graph.nodes[i];
            if (gn.type_name == "ListenMessage") {
                // Can query graph context (L3 Graph already built before L4!)
                ctx.emit_preview_port(gn.id, id(), "Damage", "float", vsl::profile::FieldDir::Out);
                ctx.emit_preview_port(gn.id, id(), "Instigator", "ref", vsl::profile::FieldDir::Out);
            }
        }
    }
};

// Simulates R3 Expand: lowers high-level ListenMessage into RegisterListener + DispatchBridge
class MessageExpandPass final : public vsl::rules::IRulePass {
public:
    std::string id() const override { return "message.expand.nodes"; }
    vsl::rules::Stage stage() const override { return vsl::rules::Stage::R3_Expand; }
    int priority() const override { return 20; }

    void run(vsl::rules::RuleContext& ctx) const override {
        size_t orig_count = ctx.graph.nodes.size();
        for (size_t i = 1; i < orig_count; ++i) {
            if (ctx.graph.nodes[i].type_name == "ListenMessage") {
                vsl::u32 orig_id = ctx.graph.nodes[i].id;
                vsl::u32 reg = ctx.emit_derived_node(orig_id, id(), vsl::rules::Stage::R3_Expand,
                                                     "RegisterListener", "LowLevelBind");
                vsl::u32 brg = ctx.emit_derived_node(orig_id, id(), vsl::rules::Stage::R3_Expand,
                                                     "DispatchBridge", "LowLevelCall");
                ctx.emit_derived_edge(orig_id, id(), vsl::rules::Stage::R3_Expand,
                                      reg, brg, vsl::sema::EdgeKind::FlowOut);
            }
        }
    }
};

// Simulates R4 Lower: further lowers LowLevelBind into BackendOp (multi-hop provenance chain!)
class BackendLowerPass final : public vsl::rules::IRulePass {
public:
    std::string id() const override { return "backend.lower.op"; }
    vsl::rules::Stage stage() const override { return vsl::rules::Stage::R4_Lower; }
    int priority() const override { return 30; }

    void run(vsl::rules::RuleContext& ctx) const override {
        size_t cur_count = ctx.graph.nodes.size();
        for (size_t i = 1; i < cur_count; ++i) {
            if (ctx.graph.nodes[i].type_name == "LowLevelBind") {
                vsl::u32 parent_derived = ctx.graph.nodes[i].id;
                ctx.emit_derived_node(parent_derived, id(), vsl::rules::Stage::R4_Lower,
                                      "BackendBindOp", "WasmImport");
            }
        }
    }
};

void test_staged_pipeline_and_provenance() {
    auto prof = vsl::profile::ProfileIndex::with_bootstrap();
    auto pdef = vsl::text::parse_text(R"(
package /test/message
ListenMessage : Type {
    kind = .node
}
WarnOld : Rule {
    stage = .R1
    match = "ListenMessage"
    diagnostic = "matched ListenMessage in R1"
}
)");
    std::vector<vsl::profile::ProfileDiag> pdiags;
    check(prof.load_model(pdef.model, pdiags), "load message profile");

    auto doc = vsl::text::parse_text(R"(
package /game/combat
OnHit : ListenMessage {
    Tag = "Combat.Hit"
}
)");
    check(!doc.diags.has_errors(), "combat doc parses");
    auto sema_res = vsl::sema::analyze(doc.model, prof);
    check(!sema_res.has_errors(), "combat doc passes L3 sema");

    vsl::rules::RuleRegistry reg;
    vsl::u64 g0 = reg.generation();
    reg.register_pass(std::make_shared<BackendLowerPass>());
    reg.register_pass(std::make_shared<MessageExpandPass>());
    reg.register_pass(std::make_shared<MessagePreviewPass>());
    check(reg.generation() > g0, "registry generation increments on register");

    // 1. Stop at R2 Preview (e.g. for LSP): preview ports exist, no R3/R4 expansion yet
    auto r2 = reg.run(doc.model, prof, sema_res, vsl::rules::Stage::R2_Preview);
    const auto* on_hit = r2.graph.find_node("/game/combat/OnHit");
    check(on_hit != nullptr, "OnHit node exists");
    check(r2.preview_ports[on_hit->id].size() == 2, "R2 Preview derived 2 dynamic ports");
    check(r2.preview_ports[on_hit->id][0].name == "Damage", "first derived port is Damage");
    check(r2.preview_ports[on_hit->id][0].provenance.rule_id == "message.preview.ports",
          "preview port carries provenance rule_id");
    check(r2.graph.find_node("/game/combat/OnHit/$RegisterListener") == nullptr,
          "R2 run does not trigger R3 Expand");
    check(r2.diags.size() == 1 && r2.diags[0].rule_id == "/test/message/WarnOld",
          "declarative L2 R1 rule fired");

    // 2. Full run through R4 Lower: R2 + R3 + R4 + multi-hop provenance chain
    auto r4 = reg.run(doc.model, prof, sema_res, vsl::rules::Stage::R4_Lower);
    const auto* reg_node = r4.graph.find_node("/game/combat/OnHit/$RegisterListener");
    const auto* brg_node = r4.graph.find_node("/game/combat/OnHit/$DispatchBridge");
    const auto* op_node = r4.graph.find_node("/game/combat/OnHit/$RegisterListener/$BackendBindOp");
    check(reg_node != nullptr && brg_node != nullptr, "R3 Expand synthesized 2 derived nodes");
    check(op_node != nullptr, "R4 Lower synthesized BackendBindOp from R3 node");

    // Verify multi-hop provenance traces all the way back to source `/game/combat/OnHit`
    const auto& op_prov = r4.node_provenance.at(op_node->id);
    check(op_prov.rule_id == "backend.lower.op", "R4 node provenance rule_id");
    check(op_prov.origin_path == "/game/combat/OnHit", "multi-hop provenance points to original source node");
    check(op_prov.chain.size() == 1 && op_prov.chain[0] == "message.expand.nodes",
          "multi-hop provenance records upstream R3 rule in chain");

    // Verify derived edge has provenance
    check(r4.edge_provenance.size() == 1, "R3 derived edge carries provenance");
    check(r4.graph.outgoing(reg_node->id).size() == 1, "RegisterListener -> DispatchBridge edge queryable");
    check(r4.outgoing_edges(reg_node->id).size() == 1 && r4.incoming_edges(brg_node->id).size() == 1,
          "indexed outgoing_edges/incoming_edges match Graph");

    // Verify rewire_outgoing + rewire_incoming keep indexed edges free of stale entries
    const vsl::u32 op_id = op_node->id;
    const vsl::u32 reg_id = reg_node->id;
    const vsl::u32 brg_id = brg_node->id;
    check(r4.rewire_outgoing(reg_id, op_id) == 1, "rewire_outgoing moves edge from RegisterListener to BackendBindOp");
    check(r4.outgoing_edges(reg_id).empty() && r4.outgoing_edges(op_id).size() == 1,
          "indexed outgoing_edges has no stale entries after rewire_outgoing");
    check(r4.rewire_incoming(brg_id, reg_id) == 1, "rewire_incoming moves edge target from DispatchBridge to RegisterListener");
    check(r4.incoming_edges(brg_id).empty() && r4.incoming_edges(reg_id).size() == 1,
          "indexed incoming_edges has no stale entries after rewire_incoming");

    // 3. Hot-unload R4 pass
    vsl::u64 g1 = reg.generation();
    check(reg.unregister_pass("backend.lower.op"), "hot-unload R4 pass succeeds");
    check(reg.generation() > g1, "generation increments on unregister");
    auto r4_after = reg.run(doc.model, prof, sema_res, vsl::rules::Stage::R4_Lower);
    check(r4_after.graph.find_node("/game/combat/OnHit/$RegisterListener/$BackendBindOp") == nullptr,
          "unloaded R4 pass no longer emits BackendBindOp");
}

}  // namespace

int main() {
    test_staged_pipeline_and_provenance();
    std::cout << "M7 Rule Pipeline (C4 Ruleful) C++ conformance: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
