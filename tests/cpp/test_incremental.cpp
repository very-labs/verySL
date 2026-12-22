#include "vsl/lsp/session.hpp"
#include "vsl/text/parser.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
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

static void test_workspace_changed_entries_and_dependents() {
    sema::Workspace ws;
    auto mA1 = text::parse_text(R"(
package /pkg/a
Port : uint16 = 7777
Host : string = "localhost"
)").model;
    auto mB = text::parse_text(R"(
package /pkg/b
using /pkg/a
BPort : uint16 = ${Port}
)").model;
    auto mC = text::parse_text(R"(
package /pkg/c
using /pkg/b
CPort : uint16 = ${BPort}
)").model;
    auto mD = text::parse_text(R"(
package /pkg/d
Local : int32 = 42
)").model;

    (void)ws.update_document("a.vsl", mA1);
    (void)ws.update_document("b.vsl", mB);
    (void)ws.update_document("c.vsl", mC);
    (void)ws.update_document("d.vsl", mD);

    auto direct = ws.direct_dependents("a.vsl");
    check(direct.size() == 1 && direct[0] == "b.vsl", "direct_dependents(a.vsl) == {b.vsl}");

    auto trans = ws.transitive_dependents("a.vsl");
    check(trans.size() == 2 && trans[0] == "b.vsl" && trans[1] == "c.vsl",
          "transitive_dependents(a.vsl) == {b.vsl, c.vsl} (d.vsl excluded)");

    // Comment/whitespace-only edit -> identical Merkle hash
    auto mA_comment = text::parse_text(R"(
// just a comment edit
package /pkg/a

Port : uint16 = 7777
Host : string = "localhost"
)").model;
    auto upd_noop = ws.update_document("a.vsl", mA_comment);
    check(!upd_noop.model_changed, "comment-only edit keeps model_hash identical");
    check(!upd_noop.export_changed, "comment-only edit keeps export_hash identical");
    check(upd_noop.changed_entries.empty(), "comment-only edit has 0 changed_entries");
    check(upd_noop.invalidated_dependents.empty(), "comment-only edit invalidates 0 dependents");

    // Reorder entries (same named exports, different AST order) -> early-cutoff!
    auto mA_reorder = text::parse_text(R"(
package /pkg/a
Host : string = "localhost"
Port : uint16 = 7777
)").model;
    auto upd_cutoff = ws.update_document("a.vsl", mA_reorder);
    check(upd_cutoff.model_changed, "reordered entries change model_hash");
    check(!upd_cutoff.export_changed, "reordered entries keep export_hash identical (early-cutoff!)");
    check(upd_cutoff.invalidated_dependents.empty(), "early-cutoff invalidates 0 dependents");

    // Modify ONLY Port -> changed_entries == {"/pkg/a/Port"}, invalidates {b.vsl, c.vsl}
    auto mA_edit = text::parse_text(R"(
package /pkg/a
Host : string = "localhost"
Port : uint16 = 8888
)").model;
    auto upd_real = ws.update_document("a.vsl", mA_edit);
    check(upd_real.model_changed && upd_real.export_changed, "value edit changes model & export hashes");
    check(upd_real.changed_entries.size() == 1 && upd_real.changed_entries[0] == "/pkg/a/Port",
          "root-entry Merkle diff pinpoints exact changed entry /pkg/a/Port");
    check(upd_real.invalidated_dependents.size() == 2 &&
              upd_real.invalidated_dependents[0] == "b.vsl" &&
              upd_real.invalidated_dependents[1] == "c.vsl",
          "export change propagates transitively to {b.vsl, c.vsl} only");
}

static void test_lsp_incremental_recomputation_and_lazy_eval() {
    lsp::DocumentSession sess;
    sess.open_document("a.vsl", R"(
package /app/base
SharedPort : uint16 = 7777
Other = 1
)");
    sess.open_document("b.vsl", R"(
package /app/mid
using /app/base
MidPort : uint16 = ${SharedPort}
)");
    sess.open_document("c.vsl", R"(
package /app/top
using /app/mid
TopPort : uint16 = ${MidPort}
)");
    sess.open_document("d.vsl", R"(
package /app/unrelated
Alone : int32 = 99
)");

    auto h_b1 = sess.hover("b.vsl", "/app/mid/MidPort");
    check(h_b1.has_value() && h_b1->evaluated_value == "7777", "initial hover MidPort == 7777");

    sess.reset_stats();

    // 1. Comment-only update on a.vsl -> skipped completely (0 L3/L4 work!)
    sess.update_document("a.vsl", R"(
// updated doc comment
package /app/base
SharedPort : uint16 = 7777
Other = 1
)", 1);
    check(sess.stats().trivia_only_updates == 1, "comment edit uses the trivia-prefix fast path");
    check(sess.stats().parse_calls == 0, "trivia-prefix edit does not parse");
    check(sess.stats().skipped_unchanged_docs == 1, "comment edit skipped L3/L4 via Merkle hash");
    check(sess.stats().reanalyzed_docs == 0, "0 docs re-analyzed on comment edit");
    check(!sess.is_dirty("b.vsl") && !sess.is_dirty("c.vsl") && !sess.is_dirty("d.vsl"),
          "no dependents dirtied on comment edit");

    sess.update_document("a.vsl", R"(
package /app/base
Other = 1
SharedPort : uint16 = 7777
)", 3);
    check(sess.stats().early_cutoff_updates == 1, "reorder triggered export-signature early-cutoff");
    check(sess.stats().reanalyzed_docs == 0, "P0: edit itself does not run L3/L4");
    check(sess.is_dirty("a.vsl"), "edited doc is dirty until pulled");
    (void)sess.diagnostics("a.vsl");
    check(sess.stats().reanalyzed_docs == 1, "only a.vsl re-analyzed on pull");
    check(!sess.is_dirty("b.vsl") && !sess.is_dirty("c.vsl") && !sess.is_dirty("d.vsl"),
          "dependents stay clean after early-cutoff");

    // 3. Real export change in a.vsl -> b.vsl & c.vsl marked dirty, d.vsl stays clean
    sess.update_document("a.vsl", R"(
package /app/base
Other = 1
SharedPort : uint16 = 9090
)", 2);
    (void)sess.diagnostics("a.vsl");
    check(!sess.is_dirty("a.vsl"), "a.vsl clean after explicit pull");
    check(sess.is_dirty("b.vsl") && sess.is_dirty("c.vsl"), "b.vsl and c.vsl marked dirty after export change");
    check(!sess.is_dirty("d.vsl"), "unrelated d.vsl remains clean");

    // 4. Lazy on-demand re-analysis on hover(b.vsl) updates MidPort -> 9090 without touching c.vsl yet
    auto h_b2 = sess.hover("b.vsl", "/app/mid/MidPort");
    check(h_b2.has_value() && h_b2->evaluated_value == "9090", "lazy hover on b.vsl reflects updated 9090");
    check(!sess.is_dirty("b.vsl"), "b.vsl clean after lazy hover");
    check(sess.is_dirty("c.vsl"), "c.vsl still lazily deferred until queried or synced");

    // 5. sync_dirty_documents flushes only c.vsl (1 doc), never d.vsl
    size_t flushed = sess.sync_dirty_documents();
    check(flushed == 1, "sync_dirty_documents flushed only 1 remaining dirty doc (c.vsl)");
    check(!sess.is_dirty("c.vsl") && !sess.is_dirty("d.vsl"), "all docs clean after sync");

    // 6. Generation invalidation: loading a Profile marks open docs stale & re-analyzes on demand
    std::vector<profile::ProfileDiag> pdiags;
    check(sess.load_profile_text("package /app/schema\nMyRec : Type { kind = .record }\n", pdiags),
          "loading new profile succeeds");
    check(sess.is_dirty("d.vsl"), "Profile generation bump marks open docs stale");
    (void)sess.diagnostics("d.vsl");
    check(!sess.is_dirty("d.vsl"), "querying diagnostics re-analyzes stale doc");

    // 7. close_document invalidates dependents
    sess.close_document("a.vsl");
    check(sess.is_dirty("b.vsl") && sess.is_dirty("c.vsl"), "closing a.vsl marks b.vsl and c.vsl dirty");
}

static void test_project_scan_and_shard_cache() {
    namespace fs = std::filesystem;
    const auto stamp = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path root = fs::temp_directory_path() / ("vsl_scan_" + stamp);
    const fs::path cache = root / ".cache";
    fs::create_directories(root);
    {
        std::ofstream a(root / "a.vsl", std::ios::binary);
        a << "package /app/base\nPort : int32 = 1\n";
        std::ofstream b(root / "b.vsl", std::ios::binary);
        b << "package /app/top\nusing /app/base\nTop : int32 = ${Port}\n";
    }

    lsp::DocumentSession s1;
    s1.set_cache_dir(cache.string());
    auto p1 = s1.scan_project(root.string());
    check(p1.files == 2 && p1.parsed == 2 && p1.cache_hits == 0 && !p1.snapshot_hit,
          "scan: first project scan parses both files");
    check(s1.workspace().find("/app/base/Port") != nullptr,
          "scan: workspace exports base package");
    check(s1.find_document("file://" + (root / "a.vsl").string()) == nullptr,
          "scan: does not keep closed Models resident");

    lsp::DocumentSession s2;
    s2.set_cache_dir(cache.string());
    auto p2 = s2.scan_project(root.string());
    check(p2.files == 2 && p2.snapshot_hit && p2.parsed == 0,
          "scan: second project scan restores the project snapshot");
    check(s2.project_cache().snapshot_hits() > 0, "scan: snapshot hit counted");
    check(s2.workspace().find("/app/base/Port") != nullptr,
          "scan: cached shards rebuild workspace exports");

    // Remove the project snapshot: the bundle should still avoid parsing.
    for (const auto& e : fs::directory_iterator(cache / "project")) {
        if (e.path().extension() == ".vslp") fs::remove(e.path());
    }
    lsp::DocumentSession s2b;
    s2b.set_cache_dir(cache.string());
    auto p2b = s2b.scan_project(root.string());
    check(p2b.bundle_hit && p2b.parsed == 0,
          "scan: bundle fallback loads shards without parsing");
    check(s2b.project_cache().bundle_hits() > 0, "scan: bundle hit counted");
    check(s2b.workspace().find("/app/base/Port") != nullptr,
          "scan: bundle restores workspace exports");

    // Opening a scanned file uses the same content-addressed shard.
    s2.open_file("file://" + (root / "b.vsl").string(), (root / "b.vsl").string());
    check(s2.project_cache().hits() > 0, "scan: open after scan hits shard");
    auto h = s2.hover("file://" + (root / "b.vsl").string(), "/app/top/Top");
    check(h.has_value() && h->evaluated_value == "1", "scan: cross-package eval after cached open");

    std::error_code ec;
    fs::remove_all(root, ec);
}

static void test_project_profile_preamble_cache() {
    namespace fs = std::filesystem;
    const auto stamp = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path dir = fs::temp_directory_path() / ("vsl_pre_" + stamp);
    fs::create_directories(dir);
    const std::string profile_text =
        "package /app/schema\nMyRec : Type { kind = .record }\n";
    std::vector<profile::ProfileDiag> d1;

    lsp::DocumentSession sess1;
    sess1.set_cache_dir(dir.string());
    check(sess1.load_profile_text(profile_text, d1), "profile cache: first load succeeds");
    check(sess1.profile().find_type("MyRec") != nullptr, "profile cache: type loaded");
    check(sess1.project_cache().preamble_stores() > 0, "profile cache: preamble stored");

    std::vector<profile::ProfileDiag> d2;
    lsp::DocumentSession sess2;
    sess2.set_cache_dir(dir.string());
    check(sess2.load_profile_text(profile_text, d2), "profile cache: second load succeeds");
    check(sess2.profile().find_type("MyRec") != nullptr, "profile cache: cached type loaded");
    check(sess2.project_cache().preamble_hits() > 0, "profile cache: preamble hit");

    std::error_code ec;
    fs::remove_all(dir, ec);
}

static void test_project_cache_roundtrip() {
    namespace fs = std::filesystem;
    const auto stamp = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path dir = fs::temp_directory_path() / ("vsl_cache_" + stamp);
    const fs::path file = dir / "doc.vsl";
    const fs::path cache = dir / "cache";
    fs::create_directories(dir);
    const std::string text = "package /cache\nA : int32 = 1\nB : int32 = 2\n";
    {
        std::ofstream ofs(file, std::ios::binary);
        ofs << text;
    }
    const std::string uri = "file://" + file.string();

    lsp::DocumentSession sess1;
    sess1.set_cache_dir(cache.string());
    check(sess1.open_file(uri, file.string()), "cache: first open succeeds");
    check(sess1.project_cache().stores() > 0, "cache: first open stores a shard");

    lsp::DocumentSession sess2;
    sess2.set_cache_dir(cache.string());
    check(sess2.open_file(uri, file.string()), "cache: second open succeeds");
    check(sess2.project_cache().hits() > 0, "cache: second open hits manifest");
    const auto* doc = sess2.find_document(uri);
    auto fresh = text::parse_text(text);
    check(doc && doc->model.structural_equals(fresh.model), "cache: hit model equals fresh parse");
    check(doc && vsl::hash_model(doc->model) == vsl::hash_model(fresh.model),
          "cache: hit model hash equals fresh parse");
    check(sess2.stats().files_parsed == 0, "cache: hit does not parse");

    lsp::DocumentSession sess2b;
    sess2b.set_cache_dir(cache.string());
    sess2b.open_document_cached(uri, text);
    check(sess2b.project_cache().hits() > 0, "cache: editor buffer hits content-addressed shard");
    check(sess2b.stats().parse_calls == 0, "cache: editor hit does not parse");

    // Content change -> cache miss, parse + store new shard.
    const std::string changed = "package /cache\nA : int32 = 10\nB : int32 = 2\n";
    {
        std::ofstream ofs(file, std::ios::binary | std::ios::trunc);
        ofs << changed;
    }
    lsp::DocumentSession sess3;
    sess3.set_cache_dir(cache.string());
    check(sess3.open_file(uri, file.string()), "cache: changed file open succeeds");
    check(sess3.project_cache().hits() == 0, "cache: changed content misses");
    check(sess3.project_cache().stores() > 0, "cache: changed content stores new shard");

    // Phase 4: eviction removes shards and forces a later parse.
    const u64 removed = sess3.project_cache().prune(1);
    check(removed > 0, "cache: prune evicts shards");

    lsp::DocumentSession sess4;
    sess4.set_cache_dir(cache.string());
    check(sess4.open_file(uri, file.string()), "cache: open after eviction succeeds");
    check(sess4.stats().files_parsed > 0, "cache: evicted shard is reparsed");

    std::error_code ec;
    fs::remove_all(dir, ec);
}

static void test_workspace_vector_structural_edits() {
    sema::Workspace ws;
    auto m1 = text::parse_text(R"(
package /p
A : int32 = 1
B : int32 = 2
)").model;
    (void)ws.update_document("x.vsl", m1);
    check(ws.find("/p/A") != nullptr && ws.find("/p/B") != nullptr,
          "vector shards: initial symbols A/B");

    // Insert C, delete B -> structural fallback and full canonical rebuild.
    auto m2 = text::parse_text(R"(
package /p
A : int32 = 1
C : int32 = 3
)").model;
    auto u2 = ws.update_document("x.vsl", m2);
    check(ws.find("/p/A") != nullptr && ws.find("/p/C") != nullptr,
          "vector shards: inserted C is published");
    check(ws.find("/p/B") == nullptr, "vector shards: deleted B is removed");
    check(u2.changed_entries.size() == 2, "vector shards: insert+delete reports 2 changed roots");

    // Rename A -> Z; structural fallback must drop the old symbol.
    auto m3 = text::parse_text(R"(
package /p
Z : int32 = 1
C : int32 = 3
)").model;
    (void)ws.update_document("x.vsl", m3);
    check(ws.find("/p/A") == nullptr && ws.find("/p/Z") != nullptr,
          "vector shards: rename replaces symbol");

    // Reorder roots: same exports, export-signature early cutoff.
    auto m4 = text::parse_text(R"(
package /p
C : int32 = 3
Z : int32 = 1
)").model;
    auto u4 = ws.update_document("x.vsl", m4);
    check(!u4.export_changed, "vector shards: reorder keeps export signature");
    check(ws.find("/p/Z") != nullptr && ws.find("/p/C") != nullptr,
          "vector shards: reordered symbols remain");

    (void)ws.remove_document("x.vsl");
    check(ws.find("/p/Z") == nullptr && ws.find("/p/C") == nullptr,
          "vector shards: remove_document drops all symbols");
}

static void test_file_stamp_freshness() {
    namespace fs = std::filesystem;
    const auto stamp = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path dir = fs::temp_directory_path() / ("vsl_fresh_" + stamp);
    fs::create_directories(dir);
    const fs::path path = dir / "doc.vsl";
    const std::string uri = "file://" + path.string();

    auto write = [&](const std::string& text) {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs << text;
    };

    write("package /t\nX : int32 = 1\n");
    auto old_time = fs::last_write_time(path);

    lsp::DocumentSession sess;
    sess.reset_stats();
    check(sess.open_file(uri, path.string()), "open_file parses initial disk file");
    check(sess.find_document(uri) != nullptr, "open_file creates a document");
    check(sess.file_stamp(uri) != nullptr, "open_file records a FileStamp");

    sess.reset_stats();
    check(!sess.reload_file_if_changed(uri), "unchanged stat skips reload");
    check(sess.stats().files_skipped >= 1, "stat-only skip counted");

    // Same content, touched mtime: stat changed -> hash checked, but no reparse.
    write("package /t\nX : int32 = 1\n");
    fs::last_write_time(path, old_time);
    sess.reset_stats();
    check(!sess.reload_file_if_changed(uri), "identical content skips reload");
    check(sess.stats().files_skipped >= 1, "content-hash skip counted");

    // Same size, different content, same mtime: stat alone cannot detect it.
    write("package /t\nX : int32 = 2\n");
    fs::last_write_time(path, old_time);
    sess.reset_stats();
    check(!sess.reload_file_if_changed(uri, false), "stat-only same size/mtime is skipped");
    check(sess.reload_file_if_changed(uri, true), "forced hash detects same-size rewrite");
    const auto* doc = sess.find_document(uri);
    check(doc && doc->source.find("= 2") != std::string::npos, "forced reload updates model");

    // Incremental parse must be structurally/hash-identical to a fresh parse.
    sess.update_document(uri, "package /t\nX : int32 = 42\nY : int32 = 9\n", 2);
    doc = sess.find_document(uri);
    auto fresh = text::parse_text(doc->source);
    check(doc->model.structural_equals(fresh.model), "incremental model structural_equals fresh parse");
    check(vsl::hash_model(doc->model) == vsl::hash_model(fresh.model),
          "incremental model hash equals fresh parse");

    // Dirty buffer must not be overwritten by a disk change.
    sess.update_document(uri, "package /t\nX : int32 = 7\n", 2);
    check(sess.is_dirty(uri), "buffer dirty before disk change");
    write("package /t\nX : int32 = 3\n");
    sess.reset_stats();
    check(!sess.reload_file_if_changed(uri, true), "disk change does not overwrite dirty buffer");
    check(sess.stats().files_dirty_skipped >= 1, "dirty-buffer skip counted");
    doc = sess.find_document(uri);
    check(doc && doc->source.find("= 7") != std::string::npos, "dirty buffer content preserved");

    // Dirty deletion marks the stamp, keeps the live buffer.
    sess.on_watched_file_deleted(uri);
    check(sess.find_document(uri) != nullptr, "dirty buffer survives disk deletion");
    check(sess.file_stamp(uri) && sess.file_stamp(uri)->disk_deleted, "deleted disk marked");

    // Clean document deletion closes it.
    (void)sess.diagnostics(uri);
    check(!sess.is_dirty(uri), "document clean after pull");
    sess.on_watched_file_deleted(uri);
    check(sess.find_document(uri) == nullptr, "clean document closed after disk deletion");
    check(sess.file_stamp(uri) == nullptr, "stamp erased after clean deletion");

    std::error_code ec;
    fs::remove_all(dir, ec);
}

static void test_model_compaction_after_many_edits() {
    std::string src = "package /compact\n";
    for (int i = 0; i < 1200; ++i) {
        src += "X" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    }
    lsp::DocumentSession sess;
    sess.open_document("compact.vsl", src);
    sess.reset_stats();

    const std::string prefix = src.substr(0, src.rfind("X1199 "));
    for (int i = 0; i < 400; ++i) {
        std::string next = prefix + "X1199 : int32 = " + std::to_string(i + 1000) + "\n";
        sess.update_document("compact.vsl", std::move(next), 1201);
    }
    check(sess.stats().compactions > 0, "append-only arena compacted after growth");
    const auto* doc = sess.find_document("compact.vsl");
    check(doc != nullptr, "compacted document still open");
    auto fresh = text::parse_text(doc->source);
    check(doc->model.structural_equals(fresh.model), "compacted model structural_equals fresh parse");
    check(vsl::hash_model(doc->model) == vsl::hash_model(fresh.model),
          "compacted model hash equals fresh parse");
    check(doc->root_hashes.size() == doc->model.root_entries.size(),
          "root hash cache stays aligned after compaction");
}

static void test_incremental_scale_200_files() {
    lsp::DocumentSession sess;
    sess.open_document("shared.vsl", "package /scale/shared\nVal : int32 = 100\n");
    for (int i = 0; i < 5; ++i) {
        sess.open_document("dep_" + std::to_string(i) + ".vsl",
                           "package /scale/dep_" + std::to_string(i) +
                               "\nusing /scale/shared\nV : int32 = ${Val}\n");
    }
    for (int i = 0; i < 194; ++i) {
        sess.open_document("indep_" + std::to_string(i) + ".vsl",
                           "package /scale/indep_" + std::to_string(i) +
                               "\nX : int32 = " + std::to_string(i) + "\n");
    }

    sess.reset_stats();
    auto t0 = std::chrono::steady_clock::now();
    sess.update_document("shared.vsl", "package /scale/shared\nVal : int32 = 200\n", 2);
    size_t flushed = sess.sync_dirty_documents();
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    check(flushed == 6, "200-file workspace: sync pulls edited doc + 5 dependents (194 untouched)");
    check(sess.stats().reanalyzed_docs == 6, "200-file workspace: total reanalyzed_docs == 6 (1 edited + 5 deps)");
    std::cout << "  [bench] 200-file incremental update + 5-dep sync: " << ms << " ms\n";
}

// ---------------------------------------------------------------------------
// 10. Entry-level Sema Cache + Reverse Dependency Closure + Fresh-Parse Parity
// ---------------------------------------------------------------------------
static void test_entry_level_sema_cache_and_fresh_parse_parity() {
    profile::ProfileIndex prof;
    sema::SemaEntryCache cache;

    auto assert_parity = [&](const std::string& label, const std::string& src) {
        auto parsed = text::parse_text(src);
        sema::SemaResult inc = sema::analyze(parsed.model, prof, {}, nullptr, nullptr, &cache);
        sema::SemaResult fresh = sema::analyze(parsed.model, prof, {}, nullptr, nullptr, nullptr);

        bool eq = (inc.diags.size() == fresh.diags.size() &&
                   inc.evaluated.size() == fresh.evaluated.size() &&
                   inc.resolved_targets.size() == fresh.resolved_targets.size() &&
                   inc.materialized_fields.size() == fresh.materialized_fields.size() &&
                   inc.graph.edges.size() == fresh.graph.edges.size());
        if (eq) {
            for (const auto& [k, v] : fresh.evaluated) {
                auto it = inc.evaluated.find(k);
                if (it == inc.evaluated.end() || it->second.to_string() != v.to_string()) {
                    eq = false;
                    break;
                }
            }
        }
        check(eq, "SemaEntryCache matches fresh analyze() 100%: " + label);
        return inc;
    };

    auto make_doc = [](int base_a, int indep_5, bool with_future, bool omit_a) {
        std::string s = "package /entry_cache\n";
        for (int i = 0; i < 30; ++i) {
            s += "Indep_" + std::to_string(i) + " : int32 = " +
                 std::to_string(i == 5 ? indep_5 : i * 10) + "\n";
        }
        if (!omit_a) s += "A : int32 = " + std::to_string(base_a) + "\n";
        s += "B : int32 = ${A}\n";
        s += "C : string = \"val=${B}\"\n";
        s += "LateRef : int32 = ${FutureVal}\n";
        if (with_future) s += "FutureVal : int32 = 777\n";
        return s;
    };

    // Initial cold fill
    (void)assert_parity("cold fill", make_doc(10, 50, false, false));
    check(cache.last_cached_roots == 0 && cache.last_recomputed_roots == 34,
          "cold fill recomputes all 34 roots");

    // Edit 1 independent entry (Indep_5): only 1 root recomputed, 33 cached!
    (void)assert_parity("edit single independent root", make_doc(10, 999, false, false));
    check(cache.last_recomputed_roots == 1 && cache.last_cached_roots == 33,
          "single independent edit hits Entry-level Sema cache (33 cached, 1 recomputed)");

    // Edit A: transitive reverse closure recomputes A, B, C (3 roots), 31 cached!
    auto res_a = assert_parity("edit A -> transitive B, C", make_doc(42, 999, false, false));
    check(cache.last_recomputed_roots == 3 && cache.last_cached_roots == 31,
          "transitive reverse closure recomputes only {A, B, C} (31 cached)");
    check(res_a.evaluated["/entry_cache/C"].to_string() == "val=42",
          "transitive eval C updated to val=42");

    // Add FutureVal: LateRef (which had unresolved ref) must be invalidated and now resolve to 777!
    auto res_fut = assert_parity("add FutureVal resolves LateRef", make_doc(42, 999, true, false));
    check(res_fut.evaluated["/entry_cache/LateRef"].to_string() == "777",
          "adding FutureVal invalidates previously unresolved LateRef");
    check(cache.last_cached_roots >= 30,
          "adding FutureVal keeps >= 30 unrelated roots cached");

    // Delete A: B and C must report unresolved errors matching fresh analyze()
    auto res_del = assert_parity("delete A invalidates B, C", make_doc(42, 999, true, true));
    check(!res_del.diags.empty(), "deleting A produces unresolved diagnostics on dependents");
}

static void test_sema_cache_workspace_dependency() {
    profile::ProfileIndex prof = profile::ProfileIndex::with_bootstrap();
    sema::Workspace ws;
    auto base1 = text::parse_text("package /c/base\nPort : int32 = 1\n").model;
    (void)ws.update_document("base.vsl", base1);

    sema::SemaEntryCache cache;
    const std::string src =
        "package /c/use\nusing /c/base\nLocal : int32 = 7\nA : int32 = ${Port}\n";
    auto parsed = text::parse_text(src);
    auto inc1 = sema::analyze(parsed.model, prof, {}, &ws, nullptr, &cache);
    check(inc1.evaluated["/c/use/A"].to_string() == "1",
          "workspace sema cache: initial A == 1");
    check(cache.last_cached_roots == 0 && cache.last_recomputed_roots == 2,
          "workspace sema cache: cold fill recomputes both roots");

    auto base2 = text::parse_text("package /c/base\nPort : int32 = 2\n").model;
    (void)ws.update_document("base.vsl", base2);
    auto inc2 = sema::analyze(parsed.model, prof, {}, &ws, nullptr, &cache);
    check(inc2.evaluated["/c/use/A"].to_string() == "2",
          "workspace sema cache: A updates after workspace export change");
    check(cache.last_cached_roots == 1 && cache.last_recomputed_roots == 1,
          "workspace sema cache: only workspace-dependent root is recomputed");

    auto fresh = sema::analyze(parsed.model, prof, {}, &ws, nullptr, nullptr);
    check(inc2.evaluated["/c/use/A"].to_string() == fresh.evaluated["/c/use/A"].to_string(),
          "workspace sema cache: workspace-dependent result matches fresh analyze");
    check(inc2.diags.size() == fresh.diags.size(),
          "workspace sema cache: diagnostics match fresh analyze");

    lsp::DocumentSession session;
    session.open_document("values.vsl", "package /values\nValues = [1, 2]\n");
    session.open_document("use.vsl", "package /use\nusing /values\nRead : int32 = ${Values.#1}\n");
    const auto initial = session.hover("use.vsl", "/use/Read");
    check(initial && initial->evaluated_value == "2", "workspace evaluates an indexed element");
    session.update_document("values.vsl", "package /values\nValues = [1, 3]\n", 2);
    check(session.is_dirty("use.vsl"), "a changed list element invalidates its consumers");
    const auto updated = session.hover("use.vsl", "/use/Read");
    check(updated && updated->evaluated_value == "3", "incremental indexed evaluation does not reuse a stale value");
}

int main() {
    test_workspace_changed_entries_and_dependents();
    test_lsp_incremental_recomputation_and_lazy_eval();
    test_workspace_vector_structural_edits();
    test_project_scan_and_shard_cache();
    test_project_profile_preamble_cache();
    test_project_cache_roundtrip();
    test_file_stamp_freshness();
    test_model_compaction_after_many_edits();
    test_incremental_scale_200_files();
    test_entry_level_sema_cache_and_fresh_parse_parity();
    test_sema_cache_workspace_dependency();

    std::cout << "Incremental recomputation tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
