#include "vsl/vcs/temporal.hpp"

#include "vsl/text/parser.hpp"

#include <iostream>
#include <string>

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

static Model P(const std::string& src) { return text::parse_text(src).model; }

static bool has_edge(const std::vector<vcs::DependencyEdge>& edges, std::string_view from,
                    std::string_view to, std::string_view kind) {
    for (const auto& e : edges) {
        if (e.from_path == from && e.to_path == to && e.link_kind == kind) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 1. Dependency extraction covers the reference kinds
// ---------------------------------------------------------------------------
static void test_extract_dependencies() {
    const Model m = P(R"(
package /app
using /base
A : int32 = 1
B : int32 = ${A}
#[Doc{ text = "x" }]
#[!theme] C : int32 = 2
!theme = [Color("blue")]
)");

    const auto edges = vcs::extract_dependencies(m);
    check(!edges.empty(), "edges extracted");

    bool saw_using = false, saw_eval = false, saw_decorator = false;
    for (const auto& e : edges) {
        if (e.link_kind == "using" && e.to_path == "/base") saw_using = true;
        if (e.link_kind == "eval" && e.from_path == "/app/B" && e.to_path == "/app/A") {
            saw_eval = true;
        }
        if (e.link_kind == "decorator") saw_decorator = true;
    }
    check(saw_using, "package using edge extracted");
    check(saw_eval, "eval edge from /app/B to /app/A extracted");
    check(saw_decorator, "decorator edges extracted");
    check(has_edge(edges, "/app/C", "!theme", "metadata"), "metadata edge has its own namespace");
    auto nested = text::parse_text("#[Pkg{ key = ${A} }]\npackage /app\nA = 1\n#[Tag{ key = ${A} }]\nB: T = { x = ${A} }\n");
    const auto refs = vcs::extract_dependencies(nested.model);
    check(has_edge(refs, "/app/", "/app/A", "eval"), "package metadata dependencies");
    check(!nested.diags.has_errors() && has_edge(refs, "/app/B", "/app/A", "eval") &&
          has_edge(refs, "/app/B/x", "/app/A", "eval"),
          "decorator and typed binding dependencies belong to their respective owners");
}

// ---------------------------------------------------------------------------
// 2. as-of queries pin a revision
// ---------------------------------------------------------------------------
static void test_as_of() {
    vcs::TemporalIndex idx;

    const Model r1 = P("package /app\nA : int32 = 1\nB : int32 = ${A}\n");
    const Model r2 = P("package /app\nA : int32 = 1\nB : int32 = ${A}\nC : int32 = ${B}\n");

    check(idx.ingest(1, {{"/app.vsl", r1}}), "ingest rev1");
    check(idx.ingest(2, {{"/app.vsl", r2}}), "ingest rev2");
    check(idx.revision_count() == 2, "two revisions");
    check(idx.has_revision(1) && idx.has_revision(2), "revisions present");
    check(!idx.has_revision(3), "unknown revision absent");

    // At rev1, /app/C does not exist yet.
    const auto deps1 = idx.dependencies_as_of("/app/C", 1);
    check(deps1.empty(), "no /app/C dependencies at rev1");

    // At rev2 it does.
    const auto deps2 = idx.dependencies_as_of("/app/C", 2);
    check(!deps2.empty(), "/app/C has dependencies at rev2");
    check(has_edge(deps2, "/app/C", "/app/B", "eval"), "/app/C depends on /app/B at rev2");

    // Dependents are the inverse view.
    const auto dependents = idx.dependents_as_of("/app/B", 2);
    check(has_edge(dependents, "/app/C", "/app/B", "eval"), "/app/B has dependent /app/C");

    // Querying a revision id between the two floors to the earlier one.
    const auto between = idx.dependencies_as_of("/app/C", 1);
    check(between.empty(), "query at rev1 still floors to rev1");

    // A rev_id before any revision yields nothing.
    check(idx.dependencies_as_of("/app/B", 0).empty(), "rev 0 has no data");
}

// ---------------------------------------------------------------------------
// 3. Time travel follows an explicit UID across a rename
// ---------------------------------------------------------------------------
static void test_time_travel_rename() {
    vcs::TemporalIndex idx;

    const Model before = P(R"(
package /game
#[Uid{ id = "hero" }]
Hero : int32 = 1
)");
    const Model after = P(R"(
package /game
#[Uid{ id = "hero" }]
Champion : int32 = 2
)");

    check(idx.ingest(1, {{"/game.vsl", before}}), "ingest before");
    check(idx.ingest(2, {{"/game.vsl", after}}), "ingest after");

    const auto at1 = idx.resolve_uid_as_of("hero", 1);
    check(at1.has_value() && *at1 == "/game/Hero", "uid resolves to the old path at rev1");

    const auto at2 = idx.resolve_uid_as_of("hero", 2);
    check(at2.has_value() && *at2 == "/game/Champion", "uid resolves to the new path at rev2");

    const auto renames = idx.rename_revisions("hero");
    check(renames.size() == 1 && renames[0] == 2, "rename recorded at rev2");

    check(!idx.resolve_uid_as_of("nope", 2).has_value(), "unknown uid does not resolve");

    // An entry without an explicit UID cannot be followed.
    const Model plain1 = P("package /g\nOld : int32 = 1\n");
    const Model plain2 = P("package /g\nNew : int32 = 1\n");
    vcs::TemporalIndex idx2;
    idx2.ingest(1, {{"/g.vsl", plain1}});
    idx2.ingest(2, {{"/g.vsl", plain2}});
    check(idx2.rename_revisions("").empty(), "no uid means no rename events");
}

// ---------------------------------------------------------------------------
// 4. Multiple documents in one revision
// ---------------------------------------------------------------------------
static void test_multi_document() {
    vcs::TemporalIndex idx;
    const Model a = P("package /a\nX : int32 = 1\n");
    const Model b = P("package /b\nY : int32 = ${/a/X}\n");

    check(idx.ingest(1, {{"/a.vsl", a}, {"/b.vsl", b}}), "ingest two documents");

    const auto deps = idx.dependencies_as_of("/b/Y", 1);
    check(!deps.empty(), "cross-document edge found");
    check(has_edge(deps, "/b/Y", "/a/X", "eval"), "edge points at the other document");

    // dependents_as_of must see edges from any document in the revision.
    const auto dependents = idx.dependents_as_of("/a/X", 1);
    check(!dependents.empty(), "dependents found across documents");

    check(!idx.ingest(0, {}), "rev_id must be positive");
}

int main() {
    test_extract_dependencies();
    test_as_of();
    test_time_travel_rename();
    test_multi_document();

    std::cout << "Temporal dependency tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
