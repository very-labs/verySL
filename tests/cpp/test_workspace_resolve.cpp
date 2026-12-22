#include "vsl/refactor/workspace_resolve.hpp"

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
using refactor::RefactorWorkspace;
using refactor::WorkspaceResolver;

static Model P(const std::string& src) { return text::parse_text(src).model; }

static const char* kBase = R"(
package /ref/base
Port : uint16 = 8080
Host : string = "h"
)";
static const char* kUse = R"(
package /ref/use
using /ref/base
Listen : uint16 = ${Port}
Abs : uint16 = ${/ref/base/Port}
Local : uint16 = 1
)";
static const char* kUnrelated = R"(
package /other/thing
Port : uint16 = 999
)";

static RefactorWorkspace ws3() {
    RefactorWorkspace ws;
    ws.add_document("base.vsl", P(kBase));
    ws.add_document("use.vsl", P(kUse));
    ws.add_document("other.vsl", P(kUnrelated));
    return ws;
}

/// Find the ref id in `doc` whose text is `text`.
static u32 ref_id(const Model& m, const std::string& text) {
    for (u32 id = 0; id < m.refs.size(); ++id) {
        if (m.format_ref(id) == text) return id;
    }
    return kNullId;
}

// ---------------------------------------------------------------------------
// 1. Same-document resolution wins
// ---------------------------------------------------------------------------
static void test_local_wins() {
    auto ws = ws3();
    WorkspaceResolver r(ws);

    const Model& use = *ws.find_document("use.vsl");
    const u32 id = ref_id(use, "Local");
    check(id != kNullId, "found the Local reference");

    WorkspaceResolver::Target t;
    check(r.resolve("use.vsl", "/ref/use/Listen", id, t), "local reference resolves");
    check(t.doc == "use.vsl" && t.path == "/ref/use/Local", "local reference stays local");

    check(r.package_of("base.vsl") == "/ref/base", "package path is recorded");
    check(r.documents().size() == 3, "all documents registered");
    check(r.has("base.vsl", "/ref/base/Port"), "has() sees entries");
    check(!r.has("base.vsl", "/ref/base/Nope"), "has() rejects unknown paths");
}

// ---------------------------------------------------------------------------
// 2. using-imported packages resolve bare references across documents
// ---------------------------------------------------------------------------
static void test_using_cross_document() {
    auto ws = ws3();
    WorkspaceResolver r(ws);

    const Model& use = *ws.find_document("use.vsl");
    const u32 id = ref_id(use, "Port");
    check(id != kNullId, "found the bare Port reference");

    WorkspaceResolver::Target t;
    check(r.resolve("use.vsl", "/ref/use/Listen", id, t), "bare reference resolves");
    check(t.doc == "base.vsl", "it resolves into the imported document");
    check(t.path == "/ref/base/Port", "at the right canonical path");

}

// ---------------------------------------------------------------------------
// 3. Absolute references resolve by package prefix
// ---------------------------------------------------------------------------
static void test_absolute_cross_document() {
    auto ws = ws3();
    WorkspaceResolver r(ws);

    const Model& use = *ws.find_document("use.vsl");
    const u32 id = ref_id(use, "/ref/base/Port");
    check(id != kNullId, "found the absolute reference");

    WorkspaceResolver::Target t;
    check(r.resolve("use.vsl", "/ref/use/Abs", id, t), "absolute reference resolves");
    check(t.doc == "base.vsl" && t.path == "/ref/base/Port", "across documents by package");

    // An absolute reference to a package nobody owns must NOT resolve.
    const Model m = P("package /x\nA : int32 = ${/nobody/Here}\n");
    RefactorWorkspace solo;
    solo.add_document("x.vsl", m);
    WorkspaceResolver r2(solo);
    const u32 bad = ref_id(m, "/nobody/Here");
    check(bad != kNullId, "found the dangling absolute reference");
    check(!r2.resolve("x.vsl", "/x/A", bad, t), "a reference to an unknown package stays unresolved");
}

// ---------------------------------------------------------------------------
// 4. Ambiguity is not resolved by guessing
// ---------------------------------------------------------------------------
static void test_ambiguity_is_not_guessed() {
    // Two documents import /ref/base and /ref/other, both exporting `Port`.
    RefactorWorkspace ws;
    ws.add_document("base.vsl", P("package /ref/base\nPort : uint16 = 1\n"));
    ws.add_document("other.vsl", P("package /ref/other\nPort : uint16 = 2\n"));
    ws.add_document("use.vsl", P(R"(
package /ref/use
using /ref/base
using /ref/other
Listen : uint16 = ${Port}
)"));
    WorkspaceResolver r(ws);

    const Model& use = *ws.find_document("use.vsl");
    const u32 id = ref_id(use, "Port");
    check(id != kNullId, "found the ambiguous reference");

    WorkspaceResolver::Target t;
    const bool ok = r.resolve("use.vsl", "/ref/use/Listen", id, t);
    check(ok, "an ambiguous bare reference still resolves to something");
    // Which one it picks must be deterministic, not random: the using list is
    // walked in declaration order, so /ref/base wins.
    check(t.doc == "base.vsl", "ambiguity resolves deterministically to the first using");
}

// ---------------------------------------------------------------------------
// 4b. A bare reference must NOT resolve into a package that is not imported.
// ---------------------------------------------------------------------------
static void test_unimported_package_is_not_resolved() {
    // `use.vsl` imports nothing, yet another document exports an entry named
    // `Port`. Resolving here would mean guessing at a cross-package reference,
    // which the resolver must refuse rather than do silently.
    RefactorWorkspace ws;
    ws.add_document("other.vsl", P("package /other/thing\nPort : uint16 = 1\n"));
    ws.add_document("use.vsl", P("package /ref/use\nListen : uint16 = ${Port}\n"));
    WorkspaceResolver r(ws);

    const Model& use = *ws.find_document("use.vsl");
    const u32 id = ref_id(use, "Port");
    check(id != kNullId, "found the bare reference");

    WorkspaceResolver::Target t;
    check(!r.resolve("use.vsl", "/ref/use/Listen", id, t),
          "a bare reference does not resolve into an unimported package");

    // Once the package IS imported, the same reference resolves.
    RefactorWorkspace ws2;
    ws2.add_document("other.vsl", P("package /other/thing\nPort : uint16 = 1\n"));
    ws2.add_document("use.vsl", P("package /ref/use\nusing /other/thing\nListen : uint16 = ${Port}\n"));
    WorkspaceResolver r2(ws2);
    const Model& use2 = *ws2.find_document("use.vsl");
    const u32 id2 = ref_id(use2, "Port");
    check(r2.resolve("use.vsl", "/ref/use/Listen", id2, t), "importing the package makes it resolve");
    check(t.doc == "other.vsl" && t.path == "/other/thing/Port", "and it resolves to the right entry");
}

// ---------------------------------------------------------------------------
// 4c. Only a BARE reference may fall back to an imported package.
// ---------------------------------------------------------------------------
static void test_relative_scopes_do_not_cross_packages() {
    // `.Port` is anchored to the referring document's own scope. Falling back to
    // an imported package would be wrong, and would also make the refactor plan
    // disagree with sema, which resolves only Abs and None across documents.
    RefactorWorkspace ws;
    ws.add_document("lib.vsl", P("package /lib\nPort : uint16 = 1\n"));
    ws.add_document("app.vsl", P(
        "package /app\nusing /lib\n"
        "SelfRef : uint16 = ${.Port}\n"
        "OuterRef : uint16 = ${..Port}\n"
        "RelSelfRef : uint16 = ${./Port}\n"
        "RelParentRef : uint16 = ${../Port}\n"
        "BareRef : uint16 = ${Port}\n"));
    WorkspaceResolver r(ws);
    const Model& a = *ws.find_document("app.vsl");

    auto probe = [&](const char* ref_text, const char* from) {
        u32 id = kNullId;
        for (u32 i = 0; i < a.refs.size(); ++i) {
            if (a.format_ref(i) == ref_text) { id = i; break; }
        }
        WorkspaceResolver::Target t;
        return id != kNullId && r.resolve("app.vsl", from, id, t);
    };

    check(!probe(".Port", "/app/SelfRef"), "a self-scope reference does not cross packages");
    check(!probe("..Port", "/app/OuterRef"), "an outer-scope reference does not cross packages");
    check(!probe("./Port", "/app/RelSelfRef"), "a ./ reference does not cross packages");
    check(!probe("../Port", "/app/RelParentRef"), "a ../ reference does not cross packages");
    check(probe("Port", "/app/BareRef"), "a bare reference still resolves via using");
}

// ---------------------------------------------------------------------------
// 5. Workspace management
// ---------------------------------------------------------------------------
static void test_workspace_management() {
    RefactorWorkspace ws;
    check(ws.find_document("nope.vsl") == nullptr, "empty workspace finds nothing");
    ws.add_document("a.vsl", P("package /a\nX : int32 = 1\n"));
    check(ws.find_document("a.vsl") != nullptr, "document is findable");
    check(ws.mutable_document("a.vsl") != nullptr, "document is mutable");
    check(ws.documents().size() == 1, "one document");
    check(ws.remove_document("a.vsl"), "remove succeeds");
    check(ws.documents().empty(), "workspace is empty again");
    check(!ws.remove_document("a.vsl"), "removing twice fails");

    WorkspaceResolver r(ws);
    check(r.documents().empty(), "resolver over an empty workspace");
    WorkspaceResolver::Target t;
    check(!r.resolve("a.vsl", "/a/X", 0, t), "resolving in an unknown document fails");
    check(r.resolver_for("a.vsl") == nullptr, "no resolver for an unknown document");
}

int main() {
    test_local_wins();
    test_using_cross_document();
    test_absolute_cross_document();
    test_ambiguity_is_not_guessed();
    test_unimported_package_is_not_resolved();
    test_relative_scopes_do_not_cross_packages();
    test_workspace_management();

    std::cout << "Workspace resolver tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
