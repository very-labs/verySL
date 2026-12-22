#include "vsl/sema/sema.hpp"
#include "vsl/text/parser.hpp"

#include <iostream>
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

bool has_diag(const std::vector<vsl::sema::SemaDiag>& diags, std::string_view code) {
    for (const auto& d : diags) {
        if (d.code == code) return true;
    }
    return false;
}

void test_unified_addressing_resolution() {
    auto prof = vsl::profile::ProfileIndex::with_bootstrap();
    auto parsed = vsl::text::parse_text(R"(
package /demo/scope

A : Node {
    RootTag : string = "root"
    Health  : int32  = 100

    B : Node {
        Health : int32 = 200

        C : Node {
            Health : int32  = 300
            self   : int32  = .Health
            outer  : int32  = ..Health
            ancest : string = ..RootTag
            exact  : int32  = ../../Health
            chain  : int32  = Health
            absref : int32  = /demo/scope/A/Health
            relref : int32  = ./A/Health
        }
    }
}
)");
    check(!parsed.diags.has_errors(), "scope test parses cleanly");
    auto res = vsl::sema::analyze(parsed.model, prof);
    check(!res.has_errors(), "scope test has zero sema errors");
    check(res.resolved_targets["/demo/scope/A/B/C/self"] == "/demo/scope/A/B/C/Health",
          ".Health resolves strictly to self C/Health");
    check(res.resolved_targets["/demo/scope/A/B/C/outer"] == "/demo/scope/A/B/Health",
          "..Health skips C and resolves to B/Health");
    check(res.resolved_targets["/demo/scope/A/B/C/ancest"] == "/demo/scope/A/RootTag",
          "..RootTag smartly walks up to A/RootTag");
    check(res.resolved_targets["/demo/scope/A/B/C/exact"] == "/demo/scope/A/Health",
          "../../Health walks exactly 2 levels up to A/Health");
    check(res.resolved_targets["/demo/scope/A/B/C/chain"] == "/demo/scope/A/B/C/Health",
          "bare Health resolves to nearest C/Health");
    check(res.resolved_targets["/demo/scope/A/B/C/absref"] == "/demo/scope/A/Health",
          "/demo/scope/A/Health resolves absolute path");
    check(res.resolved_targets["/demo/scope/A/B/C/relref"] == "/demo/scope/A/Health",
          "./A/Health resolves package-relative path");
}

void test_scalars_and_single_codepoint_coercion() {
    auto prof = vsl::profile::ProfileIndex::with_bootstrap();
    auto ok = vsl::text::parse_text(R"(
package /demo/scalar
A : byte   = "A"
B : uint8  = "\n"
C : uint32 = "\u4E2D"
D : int16  = -32768
E : uint16 = 65535
)");
    check(!ok.diags.has_errors(), "scalar coercion parses");
    auto r = vsl::sema::analyze(ok.model, prof);
    check(!r.has_errors(), "valid scalar ranges + single-codepoint coercion pass");
    check(r.evaluated["/demo/scalar/A"].int_val == 65, "\"A\" coerces to byte 65");
    check(r.evaluated["/demo/scalar/B"].int_val == 10, "\"\\n\" coerces to uint8 10");
    check(r.evaluated["/demo/scalar/C"].int_val == 0x4E2D, "\"\u4E2D\" coerces to uint32 0x4E2D");

    // Out-of-range & multi-char errors
    auto bad = vsl::text::parse_text(R"(
package /demo/badscalar
X : byte = 256
Y : byte = "\u4E2D"
Z : byte = "AB"
W : int8 = -129
)");
    auto rb = vsl::sema::analyze(bad.model, prof);
    check(has_diag(rb.diags, "E0304"), "byte=256 / byte=\"\u4E2D\" / int8=-129 -> E0304");
    check(has_diag(rb.diags, "E0302"), "byte=\"AB\" -> E0302");
}

void test_eval_and_string_interpolation() {
    auto prof = vsl::profile::ProfileIndex::with_bootstrap();
    vsl::sema::EvalContext ctx;
    ctx.vars["/config/Port"] = vsl::sema::EvalValue::from_int(8080);
    ctx.vars["/env/Host"] = vsl::sema::EvalValue::from_string("api.verylabs.dev");

    auto parsed = vsl::text::parse_text(R"(
package /demo/eval
BaseHp : int32  = 500
Host   : string = ${/env/Host}
Port   : uint16 = ${/config/Port}
Url    : string = "https://${Host}:${Port}/v1"
Price  : string = "cost = $$99"
Sub : Node {
    Hp : int32 = ${..BaseHp}
}
)");
    check(!parsed.diags.has_errors(), "eval test parses");
    auto r = vsl::sema::analyze(parsed.model, prof, ctx);
    check(!r.has_errors(), "eval test zero errors");
    check(r.evaluated["/demo/eval/Port"].int_val == 8080, "${/config/Port} -> 8080");
    check(r.evaluated["/demo/eval/Sub/Hp"].int_val == 500, "${..BaseHp} -> 500");
    check(r.evaluated["/demo/eval/Url"].str_val == "https://api.verylabs.dev:8080/v1",
          "string interpolation resolves chained evals");
    check(r.evaluated["/demo/eval/Price"].str_val == "cost = $99", "$$ unescapes to literal $");

    // Cycle in ${ref} -> E0307
    auto cyc = vsl::text::parse_text("package /c\nA : int32 = ${B}\nB : int32 = ${A}\n");
    auto rc = vsl::sema::analyze(cyc.model, prof);
    check(has_diag(rc.diags, "E0307"), "eval cycle -> E0307");

    // Undefined ${ref} -> E0201
    auto undef = vsl::text::parse_text("package /u\nA : int32 = ${/missing/Var}\n");
    auto ru = vsl::sema::analyze(undef.model, prof);
    check(has_diag(ru.diags, "E0201"), "undefined eval ref -> E0201");
}

void test_metadata_resolution() {
    auto prof = vsl::profile::ProfileIndex::with_bootstrap();
    auto definitions = vsl::text::parse_text("package /schema\nTag : Type { kind = .decorator, target = [.entry] }\n");
    std::vector<vsl::profile::ProfileDiag> pd;
    check(!definitions.diags.has_errors() && prof.load_model(definitions.model, pd), "load metadata profile");
    auto analyze = [&](const std::string& source) {
        auto parsed = vsl::text::parse_text("package /app\n" + source);
        check(!parsed.diags.has_errors(), "parse metadata case: " + source);
        return vsl::sema::analyze(parsed.model, prof);
    };
    auto good = analyze("#[!X] X = 1\n!X = [!0]\n!0 = [Tag]\n");
    const auto target = good.resolved_targets.find("/app/X@!X");
    check(good.diags.empty() && target != good.resolved_targets.end() && target->second == "!X",
          "forward metadata reference is separate from object of the same name");
    check(good.merged_decorators.contains("/app/X@Tag"), "nested metadata takes effect on the host");
    check(has_diag(analyze("X = 1\n#[!X] Y = 2").diags, "E0201"), "object cannot satisfy metadata reference");
    check(has_diag(analyze("!A = [Tag]\n!A = [Tag]").diags, "E0202"), "duplicate metadata declaration");
    check(has_diag(analyze("!A = [!B]\n!B = [!A]").diags, "E0401"), "unmounted metadata cycle");
    check(has_diag(analyze("#[!0] X = 1\n!0 = [!0]").diags, "E0401"), "numeric metadata cycle");
    check(has_diag(analyze("#[!A, Tag] X = 1\n!A = [Tag]").diags, "E0306"), "conflict across metadata expansion");

    auto provider = vsl::text::parse_text("package /pkg\n!Style = [Tag{ n = 1 }]\n");
    auto changed = vsl::text::parse_text("package /pkg\n!Style = [Tag{ n = 2 }]\n");
    auto user = vsl::text::parse_text("package /app\n#[!/pkg/Style] X = 1\n");
    check(!provider.diags.has_errors() && !changed.diags.has_errors() && !user.diags.has_errors(), "metadata workspace parses");
    vsl::sema::Workspace workspace;
    workspace.add_document("provider", provider.model);
    workspace.add_document("user", user.model);
    vsl::sema::SemaEntryCache cache;
    auto resolve = [&] { return vsl::sema::analyze(user.model, prof, {}, &workspace, nullptr, &cache); };
    auto first = resolve();
    check(!first.has_errors() && first.merged_decorators["/app/X@Tag"]["n"] == "1", "absolute metadata resolves without using");
    workspace.update_document("provider", changed.model);
    auto second = resolve();
    check(!second.has_errors() && second.merged_decorators["/app/X@Tag"]["n"] == "2",
          "declaration-only provider edit refreshes cached user");
    workspace.remove_document("provider");
    check(has_diag(resolve().diags, "E0201"), "provider removal invalidates cached metadata");
}

void test_domain_whitelist_decorators_and_graph() {
    auto prof = vsl::profile::ProfileIndex::with_bootstrap();
    auto pdef = vsl::text::parse_text(R"(
package /demo/dom
RecordObj : Type {
    kind = .record
    domain = object
}
)");
    std::vector<vsl::profile::ProfileDiag> pd;
    check(prof.load_model(pdef.model, pd), "load RecordObj profile");

    // Domain violation: `<-` is not allowed in `object` domain -> E0303; undeclared decorator -> E0305
    auto bad = vsl::text::parse_text(R"(
package /demo/domtest
#[NoSuchDeco, !missingTheme]
R : RecordObj {
    X <- Y
}
)");
    auto rb = vsl::sema::analyze(bad.model, prof);
    check(has_diag(rb.diags, "E0303"), "<- in object domain -> E0303");
    check(has_diag(rb.diags, "E0305"), "undeclared #[NoSuchDeco] -> E0305");
    check(has_diag(rb.diags, "E0201"), "unresolved #[!missingTheme] -> E0201");

    // Neutral graph queries + cycle detection (E0401)
    auto gsrc = vsl::text::parse_text(R"(
package /demo/graph
Start -> Mid
Mid -> End
End -> Start
)");
    auto rg = vsl::sema::analyze(gsrc.model, prof);
    const auto* start_n = rg.graph.find_node("/demo/graph/Start");
    const auto* mid_n = rg.graph.find_node("/demo/graph/Mid");
    check(start_n != nullptr && mid_n != nullptr, "graph nodes indexed by canonical path");
    check(rg.graph.outgoing(start_n->id).size() == 1, "Start has 1 outgoing edge");
    check(rg.graph.incoming(mid_n->id).size() == 1, "Mid has 1 incoming edge");
    check(has_diag(rg.diags, "E0401"), "Start -> Mid -> End -> Start cycle detected -> E0401");
}

}  // namespace

int main() {
    test_metadata_resolution();
    test_unified_addressing_resolution();
    test_scalars_and_single_codepoint_coercion();
    test_eval_and_string_interpolation();
    test_domain_whitelist_decorators_and_graph();
    std::cout << "M5/M6 Sema & Graph C++ conformance: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
