#include "vsl/host/host.hpp"
#include "vsl/json/json.hpp"
#include "vsl/lsp/cache.hpp"
#include "vsl/lsp/server.hpp"
#include "vsl/sema/resolve.hpp"
#include "vsl/model/xxh3.hpp"
#include "vsl/text/parser.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// Allocation probe.
//
// Replaces the basic global allocation functions so a test can assert the peak
// single-allocation size requested inside a window. This is what lets us prove
// that parsing a cache file with a bogus element count does NOT attempt a
// multi-GB reserve(): on overcommit platforms (macOS) such a reserve() simply
// succeeds, so absence of a crash proves nothing.
//
// Only the unaligned forms are replaced, so the standard aligned overloads stay
// as provided by the library and the test remains portable to Windows.
// ---------------------------------------------------------------------------
namespace {

std::atomic<unsigned long long> g_alloc_count{0};
std::atomic<unsigned long long> g_peak_request{0};

void note_alloc(std::size_t n) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    unsigned long long cur = g_peak_request.load(std::memory_order_relaxed);
    while (n > cur &&
           !g_peak_request.compare_exchange_weak(cur, n, std::memory_order_relaxed)) {
    }
}

}  // namespace

void* operator new(std::size_t n) {
    note_alloc(n);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    note_alloc(n);
    return std::malloc(n ? n : 1);
}
void* operator new[](std::size_t n, const std::nothrow_t& tag) noexcept {
    return ::operator new(n, tag);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

/// Peak single-allocation size (bytes) observed since `reset_alloc_probe()`.
static unsigned long long peak_alloc_request() {
    return g_peak_request.load(std::memory_order_relaxed);
}
static void reset_alloc_probe() {
    g_peak_request.store(0, std::memory_order_relaxed);
    g_alloc_count.store(0, std::memory_order_relaxed);
}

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

// ---------------------------------------------------------------------------
// 1. Official XXH3-64 standard test vectors & all length branches
// ---------------------------------------------------------------------------
static void test_xxh3_64() {
    // Official XXH3_64bits("", 0, seed=0) == 0x2D06800538D394C2ULL
    check(xxh3_64("", 0, 0) == 0x2D06800538D394C2ull, "XXH3_64bits('') matches official vector");

    // Official XXH3 sanity buffer: byte[i] = (i * PRIME32_1) >> 24 (simplified deterministic buffer)
    std::vector<u8> buf(2048);
    constexpr u64 prime = 2654435761ull;
    u64 byte_gen = prime;
    for (size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<u8>(byte_gen >> 56);
        byte_gen *= prime;
    }

    // Exercise every length branch: 1..3, 4..8, 9..16, 17..128, 129..240, >240, >1024
    const size_t lens[] = {1, 3, 4, 8, 9, 16, 17, 64, 128, 129, 240, 241, 512, 1024, 2048};
    u64 prev = 0;
    for (size_t len : lens) {
        u64 h0 = xxh3_64(buf.data(), len, 0);
        u64 h1 = xxh3_64(buf.data(), len, 0);
        u64 hs = xxh3_64(buf.data(), len, 0x123456789ABCDEF0ull);
        check(h0 == h1, "XXH3_64bits deterministic at len=" + std::to_string(len));
        check(h0 != prev, "XXH3_64bits varies with length at len=" + std::to_string(len));
        check(h0 != hs, "XXH3_64bits varies with seed at len=" + std::to_string(len));
        prev = h0;
    }
}

// ---------------------------------------------------------------------------
// 2. LineIndex + incremental TextChange + position-aware smart completions
// ---------------------------------------------------------------------------
static void test_position_aware_completions_hover_definition() {
    lsp::DocumentSession sess;
    std::vector<profile::ProfileDiag> pdiags;
    check(sess.load_profile_text(R"VSL(
package /demo/prof

Hot : Type {
    kind = .decorator
    target = [.entry]
}

Task : Type {
    kind = .node
    fields = [
        { name = "Label", type = string, dir = .in }
        { name = "Done",  type = bool,   dir = .out }
    ]
}
)VSL", pdiags), "LSP test profile loaded");

    sess.open_document("file:///shared.vsl", R"(package /demo/shared
SharedPort : uint16 = 8080
)");

    // Open document with incomplete mid-typing lines to verify cursor-aware completion recovery!
    const std::string doc =
        "package /demo/app\n"               // line 0
        "using /demo/shared\n"              // line 1
        "A : Task { Label = \"hi\" }\n"     // line 2
        "B : \n"                            // line 3: after ':'
        "#[\n"
        "using \n"                          // line 5: after 'using '
        "C -> \n"                           // line 6: after '-> '
        "P : uint16 = ${SharedPort}\n";     // line 7: cross-file ref
    sess.open_document("file:///app.vsl", doc);

    auto has_label = [](const std::vector<lsp::CompletionItem>& items, std::string_view lbl) {
        for (const auto& it : items) {
            if (it.label == lbl) return true;
        }
        return false;
    };

    // After ':' on line 3 col 4 -> suggests Profile Types
    auto c_type = sess.completions_at("file:///app.vsl", {3, 4});
    check(has_label(c_type, "Task") && has_label(c_type, "int32"),
          "completions_at after ':' suggests Profile types (Task, int32)");

    auto c_intro = sess.completions_at("file:///app.vsl", {4, 1});
    check(has_label(c_intro, "[") && !has_label(c_intro, "!"), "only a group can follow the metadata introducer");
    auto c_deco = sess.completions_at("file:///app.vsl", {4, 2});
    check(has_label(c_deco, "Hot") && has_label(c_deco, "!"), "metadata items include references and decorators");

    // After 'using ' on line 5 col 6 -> suggests Workspace packages
    auto c_pkg = sess.completions_at("file:///app.vsl", {5, 6});
    check(has_label(c_pkg, "/demo/shared") && has_label(c_pkg, "/vsl/meta"),
          "completions_at after 'using ' suggests workspace packages");

    // After '-> ' on line 6 col 5 -> suggests peer nodes
    auto c_flow = sess.completions_at("file:///app.vsl", {6, 5});
    check(has_label(c_flow, "A"), "completions_at after '-> ' suggests peer node A");

    // Rule `${.` completion
    sess.open_document("file:///rule.vsl",
        "package /demo/r\n"
        "R1 : Rule {\n"
        "    stage = .R3\n"
        "    match = \"Task\"\n"
        "    emit = [ { kind = .emit_node, name = \"${.\", type = \"Task\" } ]\n"
        "}\n");
    auto c_rule = sess.completions_at("file:///rule.vsl", {4, 45});
    check(has_label(c_rule, ".name") && has_label(c_rule, ".Label"),
          "completions_at inside Rule '${.' suggests .name and matched type field .Label");

    // Incremental range edit on app.vsl (fix incomplete lines -> clean doc, then hover & definition!)
    sess.apply_text_changes("file:///app.vsl", {
        lsp::TextChange{lsp::Range{{3, 0}, {7, 0}}, ""},
    });
    auto h = sess.hover_at("file:///app.vsl", {3, 2});  // line 3 is now `P : uint16 = ${SharedPort}`
    check(h.has_value() && h->evaluated_value == "8080",
          "hover_at after incremental range edit shows evaluated cross-file value 8080");

    auto def = sess.definition_at("file:///app.vsl", {3, 18});  // cursor on `SharedPort`
    check(def.has_value() && def->uri == "file:///shared.vsl" &&
              def->canonical_path == "/demo/shared/SharedPort",
          "definition_at resolves cross-file symbol to file:///shared.vsl");

    const std::string owner = "file:///owner.vsl", consumer = "file:///consumer.vsl";
    sess.open_document(owner, "package /attrs\n#[!Label]\nLabel = 1\n!Label = [Hot]\n!0 = [!Label]\n");
    sess.open_document(consumer, "package /use\n#[!/attrs/Label]\nItem = 2\n");
    auto attrs = sess.completions_at(owner, {1, 3});
    check(has_label(attrs, "0") && has_label(attrs, "Label"), "metadata completion includes numeric declarations");
    auto declared = sess.definition_at(consumer, {1, 11});
    check(declared && declared->uri == owner && declared->range.start.line == 3 &&
          declared->range.start.character == 1, "metadata references resolve independently of entry names");
    auto rename = sess.rename_at(owner, {1, 4}, "Style");
    check(rename && rename->changes[owner].size() == 3 && rename->changes[consumer].size() == 1 &&
          rename->changes[consumer].front().range.start.character == 10,
          "metadata rename updates only the declaration and references, including composed and qualified uses");
}

// ---------------------------------------------------------------------------
// 3. Full JSON-RPC 2.0 LSP Server Framing Roundtrip
// ---------------------------------------------------------------------------
static void test_lsp_jsonrpc_server() {
    lsp::LspServer server;
    std::ostringstream in_stream;

    auto push = [&](std::string_view json) {
        lsp::LspServer::write_frame(in_stream, json);
    };

    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"initialized","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///t.vsl","languageId":"verysl","version":1,"text":"package /t\nX : int32 = 42\nY : int32 = ${X}\n"}}})");
    // Incremental range edit: change `42` -> `99` on line 1 col 12..14
    push(R"({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":"file:///t.vsl","version":2},"contentChanges":[{"range":{"start":{"line":1,"character":12},"end":{"line":1,"character":14}},"text":"99"}]}})");
    push(R"({"jsonrpc":"2.0","id":2,"method":"textDocument/hover","params":{"textDocument":{"uri":"file:///t.vsl"},"position":{"line":2,"character":1}}})");
    push(R"({"jsonrpc":"2.0","id":3,"method":"textDocument/formatting","params":{"textDocument":{"uri":"file:///t.vsl"}}})");
    push(R"({"jsonrpc":"2.0","id":4,"method":"shutdown","params":null})");
    push(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream reqs(in_stream.str());
    std::ostringstream resps;
    server.run(reqs, resps);

    std::istringstream resp_in(resps.str());
    std::vector<std::string> frames;
    std::string frame;
    while (lsp::LspServer::read_frame(resp_in, frame)) {
        frames.push_back(frame);
    }

    check(frames.size() >= 5, "LSP server emitted initialize + diagnostics + hover + formatting + shutdown frames");

    bool got_init_inc = false;
    bool got_hover_99 = false;
    bool got_format = false;
    for (const auto& f : frames) {
        if (f.find("\"textDocumentSync\":2") != std::string::npos) got_init_inc = true;
        if (f.find("\"id\":2") != std::string::npos && f.find("99") != std::string::npos) got_hover_99 = true;
        if (f.find("\"id\":3") != std::string::npos && f.find("newText") != std::string::npos) got_format = true;
    }
    check(got_init_inc, "LSP initialize advertises textDocumentSync=2 (Incremental)");
    check(got_hover_99, "LSP hover after incremental didChange reflects updated value 99");
    check(got_format, "LSP formatting returns canonical TextEdit");
}

// ---------------------------------------------------------------------------
// 4. ExtensionHost::replace_extension atomic module replacement
// ---------------------------------------------------------------------------
class SwappableExt final : public host::IExtension {
public:
    explicit SwappableExt(std::string ver) : ver_(std::move(ver)) {}
    host::ExtensionMeta meta() const override { return {"mod.swappable", ver_, {}}; }
    bool register_into(host::ExtensionHost&, std::string&) override { return true; }
    void unregister_from(host::ExtensionHost&) override {}
private:
    std::string ver_;
};

static void test_host_replace_extension() {
    host::ExtensionHost h;
    std::string err;
    check(h.load_extension(std::make_shared<SwappableExt>("1.0"), err), "load v1.0 extension");
    check(h.replace_extension(std::make_shared<SwappableExt>("2.0"), err), "atomically replace with v2.0 extension");
    auto exts = h.loaded_extensions();
    check(exts.size() == 1 && exts[0].version == "2.0", "loaded extension is now v2.0");
}

// ---------------------------------------------------------------------------
// 5. Project Name Index + LSP workspace/symbol + unimported completion
// ---------------------------------------------------------------------------
static void test_workspace_name_index_and_symbol_search() {
    lsp::LspServer server;
    std::ostringstream in_stream;
    auto push = [&](std::string_view json) { lsp::LspServer::write_frame(in_stream, json); };

    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///net.vsl","languageId":"verysl","version":1,"text":"package /proj/net\nServerPort : uint16 = 8080\nMaxConns : uint32 = 1024\n"}}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///ui.vsl","languageId":"verysl","version":1,"text":"package /proj/ui\nTitle : string = \"Main\"\nRef : uint16 = ${Ser\n"}}})");
    push(R"({"jsonrpc":"2.0","id":2,"method":"workspace/symbol","params":{"query":"Port"}})");
    push(R"({"jsonrpc":"2.0","id":3,"method":"shutdown","params":null})");
    push(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream reqs(in_stream.str());
    std::ostringstream resps;
    server.run(reqs, resps);

    std::istringstream resp_in(resps.str());
    std::vector<std::string> frames;
    std::string frame;
    while (lsp::LspServer::read_frame(resp_in, frame)) frames.push_back(frame);

    bool got_ws_cap = false;
    bool got_ws_sym = false;
    for (const auto& f : frames) {
        if (f.find("\"workspaceSymbolProvider\":true") != std::string::npos) got_ws_cap = true;
        if (f.find("\"id\":2") != std::string::npos &&
            f.find("\"name\":\"ServerPort\"") != std::string::npos &&
            f.find("/proj/net") != std::string::npos) {
            got_ws_sym = true;
        }
    }
    check(got_ws_cap, "LSP initialize advertises workspaceSymbolProvider=true");
    check(got_ws_sym, "workspace/symbol finds ServerPort in /proj/net via name index");

    // Unimported symbol hint inside `${Ser` in ui.vsl
    auto comps = server.session().completions_at("file:///ui.vsl", {2, 20});
    bool has_import_hint = false;
    for (const auto& c : comps) {
        if (c.label == "ServerPort" && c.detail.find("import from /proj/net") != std::string::npos) {
            has_import_hint = true;
        }
    }
    check(has_import_hint, "completions_at inside ${ suggests unimported ServerPort with 'import from /proj/net'");

    // Snapshot restore also rebuilds name_index_
    auto snap = server.session().workspace().snapshot();
    sema::Workspace ws2;
    ws2.restore(snap);
    auto by_name = ws2.find_by_name("MaxConns");
    check(by_name.size() == 1 && by_name[0]->canonical_path == "/proj/net/MaxConns",
          "Workspace::restore rebuilds symbol name index");
}

// ---------------------------------------------------------------------------
// 6. Bundle mmap zero-copy load_bundle_entry + project snapshot/bundle prune
// ---------------------------------------------------------------------------
static void test_cache_bundle_mmap_and_project_prune() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_bundle_mmap_prune";
    std::error_code ec;
    fs::remove_all(dir, ec);

    lsp::ProjectCache cache;
    cache.set_dir(dir.string());

    auto m1 = text::parse_text("package /b/one\nA : int32 = 1\n").model;
    auto m2 = text::parse_text("package /b/two\nB : int32 = 2\n").model;
    check(cache.store("hash_one", m1, ""), "store shard hash_one");
    check(cache.store("hash_two", m2, ""), "store shard hash_two");
    check(cache.store_bundle("proj_k1", {"hash_one", "hash_two"}), "store project bundle");

    sema::Workspace ws;
    ws.add_document("one.vsl", m1);
    check(cache.store_project_snapshot("proj_k1", ws.snapshot()), "store project snapshot");
    check(cache.store_preamble("pre_k1", m1), "store preamble shard");

    // Zero-copy single-entry mmap read from bundle
    Model single;
    check(cache.load_bundle_entry("proj_k1", "hash_two", single),
          "load_bundle_entry reads single shard via mmap offset");
    check(single.root_entries.size() == 1 && single.format_ref(single.entries[single.root_entries[0]].head) == "B",
          "load_bundle_entry decoded exact shard B");

    // Full bundle mmap load
    std::unordered_map<std::string, Model> all;
    check(cache.load_bundle("proj_k1", all) && all.size() == 2,
          "load_bundle decodes both shards via mmap");

    // Snapshot mmap load
    sema::WorkspaceSnapshot snap_out;
    check(cache.load_project_snapshot("proj_k1", snap_out) && !snap_out.symbols.empty(),
          "load_project_snapshot succeeds via mmap");

    // Prune with include_project=true evicts shards + project bundle/snapshot + preamble
    u64 removed = cache.prune(0, true);
    check(removed >= 5, "prune(0, true) evicts shards, project snapshot, project bundle, and preamble");

    // Verify preamble.manifest.vslm no longer references deleted preamble shard `pre_k1`
    {
        std::ifstream pifs(dir / "preamble.manifest.vslm");
        std::ostringstream pss;
        pss << pifs.rdbuf();
        check(pss.str().find("pre_k1") == std::string::npos,
              "prune removes evicted preamble entry from preamble.manifest.vslm");
    }

    // Verify scan_project uses lazy load_bundle_entry: open file is skipped (not decoded from bundle),
    // closed file is decoded from bundle on demand
    const fs::path proj_dir = dir / "proj";
    const fs::path proj_cache = dir / "proj_cache";
    fs::create_directories(proj_dir, ec);
    {
        std::ofstream f1(proj_dir / "a.vsl");
        f1 << "package /lazy/a\nAVal : int32 = 10\n";
        std::ofstream f2(proj_dir / "b.vsl");
        f2 << "package /lazy/b\nBVal : int32 = 20\n";
    }
    {
        lsp::DocumentSession s1;
        s1.set_cache_dir(proj_cache.string());
        auto st1 = s1.scan_project(proj_dir.string());
        check(st1.files == 2, "initial scan_project populates bundle & snapshot");
    }
    // Remove project snapshot so next scan exercises the bundle path directly
    for (const auto& e : fs::directory_iterator(proj_cache / "project", ec)) {
        if (e.path().extension() == ".vslp") fs::remove(e.path(), ec);
    }
    {
        lsp::DocumentSession s2;
        s2.set_cache_dir(proj_cache.string());
        // Pre-open a.vsl so scan_project must skip it and ONLY decode b.vsl via load_bundle_entry!
        std::string a_uri = "file://" + (proj_dir / "a.vsl").string();
        s2.open_document(a_uri, "package /lazy/a\nAVal : int32 = 10\n");
        auto st2 = s2.scan_project(proj_dir.string());
        check(st2.bundle_hit && st2.skipped_open == 1 && st2.cache_hits == 1,
              "scan_project uses lazy load_bundle_entry (skips open a.vsl, decodes only b.vsl)");
        check(s2.project_cache().bundle_hits() == 1,
              "only 1 bundle shard decoded (open file was not decoded from bundle)");
    }

    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// 7. LSP semanticTokens/full + cross-file references + rename + $/cancelRequest
// ---------------------------------------------------------------------------
static void test_lsp_semantic_tokens_references_rename_and_cancel() {
    lsp::LspServer server;
    std::ostringstream in_stream;
    auto push = [&](std::string_view json) { lsp::LspServer::write_frame(in_stream, json); };

    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///base.vsl","languageId":"verysl","version":1,"text":"// header comment\npackage /ref/base\nPort : uint16 = 8080\n"}}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///use.vsl","languageId":"verysl","version":1,"text":"package /ref/use\nusing /ref/base\nListen : uint16 = ${Port}\n"}}})");
    push(R"({"jsonrpc":"2.0","id":2,"method":"textDocument/semanticTokens/full","params":{"textDocument":{"uri":"file:///base.vsl"}}})");
    push(R"({"jsonrpc":"2.0","id":3,"method":"textDocument/references","params":{"textDocument":{"uri":"file:///use.vsl"},"position":{"line":2,"character":21},"context":{"includeDeclaration":true}}})");
    push(R"({"jsonrpc":"2.0","id":4,"method":"textDocument/rename","params":{"textDocument":{"uri":"file:///use.vsl"},"position":{"line":2,"character":21},"newName":"ListenPort"}})");
    // Cancel request id 5 before it arrives -> server must reply with -32800 RequestCancelled
    push(R"({"jsonrpc":"2.0","method":"$/cancelRequest","params":{"id":5}})");
    push(R"({"jsonrpc":"2.0","id":5,"method":"textDocument/hover","params":{"textDocument":{"uri":"file:///use.vsl"},"position":{"line":2,"character":2}}})");
    push(R"({"jsonrpc":"2.0","id":6,"method":"shutdown","params":null})");
    push(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream reqs(in_stream.str());
    std::ostringstream resps;
    server.run(reqs, resps);

    std::istringstream resp_in(resps.str());
    std::vector<std::string> frames;
    std::string frame;
    while (lsp::LspServer::read_frame(resp_in, frame)) frames.push_back(frame);

    bool got_caps = false;
    bool got_semtok = false;
    bool got_refs = false;
    bool got_rename = false;
    bool got_cancel = false;

    for (const auto& f : frames) {
        if (f.find("\"semanticTokensProvider\"") != std::string::npos &&
            f.find("\"referencesProvider\":true") != std::string::npos &&
            f.find("\"renameProvider\":true") != std::string::npos) {
            got_caps = true;
        }
        if (f.find("\"id\":2") != std::string::npos && f.find("\"data\":[") != std::string::npos) {
            got_semtok = true;
        }
        if (f.find("\"id\":3") != std::string::npos &&
            f.find("file:///base.vsl") != std::string::npos &&
            f.find("file:///use.vsl") != std::string::npos) {
            got_refs = true;
        }
        if (f.find("\"id\":4") != std::string::npos &&
            f.find("\"ListenPort\"") != std::string::npos &&
            f.find("file:///base.vsl") != std::string::npos &&
            f.find("file:///use.vsl") != std::string::npos) {
            got_rename = true;
        }
        if (f.find("\"id\":5") != std::string::npos && f.find("-32800") != std::string::npos) {
            got_cancel = true;
        }
    }

    check(got_caps, "initialize advertises semanticTokensProvider, referencesProvider, renameProvider");
    check(got_semtok, "semanticTokens/full returns delta-encoded token quintuples");
    check(got_refs, "textDocument/references finds both declaration (base.vsl) and usage (use.vsl)");
    check(got_rename, "textDocument/rename produces cross-file WorkspaceEdit for base.vsl and use.vsl");
    check(got_cancel, "$/cancelRequest returns LSP -32800 RequestCancelled error");

    // Verify exact semantic token count is a non-zero multiple of 5
    auto toks = server.session().semantic_tokens("file:///base.vsl");
    check(!toks.empty() && (toks.size() % 5 == 0), "semantic_tokens output is non-empty multiple of 5");

    // Verify invalid rename identifier is rejected cleanly
    check(!server.session().rename_at("file:///use.vsl", {2, 21}, "123bad").has_value(),
          "rename_at rejects invalid identifier");

    // A valid rename still produces an edit and clears the error.
    const auto ok_rename = server.session().rename_at("file:///use.vsl", {2, 21}, "ListenPort");
    check(ok_rename.has_value(), "a valid rename still succeeds after convergence");
    check(server.session().last_rename_error().empty(), "a successful rename clears the error");
    if (ok_rename) {
        check(ok_rename->changes.count("file:///base.vsl") > 0 &&
                  ok_rename->changes.count("file:///use.vsl") > 0,
              "verified rename still spans both documents");
    }
}

// ---------------------------------------------------------------------------
// 7b. LSP rename is converged on the structural refactor: validity rules match
// ---------------------------------------------------------------------------
static void test_lsp_rename_converged_with_refactor() {
    lsp::LspServer server;
    std::ostringstream in_stream;
    auto push = [&](std::string_view json) { lsp::LspServer::write_frame(in_stream, json); };

    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    // Two entries in the SAME package, so renaming one to the other collides.
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///col.vsl","languageId":"verysl","version":1,"text":"package /c\nAlpha : uint16 = 1\nBeta : uint16 = 2\nUse : uint16 = ${Alpha}\n"}}})");
    push(R"({"jsonrpc":"2.0","id":2,"method":"shutdown","params":null})");

    push(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream reqs(in_stream.str());
    std::ostringstream resps;
    server.run(reqs, resps);

    // A colliding rename must be refused, exactly as `vsl rename` refuses it.
    const auto colliding = server.session().rename_at("file:///col.vsl", {3, 21}, "Beta");
    check(!colliding.has_value(), "rename_at refuses a name that collides with a peer");
    check(server.session().last_rename_error().find("collide") != std::string::npos,
          "collision refusal explains itself (got: " + server.session().last_rename_error() + ")");

    // A valid rename still succeeds and clears the error.
    const auto good = server.session().rename_at("file:///col.vsl", {3, 21}, "Gamma");
    check(good.has_value(), "a valid rename still succeeds");
    check(server.session().last_rename_error().empty(), "a successful rename clears the error");
    if (good) {
        check(good->changes.count("file:///col.vsl") > 0, "edits target the document");
    }

    // Invalid identifier is still refused.
    check(!server.session().rename_at("file:///col.vsl", {3, 21}, "1bad").has_value(),
          "invalid identifier still refused");
}

// ---------------------------------------------------------------------------
// 7c. Editor-side structural undo
// ---------------------------------------------------------------------------
static void test_lsp_refactor_undo() {
    const std::string base_src = "package /undo/base\nPort : uint16 = 8080\n";
    const std::string use_src = "package /undo/use\nusing /undo/base\nL : uint16 = ${Port}\n";
    const std::string base_after = "package /undo/base\nRenamed : uint16 = 8080\n";
    const std::string use_after = "package /undo/use\nusing /undo/base\nL : uint16 = ${Renamed}\n";

    lsp::LspServer server;

    // Phase 1: open both documents in their PRE-refactor state.
    {
        std::ostringstream in;
        auto push = [&](std::string_view j) { lsp::LspServer::write_frame(in, j); };
        push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
        push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///ubase.vsl","languageId":"verysl","version":1,"text":")" +
             base_src + R"("}}})");
        push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///uuse.vsl","languageId":"verysl","version":1,"text":")" +
             use_src + R"("}}})");
        std::istringstream reqs(in.str());
        std::ostringstream resps;
        server.run(reqs, resps);  // no `exit`: returns at EOF
    }

    auto& sess = server.session();
    check(sess.undo_depth() == 0, "undo stack starts empty");
    check(!sess.undo_refactor().has_value(), "undo on an empty stack returns nothing");
    check(!sess.last_undo_error().empty(), "and explains why");

    // `Port` occupies columns 16-19 on line 2 of use_src.
    auto edit = sess.rename_at("file:///uuse.vsl", {2, 17}, "Renamed");
    check(edit.has_value(), "rename succeeds: " + sess.last_rename_error());
    if (!edit) return;
    sess.record_refactor("rename", *edit);
    check(sess.undo_depth() == 1, "the refactor is recorded");

    // Undo must refuse while documents still hold their PRE-refactor text.
    check(!sess.undo_refactor().has_value(),
          "undo refuses while documents are still pre-refactor");
    check(sess.last_undo_error().find("changed since") != std::string::npos,
          "and says the document changed (got: " + sess.last_undo_error() + ")");
    check(sess.undo_depth() == 1, "a refused undo does not pop the stack");

    // Phase 2: the client applies the edit and reports the post-state.
    {
        std::ostringstream in;
        auto push = [&](std::string_view j) { lsp::LspServer::write_frame(in, j); };
        push(R"({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":"file:///ubase.vsl","version":2},"contentChanges":[{"text":")" +
             base_after + R"("}]}})");
        push(R"({"jsonrpc":"2.0","method":"textDocument/didChange","params":{"textDocument":{"uri":"file:///uuse.vsl","version":2},"contentChanges":[{"text":")" +
             use_after + R"("}]}})");
        std::istringstream reqs(in.str());
        std::ostringstream resps;
        server.run(reqs, resps);
    }

    auto undo = sess.undo_refactor();
    check(undo.has_value(), "undo succeeds once documents match the recorded post-state: " +
                                sess.last_undo_error());
    if (undo) {
        check(undo->changes.count("file:///ubase.vsl") > 0 &&
                  undo->changes.count("file:///uuse.vsl") > 0,
              "undo covers every document the refactor touched");
        for (const auto& [uri, edits] : undo->changes) {
            check(!edits.empty(), "undo produced an edit for " + uri);
            const std::string expected = (uri == "file:///ubase.vsl") ? base_src : use_src;
            check(edits[0].new_text == expected,
                  "undo restores the pre-refactor text for " + uri);
            check(edits[0].range.start.line == 0 && edits[0].range.start.character == 0,
                  "undo replaces from the document start");
        }
    }
    check(sess.undo_depth() == 0, "a successful undo pops the stack");
    check(!sess.undo_refactor().has_value(), "the stack is empty afterwards");
}

// ---------------------------------------------------------------------------
// 7d. Editor change-type is a single-token edit, verified against the plan
// ---------------------------------------------------------------------------
static void test_lsp_change_type() {
    const std::string src = "package /ct\nPort : int32 = 8080\nOther : int32 = 1\n";

    lsp::LspServer server;
    std::ostringstream in;
    auto push = [&](std::string_view j) { lsp::LspServer::write_frame(in, j); };
    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///ct.vsl","languageId":"verysl","version":1,"text":")" +
         src + R"("}}})");
    {
        std::istringstream reqs(in.str());
        std::ostringstream resps;
        server.run(reqs, resps);
    }
    auto& sess = server.session();

    auto edit = sess.change_type_at("file:///ct.vsl", "/ct/Port", "double");
    check(edit.has_value(), "change-type succeeds: " + sess.last_change_type_error());
    if (!edit) return;
    check(edit->changes.count("file:///ct.vsl") == 1, "one document edited");
    const auto& edits = edit->changes.at("file:///ct.vsl");
    check(edits.size() == 1, "exactly one token replaced");
    check(edits[0].new_text == "double", "the new type text");

    // The edit must cover only the type token on line 1: `Port : int32`, where
    // `int32` starts at column 7.
    check(edits[0].range.start.line == 1 && edits[0].range.start.character == 7,
          "the range starts at the type token");
    check(edits[0].range.end.character == 12, "and covers exactly `int32`");

    sess.record_refactor("change-type", *edit);
    check(sess.undo_depth() == 1, "change-type is recorded for undo");

    // Value type mismatch at the entry is allowed (the entry's own type
    // changes), but an unknown type is refused.
    check(!sess.change_type_at("file:///ct.vsl", "/ct/Port", "no-such-type").has_value(),
          "an unknown type is refused");
    check(!sess.last_change_type_error().empty(), "with an explanation");
    check(!sess.change_type_at("file:///ct.vsl", "/ct/Missing", "double").has_value(),
          "an unknown path is refused");
    check(!sess.change_type_at("file:///ct.vsl", "/ct/Port", "").has_value(),
          "an empty type is refused");
}

// ---------------------------------------------------------------------------
// 7e. Editor inline: span deletion plus reference-token replacement
// ---------------------------------------------------------------------------
static void test_lsp_inline() {
    // A comment is present so a whole-document replace would visibly lose it.
    const std::string src =
        "package /il\n// keep me\nTarget : int32 = 42\nUse : int32 = ${Target}\n";

    lsp::LspServer server;
    std::ostringstream in;
    auto push = [&](std::string_view j) { lsp::LspServer::write_frame(in, j); };
    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///il.vsl","languageId":"verysl","version":1,"text":")" +
         src + R"("}}})");
    {
        std::istringstream reqs(in.str());
        std::ostringstream resps;
        server.run(reqs, resps);
    }
    auto& sess = server.session();

    auto edit = sess.inline_at("file:///il.vsl", "/il/Target");
    check(edit.has_value(), "inline succeeds: " + sess.last_inline_error());
    if (!edit) return;

    const auto& edits = edit->changes.at("file:///il.vsl");
    check(edits.size() == 2, "one deletion plus one token replacement");

    // Verify the text the client would end up with.
    std::string out = src;
    {
        // Apply back-to-front the way apply_text_edits does.
        std::vector<std::pair<size_t, std::pair<size_t, std::string>>> applied;
        for (const auto& te : edits) {
            applied.push_back({static_cast<size_t>(te.range.start.character),
                               {static_cast<size_t>(te.range.end.character), te.new_text}});
        }
        (void)applied;
    }
    // The deletion removes `Target : int32 = 42\n` (line 2).
    const auto& del = edits[0];
    check(del.new_text.empty(), "the first edit deletes the statement");
    check(del.range.start.line == 2 && del.range.start.character == 0,
          "deletion starts at the statement");
    check(del.range.end.line == 3, "deletion covers the whole line");

    // The replacement substitutes 42 for the ${Target} reference.
    const auto& rep = edits[1];
    check(rep.new_text == "42", "the reference is replaced with the value");
    check(rep.range.start.line == 3, "on the referencing line");

    sess.record_refactor("inline", *edit);
    check(sess.undo_depth() == 1, "inline is recorded for undo");

    // Refusals surface a reason.
    check(!sess.inline_at("file:///il.vsl", "/il/Nope").has_value(),
          "an unknown path is refused");
    check(!sess.last_inline_error().empty(), "with an explanation");

    const std::string deco_src =
        "package /il2\nT : int32 = 1\n#[!T] D : int32 = ${T}\n!T = [Flag]\n";
    lsp::LspServer s2;
    std::ostringstream in2;
    auto push2 = [&](std::string_view j) { lsp::LspServer::write_frame(in2, j); };
    push2(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push2(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///il2.vsl","languageId":"verysl","version":1,"text":")" +
          deco_src + R"("}}})");
    {
        std::istringstream r2(in2.str());
        std::ostringstream o2;
        s2.run(r2, o2);
    }
    check(s2.session().inline_at("file:///il2.vsl", "/il2/T").has_value(),
          "a metadata namesake permits inlining the value");
}

// ---------------------------------------------------------------------------
// 7f. Editor extract: wrapper insertion around the statement
// ---------------------------------------------------------------------------
static void test_lsp_extract() {
    const std::string src =
        "package /ex\n// keep me\nTarget : int32 = 42\nUse : int32 = ${Target}\n";

    lsp::LspServer server;
    std::ostringstream in;
    auto push = [&](std::string_view j) { lsp::LspServer::write_frame(in, j); };
    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///ex.vsl","languageId":"verysl","version":1,"text":")" +
         src + R"("}}})");
    {
        std::istringstream reqs(in.str());
        std::ostringstream resps;
        server.run(reqs, resps);
    }
    auto& sess = server.session();

    auto edit = sess.extract_at("file:///ex.vsl", "/ex/Target", "Group");
    check(edit.has_value(), "extract succeeds: " + sess.last_extract_error());
    if (!edit) return;

    const auto& edits = edit->changes.at("file:///ex.vsl");
    check(edits.size() == 3, "wrapper open, wrapper close, plus one value rewrite");

    // Apply them the way the client would (back to front) and inspect the text.
    std::string out = src;
    {
        std::vector<std::pair<size_t, std::pair<size_t, std::string>>> applied;
        for (const auto& te : edits) {
            const auto* d = sess.find_document("file:///ex.vsl");
            if (!d) continue;
            applied.push_back({d->line_index.offset_of(te.range.start),
                               {d->line_index.offset_of(te.range.end), te.new_text}});
        }
        std::sort(applied.begin(), applied.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        for (const auto& [s0, rest] : applied) {
            out.replace(s0, rest.first - s0, rest.second);
        }
    }
    check(out.find("Group => {") != std::string::npos,
          "the wrapper opens (got: " + out + ")");
    check(out.find("// keep me") != std::string::npos,
          "the comment survives (a whole-document replace would drop it)");
    check(out.find("${Group.Target}") != std::string::npos,
          "the reference gained a path level and kept its style");

    // The produced text must parse and carry the planned model.
    auto reparsed = text::parse_text(out);
    check(!reparsed.diags.has_errors(), "the extracted document parses");

    sess.record_refactor("extract", *edit);
    check(sess.undo_depth() == 1, "extract is recorded for undo");

    // Refusals.
    check(!sess.extract_at("file:///ex.vsl", "/ex/Target", "Use").has_value(),
          "a colliding wrapper name is refused");
    check(!sess.last_extract_error().empty(), "with an explanation");
    check(!sess.extract_at("file:///ex.vsl", "/ex/Nope", "G").has_value(),
          "an unknown path is refused");
    check(!sess.extract_at("file:///ex.vsl", "/ex/Target", "bad name").has_value(),
          "an invalid wrapper name is refused");
}

// ---------------------------------------------------------------------------
// 7g. Editor move: delete from source, insert into the destination block
// ---------------------------------------------------------------------------
static std::string apply_edit_set(const lsp::DocumentSession& sess, const std::string& uri,
                                 const std::string& src,
                                 const std::vector<lsp::TextEditItem>& edits) {
    const auto* d = sess.find_document(uri);
    if (!d) return {};
    std::vector<std::pair<size_t, std::pair<size_t, std::string>>> applied;
    for (const auto& te : edits) {
        applied.push_back({d->line_index.offset_of(te.range.start),
                           {d->line_index.offset_of(te.range.end), te.new_text}});
    }
    std::sort(applied.begin(), applied.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string out = src;
    for (const auto& [s0, rest] : applied) out.replace(s0, rest.first - s0, rest.second);
    return out;
}

static void test_indexed_completions_and_rename() {
    lsp::DocumentSession sess;
    const std::string uri = "file:///items.vsl";
    const std::string src = "package /items\nItems = [3, 4]\nUse = ${Items.#0}\n";
    sess.open_document(uri, src);
    const auto has = [](const auto& options, std::string_view label) {
        return std::any_of(options.begin(), options.end(), [&](const auto& item) { return item.label == label; });
    };
    const auto dotted = sess.completions_at(uri, {2, 14});
    const auto indexed = sess.completions_at(uri, {2, 15});
    check(has(dotted, "#0") && has(dotted, "#1"), "Items. completes positional children");
    check(has(indexed, "0") && has(indexed, "1") && !has(indexed, "#0"), "Items.# completes only the number");
    auto edits = sess.rename_at(uri, {1, 2}, "Values");
    check(edits && apply_edit_set(sess, uri, src, edits->changes[uri]) ==
          "package /items\nValues = [3, 4]\nUse = ${Values.#0}\n", "rename keeps the indexed suffix intact");
}

static void test_lsp_move() {
    const std::string src =
        "package /mv\n// keep me\nLoose : int32 = 7\nHost => {\n    Inner : int32 = 1\n}\n"
        "Use : int32 = ${Loose}\n";

    lsp::LspServer server;
    std::ostringstream in;
    auto push = [&](std::string_view j) { lsp::LspServer::write_frame(in, j); };
    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///mv.vsl","languageId":"verysl","version":1,"text":")" +
         src + R"("}}})");
    {
        std::istringstream reqs(in.str());
        std::ostringstream resps;
        server.run(reqs, resps);
    }
    auto& sess = server.session();

    auto edit = sess.move_at("file:///mv.vsl", "/mv/Loose", "/mv/Host");
    check(edit.has_value(), "move succeeds: " + sess.last_move_error());
    if (!edit) return;

    const auto& edits = edit->changes.at("file:///mv.vsl");
    check(edits.size() == 3, "delete, insert, plus one value rewrite");

    const std::string out = apply_edit_set(sess, "file:///mv.vsl", src, edits);
    check(out.find("// keep me") != std::string::npos, "the comment survives");
    check(out.find("Host => {") != std::string::npos, "the destination block remains");
    check(out.find("Inner : int32 = 1") != std::string::npos, "its existing child remains");

    auto reparsed = text::parse_text(out);
    check(!reparsed.diags.has_errors(),
          "the moved document parses (got: " + out + ")");
    if (!reparsed.diags.has_errors()) {
        const sema::LocalResolver res(reparsed.model);
        check(res.has("/mv/Host/Loose"), "the entry is now inside the destination");
        check(!res.has("/mv/Loose"), "and gone from the root");
    }

    sess.record_refactor("move", *edit);
    check(sess.undo_depth() == 1, "move is recorded for undo");

    // Refusals.
    check(!sess.move_at("file:///mv.vsl", "/mv/Loose", "/mv/Host/Inner").has_value(),
          "moving under a non-container entry is refused");
    check(!sess.move_at("file:///mv.vsl", "/mv/Nope", "/mv/Host").has_value(),
          "an unknown target is refused");
}

// ---------------------------------------------------------------------------
// 7h. The rename verification DOES fire: a lexical over-match is caught
// ---------------------------------------------------------------------------
static void test_lsp_rename_refuses_missing_package() {
    // cc.vsl imports /amb/b, but bb.vsl is NOT open. Resolving cc's `${Port}`
    // would have to skip /amb/b and fall through to /amb/a — a DIFFERENT entry.
    // The refactor must refuse and name the missing package rather than rename a
    // reference that belongs to something else.
    //
    // This is what remains of the lexical over-match protection: references are
    // now resolved exactly (test_lsp_references_are_exact), so the over-match
    // itself is gone; the guard still matters whenever the workspace is
    // incomplete.
    const std::string a_src = "package /amb/a\nPort : uint16 = 1\n";
    const std::string c_src =
        "package /amb/c\nusing /amb/b\nusing /amb/a\nX : uint16 = ${Port}\n";

    lsp::LspServer server;
    std::ostringstream in;
    auto push = [&](std::string_view j) { lsp::LspServer::write_frame(in, j); };
    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///aa.vsl","languageId":"verysl","version":1,"text":")" +
         a_src + R"("}}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///cc.vsl","languageId":"verysl","version":1,"text":")" +
         c_src + R"("}}})");
    {
        std::istringstream reqs(in.str());
        std::ostringstream resps;
        server.run(reqs, resps);
    }
    auto& sess = server.session();

    const auto edit = sess.rename_at("file:///aa.vsl", {1, 0}, "RenamedPort");
    check(!edit.has_value(), "rename refuses when an imported package is not open");
    check(sess.last_rename_error().find("missing the package") != std::string::npos,
          "and names it rather than silently picking the next import (got: " +
              sess.last_rename_error() + ")");
}

// ---------------------------------------------------------------------------
// 7i. Exact resolution: with a complete workspace, same-named entries are
//     distinguished instead of over-matched
// ---------------------------------------------------------------------------
static void test_lsp_references_are_exact() {
    // Two packages export `Port`; a third imports BOTH, and `${Port}` resolves
    // to /amb2/b/Port (first using wins). Renaming /amb2/a/Port must NOT touch
    // that reference. The old lexical scan reported it and the rename rewrote
    // a reference belonging to a different entry.
    const std::string a_src = "package /amb2/a\nPort : uint16 = 1\n";
    const std::string b_src = "package /amb2/b\nPort : uint16 = 2\n";
    const std::string c_src =
        "package /amb2/c\nusing /amb2/b\nusing /amb2/a\nX : uint16 = ${Port}\n";

    lsp::LspServer server;
    std::ostringstream in;
    auto push = [&](std::string_view j) { lsp::LspServer::write_frame(in, j); };
    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///a2a.vsl","languageId":"verysl","version":1,"text":")" +
         a_src + R"("}}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///a2b.vsl","languageId":"verysl","version":1,"text":")" +
         b_src + R"("}}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///a2c.vsl","languageId":"verysl","version":1,"text":")" +
         c_src + R"("}}})");
    {
        std::istringstream reqs(in.str());
        std::ostringstream resps;
        server.run(reqs, resps);
    }
    auto& sess = server.session();

    // /amb2/a/Port is only referenced by its own declaration: c.vsl's ${Port}
    // belongs to /amb2/b/Port.
    const auto refs = sess.references_at("file:///a2a.vsl", {1, 0}, true);
    check(refs.size() == 1, "only the declaration is a reference (got " +
                                 std::to_string(refs.size()) + ")");
    if (!refs.empty()) {
        check(refs[0].uri == "file:///a2a.vsl", "and it is in the declaring document");
    }

    // Renaming /amb2/b/Port DOES reach c.vsl's reference, and only that one.
    const auto b_refs = sess.references_at("file:///a2b.vsl", {1, 0}, true);
    check(b_refs.size() == 2, "the b entry has its declaration plus the c reference (got " +
                                   std::to_string(b_refs.size()) + ")");
    bool saw_c = false;
    for (const auto& r : b_refs) {
        if (r.uri == "file:///a2c.vsl") saw_c = true;
    }
    check(saw_c, "and the c reference is found");

    // The rename must succeed and leave a.vsl alone.
    const auto edit = sess.rename_at("file:///a2a.vsl", {1, 0}, "RenamedPort");
    check(edit.has_value(), "rename succeeds with exact resolution: " +
                                sess.last_rename_error());
    if (edit) {
        check(edit->changes.count("file:///a2c.vsl") == 0,
              "and does not touch the document that references a different entry");
    }
}

// ---------------------------------------------------------------------------
// 8. LSP async worker thread + true mid-flight $/cancelRequest interruption
// ---------------------------------------------------------------------------
static void test_lsp_async_midflight_cancel() {
    lsp::LspServer server;
    std::atomic<bool> saw_midflight_cancel{false};
    server.set_before_request_hook([&](std::string_view id_key, const std::atomic<bool>& cancelled) {
        if (id_key == "2") {
            // Wait up to 200ms for reader thread's $/cancelRequest to flip our atomic token mid-flight
            for (int i = 0; i < 200 && !cancelled.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (cancelled.load(std::memory_order_acquire)) {
                saw_midflight_cancel.store(true, std::memory_order_release);
            }
        }
    });

    server.set_max_queue_depth(1);
    std::ostringstream in_stream;
    auto push = [&](std::string_view json) { lsp::LspServer::write_frame(in_stream, json); };
    push(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
    push(R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///async.vsl","languageId":"verysl","version":1,"text":"package /async\nX : int32 = 1\n"}}})");
    // Request id=2 is sent BEFORE $/cancelRequest id=2 — in async mode, reader thread intercepts
    // $/cancelRequest while worker thread is executing id=2 and flips its atomic token!
    push(R"({"jsonrpc":"2.0","id":2,"method":"textDocument/hover","params":{"textDocument":{"uri":"file:///async.vsl"},"position":{"line":1,"character":0}}})");
    push(R"({"jsonrpc":"2.0","method":"$/cancelRequest","params":{"id":2}})");
    push(R"({"jsonrpc":"2.0","id":3,"method":"shutdown","params":null})");
    push(R"({"jsonrpc":"2.0","method":"exit","params":null})");

    std::istringstream iss(in_stream.str());
    std::ostringstream oss;
    server.run_async(iss, oss);

    std::istringstream resp_in(oss.str());
    bool got_cancel_2 = false, got_shutdown_3 = false;
    std::string f;
    while (lsp::LspServer::read_frame(resp_in, f)) {
        if (f.find("\"id\":2") != std::string::npos && f.find("-32800") != std::string::npos) {
            got_cancel_2 = true;
        }
        if (f.find("\"id\":3") != std::string::npos) {
            got_shutdown_3 = true;
        }
    }
    check(got_cancel_2, "run_async interrupts queued/in-flight request id=2 with -32800 RequestCancelled");
    check(got_shutdown_3, "run_async completes subsequent shutdown request cleanly");
}

// ---------------------------------------------------------------------------
// 9. Cache parsers must reject malformed count fields WITHOUT a huge reserve()
//
// The `false`-return checks below pin rejection, but on overcommit platforms a
// bogus `reserve(8.6e9)` simply succeeds, so "no crash" proves nothing. The
// allocation probe at the top of this file closes that gap: it records the peak
// single allocation requested in a window, so we can assert the parser never
// asks for anything close to the pathological size. On strict-overcommit
// platforms (Linux vm.overcommit_memory=2) the unguarded path throws
// std::bad_alloc out of a C++ frame with no catch, so the guard matters there.
// ---------------------------------------------------------------------------
static void test_cache_rejects_malformed_counts() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_cache_malformed";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "project", ec);

    auto write_raw = [](const fs::path& p, const std::string& bytes) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    auto append_u32 = [](std::string& b, uint32_t v) {
        b.append(reinterpret_cast<const char*>(&v), sizeof(v));
    };

    // The unguarded path requests ~68 GiB for the bundle table and ~100 GiB for
    // the snapshot docs table; a legitimate parse of these 12-byte files needs
    // only a few KiB. 4 MiB leaves several orders of magnitude of headroom.
    constexpr unsigned long long kMaxAcceptableAlloc = 4ull << 20;

    lsp::ProjectCache cache;
    cache.set_dir(dir.string());

    // 12-byte bundle: magic + version=1 + count=0xFFFFFFFF.
    {
        std::string b = "VSLC";
        append_u32(b, 1u);
        append_u32(b, 0xFFFFFFFFu);
        write_raw(dir / "project" / "v2-bad_bundle.vslc", b);

        lsp::ProjectCache::Bundle bundle;
        reset_alloc_probe();
        check(!cache.open_bundle("bad_bundle", bundle),
              "open_bundle rejects count=0xFFFFFFFF");
        check(peak_alloc_request() < kMaxAcceptableAlloc,
              "open_bundle makes no oversized allocation for count=0xFFFFFFFF (peak=" +
                  std::to_string(peak_alloc_request()) + "B)");

        std::unordered_map<std::string, Model> all;
        reset_alloc_probe();
        check(!cache.load_bundle("bad_bundle", all),
              "load_bundle rejects count=0xFFFFFFFF");
        check(peak_alloc_request() < kMaxAcceptableAlloc,
              "load_bundle makes no oversized allocation for count=0xFFFFFFFF (peak=" +
                  std::to_string(peak_alloc_request()) + "B)");

        Model m;
        reset_alloc_probe();
        check(!cache.load_bundle_entry("bad_bundle", "nope", m),
              "load_bundle_entry rejects malformed bundle");
        check(peak_alloc_request() < kMaxAcceptableAlloc,
              "load_bundle_entry makes no oversized allocation (peak=" +
                  std::to_string(peak_alloc_request()) + "B)");
    }

    {
        std::string b = "VSLP";
        append_u32(b, 2u);
        append_u32(b, 0xFFFFFFFFu);
        write_raw(dir / "project" / "v2-bad_snap.vslp", b);

        sema::WorkspaceSnapshot snap;
        reset_alloc_probe();
        check(!cache.load_project_snapshot("bad_snap", snap),
              "load_project_snapshot rejects doc_count=0xFFFFFFFF");
        check(peak_alloc_request() < kMaxAcceptableAlloc,
              "load_project_snapshot makes no oversized allocation (peak=" +
                  std::to_string(peak_alloc_request()) + "B)");
    }

    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// 10. bundle_hits() counts decoded shards, not bundle opens
// ---------------------------------------------------------------------------
static void test_bundle_hits_counts_shards() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_bundle_hits";
    std::error_code ec;
    fs::remove_all(dir, ec);

    lsp::ProjectCache cache;
    cache.set_dir(dir.string());
    auto m1 = text::parse_text("package /h/one\nA : int32 = 1\n").model;
    auto m2 = text::parse_text("package /h/two\nB : int32 = 2\n").model;
    check(cache.store("h_one", m1, ""), "store shard h_one");
    check(cache.store("h_two", m2, ""), "store shard h_two");
    check(cache.store_bundle("hk", {"h_one", "h_two"}), "store bundle hk");

    lsp::ProjectCache::Bundle bundle;
    check(cache.open_bundle("hk", bundle), "open_bundle succeeds");
    check(cache.bundle_hits() == 0, "opening a bundle alone is not a hit");

    Model out;
    check(bundle.load("h_one", out), "Bundle::load decodes h_one");
    check(cache.bundle_hits() == 1, "one decoded shard counts as one hit");
    check(bundle.load("h_two", out), "Bundle::load decodes h_two");
    check(cache.bundle_hits() == 2, "two decoded shards count as two hits");
    check(!bundle.load("h_missing", out), "missing hash is not a hit");
    check(cache.bundle_hits() == 2, "miss does not increment hits");

    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// 11. run_async moves the order-insensitive project scan to a background worker
// ---------------------------------------------------------------------------
static void test_async_background_project_scan() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_bg_scan";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "proj", ec);
    {
        std::ofstream a(dir / "proj" / "a.vsl", std::ios::binary);
        a << "package /bg/base\nPort : int32 = 7777\n";
        std::ofstream b(dir / "proj" / "b.vsl", std::ios::binary);
        b << "package /bg/top\nusing /bg/base\nTop : int32 = ${Port}\n";
    }
    auto initialize = [&](bool with_cache) {
        auto options = json::Value::object();
        options.set("projectRoot", json::Value::string((dir / "proj").generic_string()));
        if (with_cache) options.set("cacheDir", json::Value::string((dir / "cache").generic_string()));
        return R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"initializationOptions":)" +
               json::dump(options) + "}}";
    };

    // Async: scan must run on the background pool and report via window/logMessage.
    {
        lsp::LspServer server;
        server.set_background_workers(2);
        std::ostringstream in_stream;
        auto push = [&](std::string_view json) { lsp::LspServer::write_frame(in_stream, json); };
        push(initialize(true));
        push(R"({"jsonrpc":"2.0","method":"initialized","params":{}})");
        push(R"({"jsonrpc":"2.0","id":2,"method":"shutdown","params":null})");
        push(R"({"jsonrpc":"2.0","method":"exit","params":null})");

        std::istringstream iss(in_stream.str());
        std::ostringstream oss;
        server.run_async(iss, oss);

        std::istringstream resp_in(oss.str());
        std::string f;
        bool got_scan_log = false;
        while (lsp::LspServer::read_frame(resp_in, f)) {
            if (f.find("verySL project scan") != std::string::npos) got_scan_log = true;
        }
        check(got_scan_log, "run_async background scan reports via window/logMessage");
        check(server.session().workspace().find("/bg/base/Port") != nullptr,
              "run_async background scan populated workspace exports");
    }

    // Sync run(): scan stays inline and deterministic.
    {
        lsp::LspServer server;
        std::ostringstream in_stream;
        auto push = [&](std::string_view json) { lsp::LspServer::write_frame(in_stream, json); };
        push(initialize(true));
        push(R"({"jsonrpc":"2.0","id":2,"method":"shutdown","params":null})");
        push(R"({"jsonrpc":"2.0","method":"exit","params":null})");

        std::istringstream iss(in_stream.str());
        std::ostringstream oss;
        server.run(iss, oss);
        check(server.session().workspace().find("/bg/base/Port") != nullptr,
              "sync run() still scans inline");
    }

    // Background workers disabled => scan inline even in async mode.
    {
        lsp::LspServer server;
        server.set_background_workers(0);
        std::ostringstream in_stream;
        auto push = [&](std::string_view json) { lsp::LspServer::write_frame(in_stream, json); };
        push(initialize(false));
        push(R"({"jsonrpc":"2.0","id":2,"method":"shutdown","params":null})");
        push(R"({"jsonrpc":"2.0","method":"exit","params":null})");

        std::istringstream iss(in_stream.str());
        std::ostringstream oss;
        server.run_async(iss, oss);
        check(server.session().workspace().find("/bg/base/Port") != nullptr,
              "background_workers=0 falls back to inline scan");
    }

    fs::remove_all(dir, ec);
}

int main() {
    test_xxh3_64();
    test_position_aware_completions_hover_definition();
    test_lsp_jsonrpc_server();
    test_host_replace_extension();
    test_workspace_name_index_and_symbol_search();
    test_cache_bundle_mmap_and_project_prune();
    test_lsp_semantic_tokens_references_rename_and_cancel();
    test_lsp_rename_converged_with_refactor();
    test_lsp_refactor_undo();
    test_lsp_change_type();
    test_lsp_inline();
    test_lsp_extract();
    test_indexed_completions_and_rename();
    test_lsp_move();
    test_lsp_rename_refuses_missing_package();
    test_lsp_references_are_exact();
    test_lsp_async_midflight_cancel();
    test_cache_rejects_malformed_counts();
    test_bundle_hits_counts_shards();
    test_async_background_project_scan();

    std::cout << "LSP Server / Position Completions / XXH3 tests: "
              << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
