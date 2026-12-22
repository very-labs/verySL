#include "vsl/rules/expand_arena.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <iostream>
#include <string>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const std::string& what) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::cerr << "[FAIL] " << what << "\n";
    }
}

void test_bump_arena_and_reuse() {
    vsl::rules::ExpandBumpArena arena(4096);
    std::string_view s1 = arena.copy_string("alpha");
    std::string_view s2 = arena.copy_string("beta");
    check(s1 == "alpha" && s2 == "beta", "arena copies NUL-terminated strings");
    check(arena.slab_count() == 1 && arena.used_bytes() >= 11, "single slab used");

    // Force slab growth
    void* big = arena.alloc_bytes(5000, 16);
    check(big != nullptr && reinterpret_cast<std::uintptr_t>(big) % 16 == 0,
          "oversized allocation succeeds with alignment");
    check(arena.slab_count() == 2, "second slab allocated");
    check(s1 == "alpha" && s2 == "beta", "existing slices stay valid after growth");

    arena.reset(/*release_extra_slabs=*/true);
    check(arena.slab_count() == 1 && arena.used_bytes() == 0,
          "O(1) reset retains primary slab and rewinds cursor");
}

void test_graph_pool_and_dps_emit() {
    vsl::rules::ExpandGraphPool pool;
    auto n0 = pool.add_node("Entry", "StartNode", "/g/Entry");
    auto n1 = pool.add_node("Macro", "HighLevel", "/g/Macro");
    auto n2 = pool.add_node("StepA", "PrimOp", "/g/Macro", "rule.expand");
    auto n3 = pool.add_node("StepB", "PrimOp", "/g/Macro", "rule.expand");

    pool.mark_replaced(n1);
    pool.add_edge(n0, n2, vsl::sema::EdgeKind::FlowOut);
    pool.add_edge(n0, n2, vsl::sema::EdgeKind::FlowOut);  // duplicate edge should deduplicate
    pool.add_edge(n2, n3, vsl::sema::EdgeKind::FlowOut);
    auto n4 = pool.add_node("SrcVal", "Const", "/g/SrcVal");
    auto n5 = pool.add_node("Sink", "Consumer", "/g/Sink");
    pool.add_edge(n4, n5, vsl::sema::EdgeKind::DataIn);
    pool.add_edge(n2, n5, vsl::sema::EdgeKind::DataIn);

    check(pool.find_node("StepA") == n2, "O(1) find_node returns pool handle");
    check(pool.find_node("Missing") == vsl::rules::kPoolInvalidId, "missing node returns invalid id");

    vsl::Model lowered;
    pool.emit_to_model(lowered, "/demo/lowered");
    check(lowered.root_entries.size() == 5, "DPS emits one root per active node");

    const std::string text = vsl::text::print_model(lowered);
    check(text.find("<- SrcVal") < text.find("<- StepA") && text.find("<- StepA") != std::string::npos,
          "DPS emits DataIn edges in insertion order");
    auto reparsed = vsl::text::parse_text(text);
    check(!reparsed.diags.has_errors() && reparsed.model.structural_equals(lowered),
          "DPS emitted model roundtrips as canonical VSL");

    auto bin = vsl::wire::encode(lowered, true);
    auto view = vsl::wire::VslbView::open_verified(bin);
    check(view.verified() && view.root_entry_count() == 5 && vsl::wire::decode(bin).structural_equals(lowered),
          "DPS emitted model encodes to verified VSLB");

    pool.reset(true);
    check(pool.node_count() == 0 && pool.edge_count() == 0, "pool reset clears handles");
}

void test_compiled_rule_program() {
    auto tpl = vsl::rules::CompiledRuleProgram::compile_template("${.name}_${.item.name}_suffix");
    check(tpl.has_dynamic && tpl.parts.size() == 4, "template precompiled into 4 parts");
    check(tpl.parts[0].kind == vsl::rules::TplPartKind::HostName &&
              tpl.parts[1].kind == vsl::rules::TplPartKind::Literal && tpl.parts[1].text == "_" &&
              tpl.parts[2].kind == vsl::rules::TplPartKind::ItemName &&
              tpl.parts[3].kind == vsl::rules::TplPartKind::Literal &&
              tpl.parts[3].text == "_suffix",
          "compiled template part kinds match");

    auto lit = vsl::rules::CompiledRuleProgram::compile_template("plain_ident");
    check(!lit.has_dynamic && lit.parts.size() == 1 && lit.parts[0].text == "plain_ident",
          "static template stays single literal");
}

}  // namespace

int main() {
    test_bump_arena_and_reuse();
    test_graph_pool_and_dps_emit();
    test_compiled_rule_program();
    std::cout << "Expand arena tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
