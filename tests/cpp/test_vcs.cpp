#include "vsl/vcs/version_store.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"

#include <filesystem>
#include <fstream>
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

static Model parse(const std::string& src) {
    auto r = text::parse_text(src);
    return std::move(r.model);
}

// ---------------------------------------------------------------------------
// 1. Revision identity: monotonic local id + external vcs_ref
// ---------------------------------------------------------------------------
static void test_commit_and_revision_identity() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_vcs_id";
    std::error_code ec;
    fs::remove_all(dir, ec);

    vcs::LocalVersionStore store;
    std::string err;
    check(store.open(dir.string(), err), "LocalVersionStore opens");
    check(store.backend_name() == "local", "backend_name is local");

    vcs::CommitRequest r1;
    r1.vcs_ref = "CL-100";
    r1.author = "dev";
    r1.message = "first";
    r1.timestamp = 1000;
    r1.files.push_back({"/game/a.vsl", parse("package /a\nA : int32 = 1\n")});
    vcs::CommitResult out1;
    check(store.commit(r1, out1), "commit rev1 succeeds");
    check(out1.revision.id == 1, "first revision id is 1");
    check(out1.revision.vcs_ref == "CL-100", "vcs_ref preserved");
    check(out1.revision.parent_id == 0, "first revision has no parent");
    check(out1.entries.size() == 1 && out1.entries[0].action == vcs::FileAction::Add,
          "first commit marks path as Add");

    vcs::CommitRequest r2;
    r2.vcs_ref = "CL-200";
    r2.author = "dev";
    r2.message = "second";
    r2.timestamp = 2000;
    r2.files.push_back({"/game/a.vsl", parse("package /a\nA : int32 = 2\n")});
    r2.files.push_back({"/game/b.vsl", parse("package /b\nB : int32 = 9\n")});
    vcs::CommitResult out2;
    check(store.commit(r2, out2), "commit rev2 succeeds");
    check(out2.revision.id == 2, "second revision id is 2");
    check(out2.revision.parent_id == 1, "second revision parent is rev1");
    check(out2.revision.parent_ref == "CL-100", "parent vcs_ref chained");

    vcs::Revision rev;
    check(store.resolve(2, rev) && rev.vcs_ref == "CL-200", "resolve by rev id");
    check(store.resolve(99, rev) == false, "resolve unknown rev id fails");
    check(store.resolve_ref("CL-100", rev) && rev.id == 1, "resolve by vcs_ref");
    check(store.resolve_ref("CL-404", rev) == false, "resolve unknown vcs_ref fails");

    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// 2. Read at revision + content-addressed dedup
// ---------------------------------------------------------------------------
static void test_read_at_revision_and_dedup() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_vcs_read";
    std::error_code ec;
    fs::remove_all(dir, ec);

    vcs::LocalVersionStore store;
    std::string err;
    check(store.open(dir.string(), err), "store opens");

    const Model v1 = parse("package /a\nA : int32 = 1\n");
    const Model v2 = parse("package /a\nA : int32 = 2\n");

    vcs::CommitRequest r1;
    r1.vcs_ref = "r1";
    r1.files.push_back({"/game/a.vsl", v1});
    vcs::CommitResult o1;
    check(store.commit(r1, o1), "commit r1");
    check(store.blob_count() == 1, "one blob after first commit");

    vcs::CommitRequest r2;
    r2.vcs_ref = "r2";
    r2.files.push_back({"/game/a.vsl", v2});
    vcs::CommitResult o2;
    check(store.commit(r2, o2), "commit r2");
    check(store.blob_count() == 2, "changed content stores a second blob");

    // Content addressing: identical content MUST yield an identical blob hash,
    // different content MUST NOT. (blob_count alone cannot show dedup, because
    // rewriting the same hash lands on the same CAS path either way.)
    check(!o1.entries.empty() && !o2.entries.empty() &&
              o1.entries[0].blob.hash != o2.entries[0].blob.hash,
          "different content yields a different blob hash");

    vcs::CommitRequest r3;
    r3.vcs_ref = "r3";
    r3.files.push_back({"/game/a.vsl", v2});
    vcs::CommitResult o3;
    check(store.commit(r3, o3), "commit r3 (identical content)");
    check(!o3.entries.empty() && o3.entries[0].blob.hash == o2.entries[0].blob.hash,
          "identical content yields the same blob hash (content-addressed)");
    check(store.blob_count() == 2, "identical content adds no new CAS entry");
    check(o3.entries[0].action == vcs::FileAction::Keep,
          "unchanged path is recorded as Keep");

    Model got;
    check(store.read_blob(1, "/game/a.vsl", got, err), "read at rev1");
    check(hash_model(got) == hash_model(v1), "rev1 blob matches v1 model hash");
    check(store.read_blob(2, "/game/a.vsl", got, err), "read at rev2");
    check(hash_model(got) == hash_model(v2), "rev2 blob matches v2 model hash");

    check(!store.read_blob(1, "/game/missing.vsl", got, err), "unknown path fails");
    check(!store.read_blob(42, "/game/a.vsl", got, err), "unknown revision fails");

    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// 3. Delete action + per-path history
// ---------------------------------------------------------------------------
static void test_delete_and_history() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_vcs_hist";
    std::error_code ec;
    fs::remove_all(dir, ec);

    vcs::LocalVersionStore store;
    std::string err;
    check(store.open(dir.string(), err), "store opens");

    for (int i = 1; i <= 3; ++i) {
        vcs::CommitRequest r;
        r.vcs_ref = "h" + std::to_string(i);
        r.files.push_back({"/p.vsl", parse("package /p\nV : int32 = " + std::to_string(i) + "\n")});
        vcs::CommitResult o;
        check(store.commit(r, o), "commit h" + std::to_string(i));
    }

    vcs::CommitRequest del;
    del.vcs_ref = "h4";
    del.deletes.push_back("/p.vsl");
    vcs::CommitResult od;
    check(store.commit(del, od), "commit delete");
    check(od.entries.size() == 1 && od.entries[0].action == vcs::FileAction::Delete,
          "delete commit records Delete action");

    Model got;
    check(!store.read_blob(4, "/p.vsl", got, err), "reading a deleted path fails");
    check(store.read_blob(3, "/p.vsl", got, err), "earlier revision still readable");

    auto hist = store.history("/p.vsl");
    check(hist.size() == 4, "history has 4 entries (3 writes + 1 delete)");
    if (hist.size() == 4) {
        check(hist[0].action == vcs::FileAction::Delete, "history is newest-first");
    }

    auto revs = store.list_revisions();
    check(revs.size() == 4, "list_revisions returns 4");
    if (revs.size() == 4) {
        check(revs[0].id == 4 && revs[3].id == 1, "list_revisions is newest-first");
    }
    check(store.list_revisions("nope").empty(), "branch filter excludes other branches");

    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// 4. Registry + persistence across instances
// ---------------------------------------------------------------------------
static void test_registry_and_persistence() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_vcs_reg";
    std::error_code ec;
    fs::remove_all(dir, ec);

    auto& reg = vcs::VersionStoreRegistry::get();
    check(reg.has_provider("local"), "registry has local provider");
    check(!reg.has_provider("custom"), "registry has no unregistered provider");

    vcs::VersionStoreRegistry isolated;
    check(isolated.has_provider("local"), "isolated registry starts with local");
    isolated.register_provider("dummy", [](const vcs::VersionStoreConfig&, std::string&) {
        return std::unique_ptr<vcs::IVersionStore>{};
    });
    check(isolated.has_provider("dummy"), "isolated registry registers custom provider");
    check(!reg.has_provider("dummy"), "isolated registry does not pollute global singleton");
    check(isolated.unregister_provider("dummy") && !isolated.has_provider("dummy"),
          "unregister_provider removes provider cleanly");
    check(!isolated.unregister_provider("dummy"), "unregister_provider returns false when absent");

    vcs::VersionStoreConfig cfg;
    cfg.provider = "local";
    cfg.root = dir.string();
    std::string err;
    auto store = reg.create(cfg, err);
    check(store != nullptr, "registry creates local store");
    if (!store) return;

    vcs::CommitRequest r;
    r.vcs_ref = "p1";
    r.files.push_back({"/x.vsl", parse("package /x\nX : int32 = 5\n")});
    vcs::CommitResult o;
    check(store->commit(r, o), "commit via registry store");

    // Reopen from disk: revision must survive.
    vcs::LocalVersionStore reopened;
    check(reopened.open(dir.string(), err), "reopen store");
    vcs::Revision rev;
    check(reopened.resolve(1, rev) && rev.vcs_ref == "p1", "revision persisted across instances");
    Model got;
    check(reopened.read_blob(1, "/x.vsl", got, err), "blob persisted across instances");
    check(hash_model(got) == hash_model(parse("package /x\nX : int32 = 5\n")),
          "persisted blob round-trips to the same model hash");

    vcs::VersionStoreConfig bad;
    bad.provider = "does-not-exist";
    check(reg.create(bad, err) == nullptr, "unknown provider returns nullptr");
    check(!err.empty(), "unknown provider reports an error");

    fs::remove_all(dir, ec);
}

int main() {
    test_commit_and_revision_identity();
    test_read_at_revision_and_dedup();
    test_delete_and_history();
    test_registry_and_persistence();

    std::cout << "VersionStore V0 tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
