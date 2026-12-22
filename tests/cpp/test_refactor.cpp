#include "vsl/refactor/refactor.hpp"
#include "vsl/refactor/workspace_resolve.hpp"
#include "vsl/sema/resolve.hpp"
#include "vsl/sema/sema.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/sema/uid.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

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
using refactor::RefactorEngine;
using refactor::RefactorPlan;
using refactor::RefactorRequest;

static Model P(const std::string& src) { return text::parse_text(src).model; }

static refactor::RefactorRegistry reg() { return refactor::builtin_registry(); }

static RefactorPlan plan_rename(const Model& m, const std::string& target,
                                const std::string& new_name) {
    RefactorRequest req;
    req.kind = "rename";
    req.model = m;
    req.target_path = target;
    req.new_name = new_name;
    // The registry must outlive the engine: `&reg()` would dangle.
    auto registry = reg();
    RefactorEngine eng(&registry);
    return eng.plan(req);
}

// ---------------------------------------------------------------------------
// 1. Rename changes the entry and reports the new path
// ---------------------------------------------------------------------------
static void test_basic_rename() {
    const Model m = P("package /g\nOld : int32 = 1\nKeep : int32 = 2\n");
    const auto p = plan_rename(m, "/g/Old", "New");

    check(p.ok, "plan is ok: " + p.error);
    check(p.new_path == "/g/New", "plan reports the new canonical path");
    check(p.before_hash == hash_model(m), "before_hash matches the source model");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);
    check(hash_model(out) == p.after_hash, "applied model matches after_hash");

    const std::string printed = text::print_model(out);
    check(printed.find("New : int32 = 1") != std::string::npos, "entry was renamed");
    check(printed.find("Keep : int32 = 2") != std::string::npos, "peer untouched");
    check(printed.find("Old") == std::string::npos, "old name is gone");

    const auto indexed = text::parse_text("package /g\nItems = [Item { Name = 1 }, Item { Name = 2 }]\nUse = ${Items.#0.Name}\n");
    const auto rename_list = plan_rename(indexed.model, "/g/Items", "Members");
    check(!indexed.diags.has_errors() && rename_list.ok && RefactorEngine::apply(rename_list, indexed.model, out, err) &&
          text::print_model(out).find("${Members.#0.Name}") != std::string::npos,
          "renaming an enclosing object preserves positional segments");
    check(!plan_rename(indexed.model, "/g/Items/#0", "First").ok, "list positions cannot be renamed");
}

// ---------------------------------------------------------------------------
// 2. References that resolve to the target are rewritten
// ---------------------------------------------------------------------------
static void test_reference_rewriting() {
    const Model m = P(R"(
package /g
Old : int32 = 1
Use : int32 = ${Old}
Ref : ref = Old
#[!Old] Decorated : int32 = 2
!Old = [{ note = "kept" }]
)");
    const auto p = plan_rename(m, "/g/Old", "New");
    check(p.ok, "plan is ok: " + p.error);
    check(!p.rewritten_refs.empty(), "plan records rewritten reference sites");
    // The style-preserving path must be the normal case: a bare reference that
    // still resolves after the rename must NOT be needlessly made absolute.
    check(p.absolute_fallbacks == 0,
          "style-preserving rewrite needs no absolute fallback (got " +
              std::to_string(p.absolute_fallbacks) + ")");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);

    const std::string printed = text::print_model(out);
    check(printed.find("${New}") != std::string::npos, "eval reference rewritten");
    check(printed.find("#[!Old]") != std::string::npos && printed.find("!Old = [") != std::string::npos,
          "renaming an object leaves its metadata namesake alone");
    // The reference must keep its relative style, not become ${/g/New}.
    check(printed.find("${/g/New}") == std::string::npos,
          "reference was not rewritten into absolute form");
    check(printed.find("New : int32 = 1") != std::string::npos, "declaration renamed");

    // Every recorded site must now resolve to the new path.
    const sema::LocalResolver res(out);
    check(res.has("/g/New"), "new path exists");
    check(!res.has("/g/Old"), "old path no longer exists");
}

// ---------------------------------------------------------------------------
// 3. A rename is invertible
// ---------------------------------------------------------------------------
static void test_undo() {
    const Model m = P("package /g\nOld : int32 = 1\nUse : int32 = ${Old}\n");
    const auto p = plan_rename(m, "/g/Old", "New");
    check(p.ok, "plan is ok");

    Model refactored;
    std::string err;
    check(RefactorEngine::apply(p, m, refactored, err), "apply succeeds");

    Model restored;
    check(RefactorEngine::undo(p, m, refactored, restored, err), "undo succeeds: " + err);
    check(hash_model(restored) == hash_model(m), "undo restores the original exactly");
}

// ---------------------------------------------------------------------------
// 4. ABI impact is classified
// ---------------------------------------------------------------------------
static void test_abi_impact() {
    const Model m = P("package /g\nOld : int32 = 1\n");
    const auto p = plan_rename(m, "/g/Old", "New");
    check(p.ok, "plan is ok");
    // A rename changes a canonical path, which is part of the ABI.
    check(p.abi == sema::ChangeClass::Breaking, "rename is classified as a breaking ABI change");
}

// ---------------------------------------------------------------------------
// 5. Identity survives a rename
// ---------------------------------------------------------------------------
static void test_uid_preserved() {
    Model m = P("package /g\nOld : int32 = 1\n");
    (void)sema::ensure_uids(m);

    sema::UidIndex before;
    before.build(m);
    const auto* e = before.find_by_path("/g/Old");
    check(e && e->explicit_uid, "entry carries a UID");
    if (!e) return;
    const std::string uid = e->uid;

    const auto p = plan_rename(m, "/g/Old", "New");
    check(p.ok, "plan is ok: " + p.error);

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds");

    sema::UidIndex after;
    after.build(out);
    const auto* moved = after.find_by_uid(uid);
    check(moved != nullptr, "UID survives the refactor");
    check(moved && moved->canonical_path == "/g/New", "UID now points at the renamed entry");

    const auto events = sema::UidIndex::detect_renames(before, after);
    bool saw = false;
    for (const auto& ev : events) {
        if (ev.kind == sema::RenameKind::Renamed && ev.uid == uid) saw = true;
    }
    check(saw, "rename is observable through identity, not just text");
}

// ---------------------------------------------------------------------------
// 6. Errors are reported, not silently applied
// ---------------------------------------------------------------------------
static void test_errors() {
    const Model m = P("package /g\nOld : int32 = 1\nOther : int32 = 2\n");

    auto p1 = plan_rename(m, "/g/Old", "");
    check(!p1.ok, "empty new name rejected");

    auto p2 = plan_rename(m, "/g/Old", "has space");
    check(!p2.ok, "invalid identifier rejected");

    auto p3 = plan_rename(m, "/g/Missing", "New");
    check(!p3.ok, "unknown target rejected");
    check(!p3.error.empty(), "error message present");

    // A collision would make the resulting canonical path ambiguous.
    auto p4 = plan_rename(m, "/g/Old", "Other");
    check(!p4.ok, "colliding rename refused");
    check(p4.error.find("collide") != std::string::npos, "collision is explained");

    // Unknown refactor kind.
    RefactorRequest req;
    req.kind = "nonexistent";
    req.model = m;
    auto registry = reg();
    RefactorEngine eng(&registry);
    const auto p5 = eng.plan(req);
    check(!p5.ok, "unknown refactor kind rejected");

    // Applying a plan to the wrong base must fail, not corrupt.
    const auto good = plan_rename(m, "/g/Old", "New");
    const Model unrelated = P("package /z\nZ : int32 = 9\n");
    Model out;
    std::string err;
    check(!RefactorEngine::apply(good, unrelated, out, err), "apply to the wrong base fails");
}

// ---------------------------------------------------------------------------
// 7. Extensibility: a custom refactor kind plugs in without engine changes
// ---------------------------------------------------------------------------
class NoopRefactor final : public refactor::IRefactor {
public:
    std::string id() const override { return "noop"; }
    int priority() const override { return 5; }
    bool plan(const refactor::RefactorRequest& req, refactor::RefactorPlan& out) const override {
        out.kind = id();
        out.target_path = req.target_path;
        out.before_hash = hash_model(req.model);
        out.after_hash = out.before_hash;
        out.patch = diff_models(req.model, req.model);  // empty patch
        out.abi = sema::ChangeClass::Identical;
        out.ok = true;
        return true;
    }
};

static void test_extensibility() {
    auto r = reg();
    const u64 g0 = r.generation();
    r.register_refactor(std::make_shared<NoopRefactor>());
    check(r.generation() > g0, "registration bumps generation");
    check(r.find("noop") != nullptr, "custom refactor is findable");
    check(r.find("rename") != nullptr, "builtin survives alongside it");
    check(r.refactors()[0]->id() == "noop", "priority ordering applies to custom kinds");

    RefactorRequest req;
    req.kind = "noop";
    req.model = P("package /g\nX : int32 = 1\n");
    RefactorEngine eng(&r);
    const auto p = eng.plan(req);
    check(p.ok, "custom refactor produces a plan");
    check(p.abi == sema::ChangeClass::Identical, "custom plan is classified");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, req.model, out, err), "custom plan applies");
    check(hash_model(out) == hash_model(req.model), "noop plan leaves the model unchanged");

    check(r.unregister_refactor("noop"), "unregister works");
    check(r.find("noop") == nullptr, "custom refactor removed");
    check(!r.unregister_refactor("noop"), "unregister unknown id fails");
}

// ---------------------------------------------------------------------------
// 8. move: reparents a subtree and rewrites references to every descendant
// ---------------------------------------------------------------------------
static refactor::RefactorPlan plan_move(const Model& m, const std::string& target,
                                        const std::string& new_parent) {
    RefactorRequest req;
    req.kind = "move";
    req.model = m;
    req.target_path = target;
    req.new_parent_path = new_parent;
    auto registry = reg();
    RefactorEngine eng(&registry);
    return eng.plan(req);
}

static void test_move_basic() {
    const Model m = P(R"(
package /g
Outer : Type {
    Inner : int32 = 1
}
Target : int32 = 2
)");
    const auto p = plan_move(m, "/g/Target", "/g/Outer");
    check(p.ok, "plan is ok: " + p.error);
    check(p.new_path == "/g/Outer/Target", "plan reports the new path");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);

    const sema::LocalResolver res(out);
    check(res.has("/g/Outer/Target"), "entry is under the new parent");
    check(!res.has("/g/Target"), "old path is gone");
    check(res.has("/g/Outer/Inner"), "peer under the destination survives");

    // Invertible.
    Model restored;
    check(RefactorEngine::undo(p, m, out, restored, err), "undo succeeds: " + err);
    check(hash_model(restored) == hash_model(m), "undo restores the original");
}

static void test_move_rewrites_subtree_references() {
    // Moving a subtree changes the path of EVERY descendant, so references to
    // descendants must be rewritten too, not just to the moved entry.
    const Model m = P(R"(
package /g
Dest : Type {
    fields = []
}
Box : Type {
    Leaf : int32 = 1
}
UseLeaf : int32 = ${Box.Leaf}
)");
    const auto p = plan_move(m, "/g/Box", "/g/Dest");
    check(p.ok, "plan is ok: " + p.error);
    check(p.new_path == "/g/Dest/Box", "moved entry lands under the destination");
    check(!p.rewritten_refs.empty(), "references to the subtree are rewritten");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);

    const sema::LocalResolver res(out);
    check(res.has("/g/Dest/Box"), "subtree root moved");
    check(res.has("/g/Dest/Box/Leaf"), "descendant path moved with its parent");
    check(!res.has("/g/Box"), "old subtree root path is gone");
    check(!res.has("/g/Box/Leaf"), "old descendant path is gone");

    // Invertible.
    Model restored;
    check(RefactorEngine::undo(p, m, out, restored, err), "undo succeeds: " + err);
    check(hash_model(restored) == hash_model(m), "undo restores the original");
}

static void test_move_to_root() {
    const Model m = P(R"(
package /g
Outer : Type {
    Inner : int32 = 1
}
)");
    const auto p = plan_move(m, "/g/Outer/Inner", "");
    check(p.ok, "plan is ok: " + p.error);
    // A root entry is named relative to the package.
    check(p.new_path == "/g/Inner", "moving to the root keeps the package prefix (got " +
                                        p.new_path + ")");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);
    const sema::LocalResolver res(out);
    check(res.has("/g/Inner"), "entry is at the root");
    check(!res.has("/g/Outer/Inner"), "old path is gone");
}

static void test_move_errors() {
    const Model m = P("package /g\nA : Type { fields = [] }\nB : Type { fields = [] }\nC : int32 = 1\n");

    check(!plan_move(m, "/g/C", "/g/C").ok, "moving under itself is refused");
    check(!plan_move(m, "/g/A", "/g/A/Child").ok, "moving into its own subtree is refused");
    check(!plan_move(m, "/g/Missing", "/g/A").ok, "unknown target is refused");
    check(!plan_move(m, "/g/C", "/g/Missing").ok, "unknown destination is refused");
    check(!plan_move(m, "/g/C", "/g/A").ok == false, "a valid move is accepted");

    // Moving into a destination that already has an entry of that name must be
    // refused, since the resulting canonical path would be ambiguous.
    const Model coll = P("package /g\nC : int32 = 1\nD : Type {\n    C : int32 = 9\n}\n");
    const auto p = plan_move(coll, "/g/C", "/g/D");
    check(!p.ok, "moving into a destination that already has that name is refused");
    check(p.error.find("collide") != std::string::npos, "collision is explained");

    // The destination must actually be a container-bearing entry.
    const Model nonc = P("package /g\nC : int32 = 1\nD : int32 = 2\n");
    const auto p2 = plan_move(nonc, "/g/C", "/g/D");
    check(!p2.ok, "moving under a non-container entry is refused");
}

// ---------------------------------------------------------------------------
// 9. Cross-document rename
// ---------------------------------------------------------------------------
static refactor::RefactorWorkspace make_ws() {
    refactor::RefactorWorkspace ws;
    ws.add_document("base.vsl", P("package /ref/base\nPort : uint16 = 8080\nHost : string = \"h\"\n"));
    ws.add_document("use.vsl", P("package /ref/use\nusing /ref/base\nListen : uint16 = ${Port}\nAbs : uint16 = ${/ref/base/Port}\n"));
    ws.add_document("solo.vsl", P("package /solo\nUnrelated : uint16 = 1\n"));
    return ws;
}

static RefactorPlan plan_ws_rename(const refactor::RefactorWorkspace& ws,
                                   const std::string& target, const std::string& new_name) {
    RefactorRequest req;
    req.kind = "rename.workspace";
    req.workspace = &ws;
    req.target_path = target;
    req.new_name = new_name;
    auto registry = reg();
    RefactorEngine eng(&registry);
    return eng.plan(req);
}

static void test_workspace_rename() {
    const auto ws = make_ws();
    const auto p = plan_ws_rename(ws, "/ref/base/Port", "ListenPort");
    check(p.ok, "workspace rename plans: " + p.error);
    check(p.target_doc == "base.vsl", "plan identifies the declaring document");
    check(p.new_path == "/ref/base/ListenPort", "plan reports the new path");
    check(p.documents.size() == 2, "both affected documents are patched");

    refactor::RefactorWorkspace out = ws;
    std::string err;
    check(RefactorEngine::apply_workspace(p, out, err), "apply_workspace succeeds: " + err);

    const auto* base = out.find_document("base.vsl");
    const auto* use = out.find_document("use.vsl");
    check(base && use, "documents survive apply");

    const std::string base_text = text::print_model(*base);
    check(base_text.find("ListenPort : uint16 = 8080") != std::string::npos,
          "declaration renamed");
    check(base_text.find("Host : string") != std::string::npos, "peer untouched");

    const std::string use_text = text::print_model(*use);
    check(use_text.find("${ListenPort}") != std::string::npos,
          "bare cross-document reference rewritten");
    check(use_text.find("${/ref/base/ListenPort}") != std::string::npos,
          "absolute cross-document reference rewritten");

    // The unrelated document must not be touched.
    const auto* solo = out.find_document("solo.vsl");
    check(solo && hash_model(*solo) == hash_model(*ws.find_document("solo.vsl")),
          "an unrelated document is not modified");

    // Undo restores every document.
    refactor::RefactorWorkspace restored;
    check(RefactorEngine::undo_workspace(p, ws, out, restored, err),
          "undo_workspace succeeds: " + err);
    for (const auto& [doc, model] : ws.documents()) {
        const auto* back = restored.find_document(doc);
        check(back && hash_model(*back) == hash_model(model),
              "undo restores " + doc + " exactly");
    }
}

static void test_workspace_rename_errors() {
    const auto ws = make_ws();

    check(!plan_ws_rename(ws, "/ref/base/Port", "Host").ok,
          "colliding workspace rename is refused");
    check(!plan_ws_rename(ws, "/ref/base/Nope", "X").ok, "unknown target is refused");
    check(!plan_ws_rename(ws, "/ref/base/Port", "bad name").ok,
          "invalid identifier is refused");

    // A workspace refactor needs a workspace.
    RefactorRequest req;
    req.kind = "rename.workspace";
    req.model = P("package /x\nA : int32 = 1\n");
    req.target_path = "/x/A";
    req.new_name = "B";
    auto registry = reg();
    RefactorEngine eng(&registry);
    const auto p = eng.plan(req);
    check(!p.ok, "workspace rename without a workspace is refused");

    // Applying a workspace plan to a mismatched workspace must fail.
    const auto good = plan_ws_rename(ws, "/ref/base/Port", "ListenPort");
    refactor::RefactorWorkspace wrong;
    wrong.add_document("base.vsl", P("package /ref/base\nSomething : uint16 = 1\n"));
    std::string err;
    check(!RefactorEngine::apply_workspace(good, wrong, err),
          "applying to a mismatched workspace fails");
    check(!err.empty(), "and reports an error");
}

// ---------------------------------------------------------------------------
// 10. Cross-document move
// ---------------------------------------------------------------------------
static refactor::RefactorWorkspace make_move_ws() {
    refactor::RefactorWorkspace ws;
    ws.add_document("lib.vsl", P(R"(
package /lib
Box : Type {
    Leaf : int32 = 1
}
Keep : int32 = 2
)"));
    ws.add_document("app.vsl", P(R"(
package /app
using /lib
Use : int32 = ${Box.Leaf}
Host : Type {
    fields = []
}
)"));
    return ws;
}

static RefactorPlan plan_ws_move(const refactor::RefactorWorkspace& ws,
                                 const std::string& target, const std::string& parent,
                                 const std::string& parent_doc) {
    RefactorRequest req;
    req.kind = "move.workspace";
    req.workspace = &ws;
    req.target_path = target;
    req.new_parent_path = parent;
    req.new_parent_doc = parent_doc;
    auto registry = reg();
    RefactorEngine eng(&registry);
    return eng.plan(req);
}

static void test_workspace_move() {
    const auto ws = make_move_ws();
    // Move /lib/Box into /app/Host, which lives in a DIFFERENT document.
    const auto p = plan_ws_move(ws, "/lib/Box", "/app/Host", "app.vsl");
    check(p.ok, "cross-document move plans: " + p.error);
    check(p.target_doc == "lib.vsl", "plan identifies the source document");
    check(p.new_path == "/app/Host/Box", "plan reports the destination path");
    check(p.documents.size() == 2, "both documents are patched");

    refactor::RefactorWorkspace out = ws;
    std::string err;
    check(RefactorEngine::apply_workspace(p, out, err), "apply_workspace succeeds: " + err);

    const sema::LocalResolver lib_res(*out.find_document("lib.vsl"));
    const sema::LocalResolver app_res(*out.find_document("app.vsl"));
    check(!lib_res.has("/lib/Box"), "entry left the source document");
    check(lib_res.has("/lib/Keep"), "peer stays in the source");
    check(app_res.has("/app/Host/Box"), "subtree root arrived in the destination");
    check(app_res.has("/app/Host/Box/Leaf"), "descendant moved with its parent");

    // The reference in app.vsl pointed at /lib/Box.Leaf and must now resolve to
    // the moved subtree. This is the property that matters: paths merely
    // existing says nothing about whether references still point at them.
    const refactor::WorkspaceResolver after(out);
    const Model& app = *out.find_document("app.vsl");
    bool resolves_to_moved = false;
    for (const auto& w : sema::walk_entries(app)) {
        if (w.canonical_path != "/app/Use") continue;
        const u32 e = w.entry_id;
        if (e >= app.entries.size()) continue;
        // `Use : int32 = ${...}` has a Typed tail: the value lives in the init
        // tail, not in the type slot.
        u32 vid = kNullId;
        const auto& ent = app.entries[e];
        if (ent.tail != kNullId && ent.tail < app.tails.size()) {
            const auto& tl = app.tails[ent.tail];
            if (tl.kind == TailKind::Bind || tl.kind == TailKind::Bare) {
                vid = tl.a;
            } else if (tl.kind == TailKind::Typed && tl.b != kNullId && tl.b < app.tails.size()) {
                const auto& init = app.tails[tl.b];
                if (init.kind == TailKind::Bind || init.kind == TailKind::Bare) vid = init.a;
            }
        }
        if (vid == kNullId || vid >= app.values.size()) continue;
        const auto& v = app.values[vid];
        if (v.kind != ValueKind::Eval) continue;
        refactor::WorkspaceResolver::Target t;
        if (after.resolve("app.vsl", w.canonical_path, static_cast<u32>(v.payload), t) &&
            t.doc == "app.vsl" && t.path == "/app/Host/Box/Leaf") {
            resolves_to_moved = true;
        }
    }
    check(resolves_to_moved, "the cross-document reference now resolves to the moved subtree");

    refactor::RefactorWorkspace restored;
    check(RefactorEngine::undo_workspace(p, ws, out, restored, err),
          "undo_workspace succeeds: " + err);
    for (const auto& [doc, model] : ws.documents()) {
        const auto* back = restored.find_document(doc);
        check(back && hash_model(*back) == hash_model(model),
              "undo restores " + doc + " exactly");
    }
}

static void test_workspace_move_errors() {
    const auto ws = make_move_ws();

    check(!plan_ws_move(ws, "/lib/Box", "/lib/Box", "lib.vsl").ok,
          "moving under itself is refused");
    check(!plan_ws_move(ws, "/lib/Box", "/lib/Box/Leaf", "lib.vsl").ok,
          "moving into its own subtree is refused");
    check(!plan_ws_move(ws, "/lib/Nope", "/app/Host", "app.vsl").ok,
          "unknown target is refused");
    check(!plan_ws_move(ws, "/lib/Box", "/app/Nope", "app.vsl").ok,
          "unknown destination parent is refused");
    check(!plan_ws_move(ws, "/lib/Box", "/app/Host", "nope.vsl").ok,
          "unknown destination document is refused");

    // Moving onto a name that already exists at the destination must be refused.
    refactor::RefactorWorkspace coll;
    coll.add_document("a.vsl", P("package /a\nC : int32 = 1\nD : Type {\n    C : int32 = 9\n}\n"));
    check(!plan_ws_move(coll, "/a/C", "/a/D", "a.vsl").ok,
          "colliding destination name is refused");
}

// ---------------------------------------------------------------------------
// 11. Duplicate packages make package-based resolution ambiguous
// ---------------------------------------------------------------------------
static void test_duplicate_packages_are_refused() {
    // Two documents declare the same package. `by_package_` can only point at
    // one of them, and which one would otherwise depend on unordered_map
    // iteration order, so a refactor must refuse rather than pick arbitrarily.
    refactor::RefactorWorkspace ws;
    ws.add_document("first.vsl", P("package /dup\nA : int32 = 1\n"));
    ws.add_document("second.vsl", P("package /dup\nB : int32 = 2\n"));

    refactor::WorkspaceResolver r(ws);
    const auto dups = r.duplicate_packages();
    check(dups.size() == 1 && dups[0] == "/dup", "duplicate package is detected");

    const auto p = plan_ws_rename(ws, "/dup/A", "Renamed");
    check(!p.ok, "a rename in a workspace with duplicate packages is refused");
    check(p.error.find("ambiguous") != std::string::npos,
          "the refusal explains the ambiguity (got: " + p.error + ")");

    const auto m = plan_ws_move(ws, "/dup/A", "/dup/B", "second.vsl");
    check(!m.ok, "a move is refused too");

    // Distinct packages are unaffected.
    refactor::RefactorWorkspace ok_ws;
    ok_ws.add_document("a.vsl", P("package /pa\nX : int32 = 1\n"));
    ok_ws.add_document("b.vsl", P("package /pb\nY : int32 = 2\n"));
    refactor::WorkspaceResolver r2(ok_ws);
    check(r2.duplicate_packages().empty(), "distinct packages report no duplicates");
}

// ---------------------------------------------------------------------------
// 12. Nested packages across documents must not be mistaken for a cycle
// ---------------------------------------------------------------------------
static void test_nested_packages_across_documents() {
    // /a in one document, /a/Box in another. The destination path string starts
    // with the target path, but the destination entry lives in a DIFFERENT
    // document, so it cannot be inside the moved subtree. Applying the
    // path-prefix test across documents used to refuse this legitimately.
    refactor::RefactorWorkspace ws;
    ws.add_document("outer.vsl", P("package /a\nBox : Type {\n    fields = []\n}\n"));
    ws.add_document("inner.vsl", P("package /a/Box\nInner : Type {\n    fields = []\n}\n"));

    const auto p = plan_ws_move(ws, "/a/Box", "/a/Box/Inner", "inner.vsl");
    check(p.ok, "nested packages across documents do not block a legitimate move: " + p.error);
    check(p.new_path == "/a/Box/Inner/Box", "and the destination path is computed correctly");

    // A genuine same-document cycle must still be refused.
    refactor::RefactorWorkspace same;
    same.add_document("one.vsl", P("package /s\nBox : Type {\n    Inner : Type {\n        fields = []\n    }\n}\n"));
    const auto cyc = plan_ws_move(same, "/s/Box", "/s/Box/Inner", "one.vsl");
    check(!cyc.ok, "a same-document containment cycle is still refused");
    check(cyc.error.find("own subtree") != std::string::npos, "and is explained");
}

// ---------------------------------------------------------------------------
// 13. change-type
// ---------------------------------------------------------------------------
static RefactorPlan plan_change_type(const Model& m, const std::string& target,
                                     const std::string& new_type) {
    static profile::ProfileIndex prof = profile::ProfileIndex::with_bootstrap();
    RefactorRequest req;
    req.kind = "change-type";
    req.model = m;
    req.profile = &prof;
    req.target_path = target;
    req.new_type = new_type;
    auto registry = reg();
    RefactorEngine eng(&registry);
    return eng.plan(req);
}

static void test_change_type() {
    // Typed entry: the declared type is replaced, the value is kept.
    const Model m = P("package /g\nX : int32 = 1\nY : int32 = 2\n");
    const auto p = plan_change_type(m, "/g/X", "double");
    check(p.ok, "change-type plans: " + p.error);
    check(p.new_path == "/g/X", "the path does not change");
    check(p.abi == sema::ChangeClass::Breaking, "a declared type change is breaking");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);
    const std::string text = text::print_model(out);
    check(text.find("X : double = 1") != std::string::npos, "type changed, value kept");
    check(text.find("Y : int32 = 2") != std::string::npos, "peer untouched");

    // Untyped entry: the existing value becomes the initializer.
    const Model u = P("package /g\nX = 1\n");
    const auto pu = plan_change_type(u, "/g/X", "int32");
    check(pu.ok, "change-type on an untyped entry plans: " + pu.error);
    Model outu;
    check(RefactorEngine::apply(pu, u, outu, err), "apply succeeds");
    check(text::print_model(outu).find("X : int32 = 1") != std::string::npos,
          "an untyped entry gains a declared type");

    // Invertible.
    Model restored;
    check(RefactorEngine::undo(p, m, out, restored, err), "undo succeeds: " + err);
    check(hash_model(restored) == hash_model(m), "undo restores the original");

    // Errors.
    check(!plan_change_type(m, "/g/X", "no-such-type").ok, "unknown type is refused");
    check(!plan_change_type(m, "/g/Missing", "int32").ok, "unknown target is refused");
    check(!plan_change_type(m, "/g/X", "").ok, "empty type is refused");

    const Model blk = P("package /g\nX : Type {\n    fields = []\n}\n");
    check(!plan_change_type(blk, "/g/X", "int32").ok,
          "a block entry cannot be re-typed");

    RefactorRequest noprof;
    noprof.kind = "change-type";
    noprof.model = m;
    noprof.target_path = "/g/X";
    noprof.new_type = "int32";
    auto registry = reg();
    RefactorEngine eng(&registry);
    check(!eng.plan(noprof).ok, "change-type without a Profile is refused");
}

// ---------------------------------------------------------------------------
// 14. extract
// ---------------------------------------------------------------------------
static RefactorPlan plan_extract(const Model& m, const std::string& target,
                                 const std::string& wrapper) {
    RefactorRequest req;
    req.kind = "extract";
    req.model = m;
    req.target_path = target;
    req.new_name = wrapper;
    auto registry = reg();
    RefactorEngine eng(&registry);
    return eng.plan(req);
}

static void test_extract() {
    const Model m = P("package /g\nTarget : int32 = 1\nOther : int32 = 2\nUse : int32 = ${Target}\n");
    const auto p = plan_extract(m, "/g/Target", "Group");
    check(p.ok, "extract plans: " + p.error);
    check(p.new_path == "/g/Group/Target", "target gains one path level");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);

    const sema::LocalResolver res(out);
    check(res.has("/g/Group"), "wrapper exists");
    check(res.has("/g/Group/Target"), "target is inside the wrapper");
    check(!res.has("/g/Target"), "old path is gone");
    check(res.has("/g/Other"), "peer untouched");

    // The reference must follow the target one level deeper.
    const std::string printed = text::print_model(out);
    check(printed.find("${Group.Target}") != std::string::npos,
          "reference rewritten to the wrapped path (got: " + printed + ")");
    check(printed.find("${/g/Group/Target}") == std::string::npos,
          "reference kept its relative style");

    // Invertible.
    Model restored;
    check(RefactorEngine::undo(p, m, out, restored, err), "undo succeeds: " + err);
    check(hash_model(restored) == hash_model(m), "undo restores the original");

    // Errors.
    check(!plan_extract(m, "/g/Target", "Other").ok, "colliding wrapper name is refused");
    check(!plan_extract(m, "/g/Target", "bad name").ok, "invalid wrapper name is refused");
    check(!plan_extract(m, "/g/Missing", "Group").ok, "unknown target is refused");
}

// ---------------------------------------------------------------------------
// 15. inline (inverse of extract)
// ---------------------------------------------------------------------------
static RefactorPlan plan_inline(const Model& m, const std::string& target) {
    RefactorRequest req;
    req.kind = "inline";
    req.model = m;
    req.target_path = target;
    auto registry = reg();
    RefactorEngine eng(&registry);
    return eng.plan(req);
}

static void test_inline_basic() {
    const Model m = P("package /g\nTarget : int32 = 42\nUse : int32 = ${Target}\n");
    const auto p = plan_inline(m, "/g/Target");
    check(p.ok, "inline plans: " + p.error);
    check(p.new_path.empty(), "the inlined entry no longer has a path");

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);

    const sema::LocalResolver res(out);
    check(!res.has("/g/Target"), "the entry is gone");
    check(res.has("/g/Use"), "the referencing entry remains");

    const std::string printed = text::print_model(out);
    check(printed.find("42") != std::string::npos, "the value was substituted");
    check(printed.find("${Target}") == std::string::npos, "the reference is gone");

    Model restored;
    check(RefactorEngine::undo(p, m, out, restored, err), "undo succeeds: " + err);
    check(hash_model(restored) == hash_model(m), "undo restores the original");
}

static void test_inline_ref_sites() {
    // A `ref =` site substitutes the entry's ref target.
    const Model m = P("package /g\nBase : int32 = 1\nTarget : ref = Base\nUse : ref = Target\n");
    const auto p = plan_inline(m, "/g/Target");
    check(p.ok, "inline of a ref-valued entry plans: " + p.error);

    Model out;
    std::string err;
    check(RefactorEngine::apply(p, m, out, err), "apply succeeds: " + err);
    const std::string printed = text::print_model(out);
    check(printed.find("Use : ref = Base") != std::string::npos,
          "the ref site now points at the entry's own target (got: " + printed + ")");
}

static void test_inline_refusals() {
    const Model deco = P("package /g\nTarget : int32 = 1\n#[!Target] D : int32 = ${Target}\n!Target = [Flag]\n");
    const auto pd = plan_inline(deco, "/g/Target");
    check(pd.ok, "a metadata namesake does not block inlining: " + pd.error);

    // Referenced as a declared type.
    const Model ty = P("package /g\nTarget : int32 = 1\nU : Target = 2\n");
    const auto pt = plan_inline(ty, "/g/Target");
    check(!pt.ok, "inline refuses when referenced as a type");

    // Type mismatch at the substitution site.
    const Model mism = P("package /g\nTarget : int32 = 1\nUse : float64 = ${Target}\n");
    const auto pm = plan_inline(mism, "/g/Target");
    check(!pm.ok, "inline refuses when the site type differs");
    check(pm.error.find("would change") != std::string::npos,
          "and explains the type change (got: " + pm.error + ")");

    // Nothing references it.
    const Model lone = P("package /g\nTarget : int32 = 1\n");
    const auto pl = plan_inline(lone, "/g/Target");
    check(!pl.ok, "inline refuses when nothing references the entry");

    // A block cannot be inlined.
    const Model blk = P("package /g\nTarget : Type {\n    fields = []\n}\nU : int32 = ${Target}\n");
    check(!plan_inline(blk, "/g/Target").ok, "inline refuses a block entry");

    check(!plan_inline(P("package /g\nA : int32 = 1\n"), "/g/Missing").ok,
          "unknown target is refused");
}

// ---------------------------------------------------------------------------
// 16. Cross-document change-type / extract
// ---------------------------------------------------------------------------
static void test_workspace_change_type() {
    refactor::RefactorWorkspace ws;
    ws.add_document("lib.vsl", P("package /ws/lib\nPort : int32 = 1\n"));
    ws.add_document("app.vsl", P("package /ws/app\nusing /ws/lib\nUse : int32 = ${Port}\n"));

    static profile::ProfileIndex prof = profile::ProfileIndex::with_bootstrap();
    RefactorRequest req;
    req.kind = "change-type.workspace";
    req.workspace = &ws;
    req.profile = &prof;
    req.target_path = "/ws/lib/Port";
    req.new_type = "double";
    auto registry = reg();
    RefactorEngine eng(&registry);
    const auto p = eng.plan(req);

    check(p.ok, "workspace change-type plans: " + p.error);
    check(p.target_doc == "lib.vsl", "plan identifies the declaring document");
    check(p.documents.size() == 1, "only the declaring document changes");

    refactor::RefactorWorkspace out = ws;
    std::string err;
    check(RefactorEngine::apply_workspace(p, out, err), "apply_workspace succeeds: " + err);

    const std::string lib_text = text::print_model(*out.find_document("lib.vsl"));
    check(lib_text.find("Port : double = 1") != std::string::npos, "type changed");
    // The path is unchanged, so the cross-document reference stays valid.
    const std::string app_text = text::print_model(*out.find_document("app.vsl"));
    check(app_text.find("${Port}") != std::string::npos,
          "the referencing document is untouched");

    refactor::RefactorWorkspace restored;
    check(RefactorEngine::undo_workspace(p, ws, out, restored, err),
          "undo_workspace succeeds: " + err);
    for (const auto& [doc, model] : ws.documents()) {
        check(hash_model(*restored.find_document(doc)) == hash_model(model),
              "undo restores " + doc);
    }

    // Errors.
    RefactorRequest bad = req;
    bad.new_type = "no-such-type";
    check(!eng.plan(bad).ok, "unknown type is refused");
    RefactorRequest noprof = req;
    noprof.profile = nullptr;
    check(!eng.plan(noprof).ok, "change-type without a Profile is refused");
}

static void test_workspace_extract() {
    refactor::RefactorWorkspace ws;
    ws.add_document("lib.vsl", P("package /wx/lib\nTarget : int32 = 1\nKeep : int32 = 2\n"));
    ws.add_document("app.vsl", P("package /wx/app\nusing /wx/lib\nUse : int32 = ${Target}\n"));
    ws.add_document("solo.vsl", P("package /wx/solo\nUnrelated : int32 = 9\n"));

    RefactorRequest req;
    req.kind = "extract.workspace";
    req.workspace = &ws;
    req.target_path = "/wx/lib/Target";
    req.new_name = "Group";
    auto registry = reg();
    RefactorEngine eng(&registry);
    const auto p = eng.plan(req);

    check(p.ok, "workspace extract plans: " + p.error);
    check(p.target_doc == "lib.vsl", "plan identifies the declaring document");
    check(p.new_path == "/wx/lib/Group/Target", "target gains one path level");
    check(p.documents.size() == 2, "both affected documents are patched");
    // The style-preserving path must be the normal case. Asserting zero
    // fallbacks is what makes this test discriminating: with the
    // style-preserving rewrite disabled, the verify loop still repairs the
    // reference by falling back to absolute form, so a check that only looks
    // for "the reference changed" would pass either way.
    check(p.absolute_fallbacks == 0,
          "style-preserving rewrite needs no absolute fallback (got " +
              std::to_string(p.absolute_fallbacks) + ")");

    refactor::RefactorWorkspace out = ws;
    std::string err;
    check(RefactorEngine::apply_workspace(p, out, err), "apply_workspace succeeds: " + err);

    const sema::LocalResolver lib_res(*out.find_document("lib.vsl"));
    check(lib_res.has("/wx/lib/Group"), "wrapper created");
    check(lib_res.has("/wx/lib/Group/Target"), "target is inside the wrapper");
    check(!lib_res.has("/wx/lib/Target"), "old path is gone");

    // The reference in the OTHER document must follow.
    const std::string app_text = text::print_model(*out.find_document("app.vsl"));
    check(app_text.find("${Target}") == std::string::npos,
          "the cross-document reference was rewritten");
    check(app_text.find("Group") != std::string::npos,
          "and now points at the wrapped path (got: " + app_text + ")");
    check(app_text.find("${/wx/lib/Group/Target}") == std::string::npos,
          "the reference kept its relative style");

    // An unrelated document is untouched.
    check(hash_model(*out.find_document("solo.vsl")) ==
              hash_model(*ws.find_document("solo.vsl")),
          "an unrelated document is not modified");

    refactor::RefactorWorkspace restored;
    check(RefactorEngine::undo_workspace(p, ws, out, restored, err),
          "undo_workspace succeeds: " + err);
    for (const auto& [doc, model] : ws.documents()) {
        check(hash_model(*restored.find_document(doc)) == hash_model(model),
              "undo restores " + doc);
    }

    // Errors.
    RefactorRequest coll = req;
    coll.new_name = "Keep";
    check(!eng.plan(coll).ok, "colliding wrapper name is refused");
    RefactorRequest bad = req;
    bad.new_name = "bad name";
    check(!eng.plan(bad).ok, "invalid wrapper name is refused");
    RefactorRequest miss = req;
    miss.target_path = "/wx/lib/Nope";
    check(!eng.plan(miss).ok, "unknown target is refused");
}

// ---------------------------------------------------------------------------
// 17. Cross-document inline
// ---------------------------------------------------------------------------
static void test_workspace_inline() {
    refactor::RefactorWorkspace ws;
    ws.add_document("lib.vsl", P("package /wi/lib\nTarget : int32 = 42\nKeep : int32 = 2\n"));
    ws.add_document("app.vsl", P("package /wi/app\nusing /wi/lib\nUse : int32 = ${Target}\n"));
    ws.add_document("solo.vsl", P("package /wi/solo\nUnrelated : int32 = 9\n"));

    RefactorRequest req;
    req.kind = "inline.workspace";
    req.workspace = &ws;
    req.target_path = "/wi/lib/Target";
    auto registry = reg();
    RefactorEngine eng(&registry);
    const auto p = eng.plan(req);

    check(p.ok, "workspace inline plans: " + p.error);
    check(p.target_doc == "lib.vsl", "plan identifies the declaring document");
    check(p.new_path.empty(), "the entry no longer exists");
    check(p.documents.size() == 2, "both affected documents are patched");

    refactor::RefactorWorkspace out = ws;
    std::string err;
    check(RefactorEngine::apply_workspace(p, out, err), "apply_workspace succeeds: " + err);

    const sema::LocalResolver lib_res(*out.find_document("lib.vsl"));
    check(!lib_res.has("/wi/lib/Target"), "the entry is gone from its document");
    check(lib_res.has("/wi/lib/Keep"), "its peer remains");

    const std::string app_text = text::print_model(*out.find_document("app.vsl"));
    check(app_text.find("42") != std::string::npos,
          "the cross-document reference got the value (got: " + app_text + ")");
    check(app_text.find("${Target}") == std::string::npos, "the reference is gone");

    check(hash_model(*out.find_document("solo.vsl")) ==
              hash_model(*ws.find_document("solo.vsl")),
          "an unrelated document is not modified");

    refactor::RefactorWorkspace restored;
    check(RefactorEngine::undo_workspace(p, ws, out, restored, err),
          "undo_workspace succeeds: " + err);
    for (const auto& [doc, model] : ws.documents()) {
        check(hash_model(*restored.find_document(doc)) == hash_model(model),
              "undo restores " + doc);
    }
}

static void test_workspace_inline_refusals() {
    refactor::RefactorWorkspace ws;
    ws.add_document("lib.vsl", P("package /wr/lib\nTarget : int32 = 1\n"));
    ws.add_document("app.vsl", P("package /wr/app\nusing /wr/lib\n#[!Target] D : int32 = ${Target}\n!Target = [Flag]\n"));

    RefactorRequest req;
    req.kind = "inline.workspace";
    req.workspace = &ws;
    req.target_path = "/wr/lib/Target";
    auto registry = reg();
    RefactorEngine eng(&registry);
    const auto p = eng.plan(req);
    check(p.ok, "local metadata does not shadow an imported value: " + p.error);

    // Type mismatch across documents.
    refactor::RefactorWorkspace ws2;
    ws2.add_document("lib.vsl", P("package /wt/lib\nTarget : int32 = 1\n"));
    ws2.add_document("app.vsl", P("package /wt/app\nusing /wt/lib\nUse : float64 = ${Target}\n"));
    RefactorRequest req2 = req;
    req2.workspace = &ws2;
    req2.target_path = "/wt/lib/Target";
    const auto p2 = eng.plan(req2);
    check(!p2.ok, "inline refuses a cross-document type mismatch");
    check(p2.error.find("would change") != std::string::npos, "and explains it");

    // No references at all.
    refactor::RefactorWorkspace ws3;
    ws3.add_document("lib.vsl", P("package /wn/lib\nTarget : int32 = 1\n"));
    RefactorRequest req3 = req;
    req3.workspace = &ws3;
    req3.target_path = "/wn/lib/Target";
    check(!eng.plan(req3).ok, "inline refuses when nothing references the entry");
}

// ---------------------------------------------------------------------------
// 18. A `using` of a package the workspace does not contain is refused
// ---------------------------------------------------------------------------
static void test_missing_using_is_refused() {
    // Resolving `Port` here walks the usings in order. If /miss/b were silently
    // skipped, the name would resolve through /miss/a instead — a different
    // entry — so the refactor must refuse rather than accept that answer.
    refactor::RefactorWorkspace ws;
    ws.add_document("a.vsl", P("package /miss/a\nPort : uint16 = 1\n"));
    ws.add_document("c.vsl",
                    P("package /miss/c\nusing /miss/b\nusing /miss/a\nX : uint16 = ${Port}\n"));

    refactor::WorkspaceResolver r(ws);
    const auto missing = r.missing_usings();
    check(missing.size() == 1 && missing[0] == "/miss/b", "the missing using is reported");

    const auto p = plan_ws_rename(ws, "/miss/a/Port", "P2");
    check(!p.ok, "a rename is refused when a using package is absent");
    check(p.error.find("missing the package") != std::string::npos,
          "and names it (got: " + p.error + ")");

    const auto m = plan_ws_move(ws, "/miss/a/Port", "/miss/a", "a.vsl");
    check(!m.ok, "move is refused too");

    // With every imported package present, resolution is unambiguous and works.
    refactor::RefactorWorkspace ok_ws;
    ok_ws.add_document("a.vsl", P("package /miss/a\nPort : uint16 = 1\n"));
    ok_ws.add_document("b.vsl", P("package /miss/b\nOther : uint16 = 2\n"));
    ok_ws.add_document("c.vsl",
                       P("package /miss/c\nusing /miss/b\nusing /miss/a\nX : uint16 = ${Port}\n"));
    refactor::WorkspaceResolver r2(ok_ws);
    check(r2.missing_usings().empty(), "no missing usings when all packages are present");
    check(plan_ws_rename(ok_ws, "/miss/a/Port", "P2").ok,
          "and the rename succeeds");
}

// ---------------------------------------------------------------------------
// 19. sema and WorkspaceResolver must agree on cross-document references
// ---------------------------------------------------------------------------
static void test_sema_and_resolver_agree() {
    // A composite bare reference across documents: sema used to join the raw
    // text ("Box.Leaf") onto the package and look up "/dv/lib/Box.Leaf", which
    // never matches the canonical "/dv/lib/Box/Leaf" — so it reported E0201 on
    // valid code while WorkspaceResolver resolved it. This test pins both sides
    // to the same answer so the two implementations cannot drift apart again.
    const std::string lib = "package /dv/lib\nBox : Type {\n    Leaf : int32 = 7\n}\n";
    const std::string app = "package /dv/app\nusing /dv/lib\nUse : int32 = ${Box.Leaf}\n";
    const Model libm = P(lib);
    const Model appm = P(app);

    sema::Workspace ws;
    ws.update_document("lib.vsl", libm);
    ws.update_document("app.vsl", appm);
    auto prof = profile::ProfileIndex::with_bootstrap();
    const auto res = sema::analyze(appm, prof, {}, &ws);
    check(res.diags.empty(),
          "sema resolves a composite cross-document reference (diags=" +
              std::to_string(res.diags.size()) + ")");
    for (const auto& d : res.diags) {
        std::cerr << "    " << d.code << " " << d.path << ": " << d.message << "\n";
    }

    refactor::RefactorWorkspace rws;
    rws.add_document("lib.vsl", libm);
    rws.add_document("app.vsl", appm);
    refactor::WorkspaceResolver r(rws);
    u32 id = kNullId;
    for (u32 i = 0; i < appm.refs.size(); ++i) {
        if (appm.format_ref(i) == "Box.Leaf") id = i;
    }
    check(id != kNullId, "the composite reference exists");
    refactor::WorkspaceResolver::Target t;
    check(r.resolve("app.vsl", "/dv/app/Use", id, t), "the resolver resolves it");
    check(t.doc == "lib.vsl" && t.path == "/dv/lib/Box/Leaf", "to the canonical path");

    // An absolute composite reference must agree too.
    const std::string app2 = "package /dv/app\nUse : int32 = ${/dv/lib/Box.Leaf}\n";
    const Model app2m = P(app2);
    sema::Workspace ws2;
    ws2.update_document("lib.vsl", libm);
    ws2.update_document("app2.vsl", app2m);
    const auto res2 = sema::analyze(app2m, prof, {}, &ws2);
    check(res2.diags.empty(), "an absolute composite reference resolves in sema too");
}

static void test_route_a_descendant_and_internal_rewrites() {
    auto registry = reg();
    RefactorEngine eng(&registry);

    // 1. Rename a container rewrites references to its descendants while preserving internal relative refs.
    {
        Model m = P("package /ra\nOldBox {\n    Leaf : int32 = 7\n    Peer : int32 = ${Leaf}\n}\nUse : int32 = ${OldBox.Leaf}\n");
        RefactorRequest req;
        req.kind = "rename";
        req.model = m;
        req.target_path = "/ra/OldBox";
        req.new_name = "NewBox";
        const auto p = eng.plan(req);
        check(p.ok, "container rename plans: " + p.error);
        check(p.absolute_fallbacks == 0, "no spurious absolute fallbacks for internal relative ref");
        Model out;
        std::string err;
        check(RefactorEngine::apply(p, m, out, err), "container rename applies: " + err);
        const std::string printed = text::print_model(out);
        check(printed.find("NewBox.Leaf") != std::string::npos,
              "descendant reference rewritten on rename (got: " + printed + ")");
        check(printed.find("Peer : int32 = ${Leaf}") != std::string::npos,
              "internal relative peer ref preserved (got: " + printed + ")");
        check(printed.find("OldBox") == std::string::npos, "old container name gone");

        // before_hash mismatch must be rejected by apply().
        Model stale = P("package /ra\nOther : int32 = 1\n");
        Model dummy;
        std::string hash_err;
        check(!RefactorEngine::apply(p, stale, dummy, hash_err),
              "apply rejects stale base model via before_hash");
    }

    // 2. Extract a container rewrites references to its descendants.
    {
        Model m = P("package /re\nBox {\n    Leaf : int32 = 3\n}\nUse : int32 = ${Box.Leaf}\n");
        RefactorRequest req;
        req.kind = "extract";
        req.model = m;
        req.target_path = "/re/Box";
        req.new_name = "Wrap";
        const auto p = eng.plan(req);
        check(p.ok, "container extract plans: " + p.error);
        Model out;
        std::string err;
        check(RefactorEngine::apply(p, m, out, err), "container extract applies: " + err);
        const std::string printed = text::print_model(out);
        check(printed.find("Wrap.Box.Leaf") != std::string::npos ||
                  printed.find("/re/Wrap/Box/Leaf") != std::string::npos,
              "descendant reference rewritten on extract (got: " + printed + ")");
    }

    // 3. Cross-document move rewrites internal references inside the moved subtree.
    {
        refactor::RefactorWorkspace ws;
        ws.add_document("src.vsl",
                        P("package /rm/src\nBox {\n    A : int32 = 1\n    B : int32 = ${/rm/src/Box/A}\n}\n"));
        ws.add_document("dst.vsl", P("package /rm/dst\nHost {}\n"));

        RefactorRequest req;
        req.kind = "move.workspace";
        req.workspace = &ws;
        req.target_path = "/rm/src/Box";
        req.new_parent_path = "/rm/dst/Host";
        req.new_parent_doc = "dst.vsl";
        const auto p = eng.plan(req);
        check(p.ok, "workspace move with internal ref plans: " + p.error);
        refactor::RefactorWorkspace out = ws;
        std::string err;
        check(RefactorEngine::apply_workspace(p, out, err), "workspace move applies: " + err);
        const std::string dst_text = text::print_model(*out.find_document("dst.vsl"));
        check(dst_text.find("/rm/src/Box/A") == std::string::npos,
              "internal reference inside moved subtree no longer points to old package (got: " +
                  dst_text + ")");
    }
}

int main() {
    test_basic_rename();
    test_reference_rewriting();
    test_undo();
    test_abi_impact();
    test_uid_preserved();
    test_errors();
    test_extensibility();
    test_move_basic();
    test_move_rewrites_subtree_references();
    test_move_to_root();
    test_move_errors();
    test_workspace_rename();
    test_workspace_rename_errors();
    test_workspace_move();
    test_workspace_move_errors();
    test_duplicate_packages_are_refused();
    test_nested_packages_across_documents();
    test_change_type();
    test_extract();
    test_inline_basic();
    test_inline_ref_sites();
    test_inline_refusals();
    test_workspace_change_type();
    test_workspace_extract();
    test_workspace_inline();
    test_workspace_inline_refusals();
    test_missing_using_is_refused();
    test_sema_and_resolver_agree();
    test_route_a_descendant_and_internal_rewrites();

    std::cout << "Refactor tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
