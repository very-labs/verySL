#include "vsl/sema/uid.hpp"

#include "vsl/profile/profile.hpp"
#include "vsl/sema/sema.hpp"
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

static Model P(const std::string& src) { return text::parse_text(src).model; }

// ---------------------------------------------------------------------------
// 1. Explicit #[Uid] is indexed and resolvable both ways
// ---------------------------------------------------------------------------
static void test_explicit_uid() {
    const Model m = P(R"(
package /game

#[Uid{ id = "hero" }]
Hero : Type { fields = [] }

#[Uid{ id = "hp" }]
Health : int32 = 100
)");

    sema::UidIndex idx;
    idx.build(m);

    const auto* hero = idx.find_by_uid("hero");
    check(hero != nullptr, "explicit uid resolves");
    check(hero && hero->explicit_uid, "uid is marked explicit");
    check(hero && hero->canonical_path == "/game/Hero", "uid maps to canonical path");
    check(hero && hero->entry_id != 0, "uid carries an entry id");

    const auto* hp = idx.find_by_uid("hp");
    check(hp && hp->canonical_path == "/game/Health", "second uid resolves");

    const auto* by_path = idx.find_by_path("/game/Health");
    check(by_path && by_path->uid == "hp", "lookup by path returns the uid");

    check(idx.find_by_uid("nope") == nullptr, "unknown uid not found");
    check(idx.find_by_path("/game/Missing") == nullptr, "unknown path not found");
    check(idx.explicit_entities().size() == 2, "two explicit entities");
}

// ---------------------------------------------------------------------------
// 2. Entries without #[Uid] get no UID (a path-derived id is not rename-stable)
// ---------------------------------------------------------------------------
static void test_no_implicit_uid() {
    const Model m = P("package /game\nA : int32 = 1\nB : int32 = 2\n");
    sema::UidIndex idx;
    idx.build(m);

    check(idx.entities().size() == 2, "both entries are indexed");
    check(idx.explicit_entities().empty(), "no implicit uids are invented");
    const auto* a = idx.find_by_path("/game/A");
    check(a && !a->explicit_uid && a->uid.empty(), "entry without #[Uid] has no uid");
}

// ---------------------------------------------------------------------------
// 3. Rename detection across revisions
// ---------------------------------------------------------------------------
static void test_rename_detection() {
    const Model before = P(R"(
package /game
#[Uid{ id = "hero" }]
Hero : Type { fields = [] }
#[Uid{ id = "gone" }]
Old : int32 = 1
)");

    const Model after = P(R"(
package /game
#[Uid{ id = "hero" }]
Champion : Type { fields = [] }
#[Uid{ id = "new" }]
Fresh : int32 = 2
)");

    sema::UidIndex b, a;
    b.build(before);
    a.build(after);

    const auto events = sema::UidIndex::detect_renames(b, a);
    check(events.size() == 3, "three events (1 rename, 1 added, 1 removed)");

    bool saw_rename = false, saw_added = false, saw_removed = false;
    for (const auto& e : events) {
        if (e.kind == sema::RenameKind::Renamed) {
            saw_rename = true;
            check(e.uid == "hero", "rename tracks uid hero");
            check(e.from_path == "/game/Hero", "rename records the old path");
            check(e.to_path == "/game/Champion", "rename records the new path");
        } else if (e.kind == sema::RenameKind::Added) {
            saw_added = true;
            check(e.uid == "new" && e.to_path == "/game/Fresh", "added event correct");
        } else if (e.kind == sema::RenameKind::Removed) {
            saw_removed = true;
            check(e.uid == "gone" && e.from_path == "/game/Old", "removed event correct");
        }
    }
    check(saw_rename && saw_added && saw_removed, "all three event kinds present");

    // A pure value change must NOT be reported as a rename.
    const Model v1 = P("package /g\n#[Uid{ id = \"x\" }]\nX : int32 = 1\n");
    const Model v2 = P("package /g\n#[Uid{ id = \"x\" }]\nX : int32 = 2\n");
    sema::UidIndex i1, i2;
    i1.build(v1);
    i2.build(v2);
    check(sema::UidIndex::detect_renames(i1, i2).empty(),
          "value change at the same path is not a rename");

    // Reordering must NOT be reported as a rename either.
    const Model r1 = P("package /g\n#[Uid{ id = \"a\" }]\nA : int32 = 1\n#[Uid{ id = \"b\" }]\nB : int32 = 2\n");
    const Model r2 = P("package /g\n#[Uid{ id = \"b\" }]\nB : int32 = 2\n#[Uid{ id = \"a\" }]\nA : int32 = 1\n");
    sema::UidIndex j1, j2;
    j1.build(r1);
    j2.build(r2);
    check(sema::UidIndex::detect_renames(j1, j2).empty(), "reorder is not a rename");
}

// ---------------------------------------------------------------------------
// 4. Paths agree with the L3 analyzer's Graph paths
// ---------------------------------------------------------------------------
static void test_paths_match_analyzer() {
    const Model m = P(R"(
package /game
Steps = [
A : int32 = 1
A : int32 = 2
<- Anon
]
Outer : Type {
    Inner : int32 = 3
    Outer : int32 = 4
}
)");

    auto prof = profile::ProfileIndex::with_bootstrap();
    const auto res = sema::analyze(m, prof);

    sema::UidIndex idx;
    idx.build(m);

    size_t matched = 0, total = 0;
    for (const auto& ent : idx.entities()) {
        ++total;
        // Use the public accessor: path_to_node is keyed by the package-local
        // path, so indexing it by a full canonical path would never match.
        if (res.graph.find_node(ent.canonical_path) != nullptr) {
            ++matched;
        }
    }
    check(total > 0, "index produced entities");
    check(matched == total,
          "every UidIndex path matches an analyzer Graph path (" + std::to_string(matched) +
              "/" + std::to_string(total) + ")");
}

// ---------------------------------------------------------------------------
// 5. Custom decorator / field names
// ---------------------------------------------------------------------------
static void test_custom_options() {
    const Model m = P(R"(
package /g
#[Ident{ key = "k1" }]
X : int32 = 1
)");
    sema::UidOptions opts;
    opts.decorator = "Ident";
    opts.field = "key";
    sema::UidIndex idx;
    idx.build(m, opts);
    const auto* e = idx.find_by_uid("k1");
    check(e != nullptr && e->canonical_path == "/g/X", "custom decorator/field honoured");

    // Default options must not pick up a differently-named decorator.
    sema::UidIndex def;
    def.build(m);
    check(def.explicit_entities().empty(), "default options ignore a foreign decorator");
}

// ---------------------------------------------------------------------------
// 6. ensure_uids: deterministic, idempotent, and rename-stable
// ---------------------------------------------------------------------------
static void test_ensure_uids_basics() {
    const Model src = P("package /g\nA : int32 = 1\nB : int32 = 2\nC : Type { fields = [] }\n");
    // Derive the expectation: walk_entries covers nested body children too
    // (`C` has a `fields` child), so the count is not just the root entries.
    const size_t expected = sema::walk_entries(src).size();
    check(expected == 4, "walk covers the nested fields child (got " + std::to_string(expected) + ")");

    Model m1 = src;
    const auto r1 = sema::ensure_uids(m1);
    check(r1.assigned == expected, "every entry receives a UID");
    check(r1.existing == 0, "nothing pre-existed");
    check(r1.error.empty(), "no error");

    sema::UidIndex idx;
    idx.build(m1);
    check(idx.explicit_entities().size() == expected, "all UIDs are explicit and readable");
    for (const auto* e : idx.explicit_entities()) {
        check(!e->uid.empty(), "generated uid is non-empty for " + e->canonical_path);
        check(e->uid.rfind("u", 0) == 0, "generated uid uses the configured prefix");
    }

    // Idempotent: a second pass must not add anything or rewrite identity.
    const auto r2 = sema::ensure_uids(m1);
    check(r2.assigned == 0, "second pass assigns nothing");
    check(r2.existing == expected, "second pass sees all UIDs as existing");

    // Deterministic: the same input yields the same UIDs.
    Model m2 = src;
    (void)sema::ensure_uids(m2);
    sema::UidIndex idx2;
    idx2.build(m2);
    for (const auto* e : idx.explicit_entities()) {
        const auto* other = idx2.find_by_uid(e->uid);
        check(other != nullptr && other->canonical_path == e->canonical_path,
              "same input yields the same uid");
    }

    // The UID is a decorator on the Entry, so the document still prints and re-parses.
    const std::string printed = text::print_model(m1);
    const auto reparsed = text::parse_text(printed);
    check(!reparsed.diags.has_errors(), "document with generated UIDs still parses");
    sema::UidIndex idx3;
    idx3.build(reparsed.model);
    check(idx3.explicit_entities().size() == expected, "UIDs survive a print/parse round-trip");

    Model mixed = P("package /g\nItems = [1, \"two\", Ref, Named = 3]\n");
    check(sema::ensure_uids(mixed).assigned == 2, "only the list and its named entry receive UIDs");
    const auto roundtrip = text::parse_text(text::print_model(mixed));
    check(!roundtrip.diags.has_errors(), "bare list scalars and references stay printable without decorators");
    idx3.build(roundtrip.model);
    const auto* named = idx3.find_by_path("/g/Items/#3");
    check(named && named->explicit_uid, "a named list item retains its UID at its positional address");
}

static void test_ensure_uids_survives_rename() {
    // The whole point: identity must follow the Entry through a rename.
    Model m = P("package /g\nOld : int32 = 1\n");
    (void)sema::ensure_uids(m);

    sema::UidIndex before;
    before.build(m);
    const auto* ent = before.find_by_path("/g/Old");
    check(ent != nullptr && ent->explicit_uid, "entry has a UID before rename");
    if (!ent) return;
    const std::string uid = ent->uid;

    // Rename the head ref to "New"; the #[Uid] decorator must travel with the Entry.
    for (u32 eid : m.root_entries) {
        if (eid >= m.entries.size()) continue;
        if (m.entries[eid].head == kNullId) continue;
        if (m.format_ref(m.entries[eid].head) != "Old") continue;
        PartRec p;
        p.sep = PartSep::First;
        p.name = m.intern_string("New");
        p.ordinal = kNoOrdinal;
        std::vector<u32> pids{m.add_part(p)};
        auto [off, cnt] = m.push_chld(pids);
        RefRec r;
        r.scope = RefScope::None;
        r.parts_off = off;
        r.parts_cnt = cnt;
        m.entries[eid].head = m.add_ref(r);
        break;
    }

    sema::UidIndex after;
    after.build(m);
    const auto* moved = after.find_by_uid(uid);
    check(moved != nullptr, "UID still resolves after the rename");
    check(moved && moved->canonical_path == "/g/New", "UID now points at the new path");

    const auto events = sema::UidIndex::detect_renames(before, after);
    bool saw_rename = false;
    for (const auto& e : events) {
        if (e.kind == sema::RenameKind::Renamed && e.uid == uid) {
            saw_rename = true;
            check(e.from_path == "/g/Old" && e.to_path == "/g/New",
                  "rename event records both paths");
        }
    }
    check(saw_rename, "rename detected via the persisted UID");
}

// Two branches that independently add DIFFERENT content at the SAME path must
// not receive the same UID, or a merge would silently conflate them.
static void test_ensure_uids_distinguishes_content() {
    Model a = P("package /g\nX : int32 = 1\n");
    Model b = P("package /g\nX : int32 = 2\n");
    (void)sema::ensure_uids(a);
    (void)sema::ensure_uids(b);

    sema::UidIndex ia, ib;
    ia.build(a);
    ib.build(b);
    const auto* ea = ia.find_by_path("/g/X");
    const auto* eb = ib.find_by_path("/g/X");
    check(ea && eb, "both variants carry a UID");
    check(ea && eb && ea->uid != eb->uid,
          "different content at the same path yields a different UID");

    // Identical content at the same path must yield the SAME UID: two branches
    // that made the same change are the same entity.
    Model c = P("package /g\nX : int32 = 1\n");
    (void)sema::ensure_uids(c);
    sema::UidIndex ic;
    ic.build(c);
    const auto* ec = ic.find_by_path("/g/X");
    check(ea && ec && ea->uid == ec->uid,
          "identical content at the same path yields the same UID");
}

static void test_ensure_uids_respects_existing_and_options() {
    // An entry that already carries a UID must keep it.
    Model m = P("package /g\n#[Uid{ id = \"kept\" }]\nA : int32 = 1\nB : int32 = 2\n");
    const auto r = sema::ensure_uids(m);
    check(r.existing == 1, "existing UID is preserved");
    check(r.assigned == 1, "only the entry without a UID is assigned");

    sema::UidIndex idx;
    idx.build(m);
    check(idx.find_by_uid("kept") != nullptr, "author-supplied UID is untouched");

    // A custom prefix and decorator name must be honoured.
    Model m2 = P("package /g\nA : int32 = 1\n");
    sema::UidAssignOptions opts;
    opts.prefix = "z";
    opts.uid.decorator = "Ident";
    opts.uid.field = "key";
    const auto r2 = sema::ensure_uids(m2, opts);
    check(r2.assigned == 1, "custom options still assign");

    sema::UidIndex idx2;
    idx2.build(m2, opts.uid);
    const auto* e = idx2.find_by_path("/g/A");
    check(e && e->explicit_uid && e->uid.rfind("z", 0) == 0,
          "custom decorator and prefix are honoured");

    // Default options must not see the custom decorator.
    sema::UidIndex idx3;
    idx3.build(m2);
    check(idx3.explicit_entities().empty(), "default options do not read the custom decorator");
}

int main() {
    test_explicit_uid();
    test_no_implicit_uid();
    test_rename_detection();
    test_paths_match_analyzer();
    test_custom_options();
    test_ensure_uids_basics();
    test_ensure_uids_distinguishes_content();
    test_ensure_uids_survives_rename();
    test_ensure_uids_respects_existing_and_options();

    std::cout << "UID / stable identity tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
