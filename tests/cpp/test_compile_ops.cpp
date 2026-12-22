#include "vsl/host/host.hpp"
#include "vsl/rules/compile_ops.hpp"

#include "vsl/text/parser.hpp"

#include <iostream>
#include <optional>
#include <string>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

using namespace vsl;

static const char* kProfile = R"(
package /ops/profile
Widget : Type {
    kind = .node
    fields = [ { name = "Size", type = int32, dir = .in } ]
}
Gadget : Type {
    kind = .node
    fields = [ { name = "Gain", type = int32, dir = .in } ]
}
)";

static const char* kDoc = R"(
package /ops/app
using /ops/profile
A : Widget { Size = 1 }
B : Gadget { Gain = 2 }
C : Widget { Size = 3 }
)";

/// Claims every Widget node and lowers it procedurally.
class WidgetOp final : public rules::ICompileOp {
public:
    std::string id() const override { return "ops.widget"; }
    int priority() const override { return 10; }
    bool matches(const rules::CompileOpInput& in) const override {
        return in.node && in.node->type_name == "Widget";
    }
    rules::CompileOpResult apply(const rules::CompileOpInput& in) const override {
        rules::CompileOpResult r;
        r.handled = true;
        r.target_op = "native.widget";
        r.params.emplace_back("path", in.node->canonical_path);
        r.params.emplace_back("target", in.target);
        return r;
    }
};

/// Higher priority number => runs later; claims Gadget only.
class GadgetOp final : public rules::ICompileOp {
public:
    std::string id() const override { return "ops.gadget"; }
    int priority() const override { return 50; }
    bool matches(const rules::CompileOpInput& in) const override {
        return in.node && in.node->type_name == "Gadget";
    }
    rules::CompileOpResult apply(const rules::CompileOpInput& in) const override {
        rules::CompileOpResult r;
        r.handled = true;
        r.target_op = "native.gadget";
        r.params.emplace_back("name", in.node->name);
        r.diags.push_back({"W0001", "ops.gadget", in.node->canonical_path, "gadget lowered"});
        return r;
    }
};

/// Matches everything but declines, so the caller must fall through.
class DecliningOp final : public rules::ICompileOp {
public:
    std::string id() const override { return "ops.decliner"; }
    int priority() const override { return 1; }
    bool matches(const rules::CompileOpInput&) const override { return true; }
    rules::CompileOpResult apply(const rules::CompileOpInput&) const override {
        return rules::CompileOpResult{};  // handled == false
    }
};

/// RuleContext holds references, so it is built after model/prof/sema are ready.
struct Fixture {
    Model model;
    profile::ProfileIndex prof = profile::ProfileIndex::with_bootstrap();
    sema::SemaResult sema;
    std::optional<rules::RuleContext> ctx;
};

static void build_fixture(Fixture& f) {
    std::vector<profile::ProfileDiag> pdiags;
    profile::LoadOptions opts;
    opts.allow_bootstrap_redefine = true;
    (void)f.prof.load_model(text::parse_text(kProfile).model, pdiags, opts);
    (void)f.prof.validate(pdiags);

    f.model = text::parse_text(kDoc).model;
    f.sema = sema::analyze(f.model, f.prof);
    f.ctx.emplace(f.model, f.prof, f.sema);
    f.ctx->graph = f.sema.graph;
}

// ---------------------------------------------------------------------------
// 1. Registry ordering, duplicate ids, unregister, generation
// ---------------------------------------------------------------------------
static void test_registry_mechanics() {
    rules::CompileOpRegistry reg;
    const u64 g0 = reg.generation();
    reg.register_op(std::make_shared<GadgetOp>());
    reg.register_op(std::make_shared<WidgetOp>());
    check(reg.ops().size() == 2, "two ops registered");
    check(reg.ops()[0]->id() == "ops.widget", "lower priority number sorts first");

    reg.register_op(std::make_shared<WidgetOp>());
    check(reg.ops().size() == 2, "duplicate id is ignored");

    const u64 g1 = reg.generation();
    check(g1 > g0, "registration bumps generation");

    check(reg.unregister_op("ops.widget"), "unregister existing id");
    check(reg.ops().size() == 1, "op removed");
    check(!reg.unregister_op("ops.widget"), "unregister unknown id fails");
    check(reg.generation() > g1, "unregister bumps generation");
}

// ---------------------------------------------------------------------------
// 2. Registered ops override declarative bindings
// ---------------------------------------------------------------------------
static void test_ops_override_bindings() {
    Fixture f;
    build_fixture(f);

    // A declarative Binding exists for Widget; the operator must still win.
    const char* binding_src = R"(
package /ops/bindings
BindWidget : Binding {
    op = "Widget"
    target = "vm"
    lower_to = "decl.widget"
    params_map { sym = ".name" }
}
)";
    std::vector<profile::ProfileDiag> diags;
    profile::LoadOptions opts;
    opts.allow_bootstrap_redefine = true;
    (void)f.prof.load_model(text::parse_text(binding_src).model, diags, opts);

    rules::CompileOpRegistry reg;
    reg.register_op(std::make_shared<WidgetOp>());
    reg.register_op(std::make_shared<GadgetOp>());

    const host::BackendOutput out = host::emit_with_ops(*f.ctx, f.prof, reg, "vm");

    size_t widget_ops = 0, gadget_ops = 0, decl_ops = 0;
    for (const auto& op : out.ops) {
        if (op.target_op == "native.widget") {
            ++widget_ops;
            check(!op.via_vsl_binding, "operator-emitted op is not marked via_vsl_binding");
            check(op.node_path == "/ops/app/A" || op.node_path == "/ops/app/C",
                  "operator op carries the node path");
        } else if (op.target_op == "native.gadget") {
            ++gadget_ops;
        } else if (op.target_op == "decl.widget") {
            ++decl_ops;
        }
    }
    check(widget_ops == 2, "both Widget nodes lowered by the operator");
    check(gadget_ops == 1, "Gadget node lowered by its operator");
    check(decl_ops == 0, "declarative binding did not run for claimed nodes");
    check(!out.diags.empty(), "operator diagnostics propagate to the backend output");
}

// ---------------------------------------------------------------------------
// 3. A declining operator must fall through to bindings / fallback
// ---------------------------------------------------------------------------
static void test_declining_op_falls_through() {
    Fixture f;
    build_fixture(f);

    rules::CompileOpRegistry reg;
    reg.register_op(std::make_shared<DecliningOp>());

    size_t fallback_hits = 0;
    host::FallbackEmitFn fb = [&](const sema::GraphNode& node, const rules::RuleContext&,
                                  host::BackendOutput& bo) -> bool {
        ++fallback_hits;
        host::EmittedOp op;
        op.target_op = "fallback";
        op.node_path = node.canonical_path;
        op.source_type = node.type_name;
        bo.ops.push_back(std::move(op));
        return true;
    };

    const host::BackendOutput out = host::emit_with_ops(*f.ctx, f.prof, reg, "vm", fb);
    check(fallback_hits == 3, "declining operator falls through to the fallback");
    check(out.ops.size() == 3, "all nodes emitted via fallback");
    for (const auto& op : out.ops) {
        check(op.target_op == "fallback", "no node was claimed by the declining op");
    }
}

// ---------------------------------------------------------------------------
// 4. Empty registry behaves exactly like emit_with_bindings
// ---------------------------------------------------------------------------
static void test_empty_registry_matches_bindings() {
    Fixture f;
    build_fixture(f);

    rules::CompileOpRegistry empty;
    const auto a = host::emit_with_ops(*f.ctx, f.prof, empty, "vm");
    const auto b = host::emit_with_bindings(*f.ctx, f.prof, "vm");
    check(a.ops.size() == b.ops.size(), "empty registry emits the same op count");
}

// ---------------------------------------------------------------------------
// 5. Null node / no match
// ---------------------------------------------------------------------------
static void test_no_match() {
    rules::CompileOpRegistry reg;
    reg.register_op(std::make_shared<WidgetOp>());

    rules::CompileOpInput in;
    in.node = nullptr;
    const auto r = reg.lower(in);
    check(!r.handled, "null node is not handled");

    sema::GraphNode other;
    other.id = 1;
    other.type_name = "Unknown";
    other.canonical_path = "/x/Y";
    in.node = &other;
    check(!reg.lower(in).handled, "non-matching node is not handled");
}

int main() {
    test_registry_mechanics();
    test_ops_override_bindings();
    test_declining_op_falls_through();
    test_empty_registry_matches_bindings();
    test_no_match();

    std::cout << "CompileOp registry tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
