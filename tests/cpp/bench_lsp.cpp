#include "vsl/lsp/session.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <iostream>
#include <string>

namespace {

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now() - t0).count();
}

std::string make_source(int n) {
    std::string s;
    s.reserve(static_cast<size_t>(n) * 20 + 64);
    s += "package /bench\n";
    for (int i = 0; i < n; ++i) {
        s += "X";
        s += std::to_string(i);
        s += " : int32 = ";
        s += std::to_string(i);
        s += "\n";
    }
    return s;
}


/// Typed-record document: `n` entries whose declared type is a RECORD with
/// fields and a base chain.
///
/// This is the shape the existing benchmarks never produce. `make_source`
/// emits `X : int32 = N`, and int32 is a scalar alias, so
/// `check_node`'s record-field validation — which calls
/// `ProfileIndex::resolve_fields` once per node — is never reached. Any cost
/// hiding in that path is invisible to every other benchmark here.
std::string make_typed_record_source(int n) {
    std::string s;
    s.reserve(static_cast<size_t>(n) * 96 + 512);
    s += "package /typed\n";
    for (int i = 0; i < n; ++i) {
        s += "R";
        s += std::to_string(i);
        s += " : Item { a = ";
        s += std::to_string(i);
        s += ", c = 1, e = 2 }\n";
    }
    return s;
}

/// Profile declaring the record type used by make_typed_record_source.
/// `Item` inherits through two levels, so resolve_fields has a base chain to
/// walk rather than a single flat field list.
const char* kTypedProfile = R"(
package /typed/schema
Base : Type {
    kind = .record
    fields = [
        { name = "a", type = int32 }
        { name = "b", type = int32 }
    ]
}
Mid : Type {
    kind = .record
    base = [Base]
    fields = [
        { name = "c", type = int32 }
        { name = "d", type = int32 }
    ]
}
Item : Type {
    kind = .record
    base = [Mid]
    fields = [
        { name = "e", type = int32 }
        { name = "f", type = int32 }
    ]
}
)";

vsl::profile::ProfileIndex typed_profile() {
    vsl::profile::ProfileIndex prof = vsl::profile::ProfileIndex::with_bootstrap();
    std::vector<vsl::profile::ProfileDiag> diags;
    vsl::profile::LoadOptions opts;
    opts.allow_bootstrap_redefine = true;
    auto parsed = vsl::text::parse_text(kTypedProfile);
    (void)prof.load_model(parsed.model, diags, opts);
    return prof;
}


/// Reference-dense document: every node resolves a bare reference, forming
/// `n` independent two-level chains (`M<i>` -> `N<i>` -> `Leaf`).
///
/// This shape exists because the typed-record benchmark has almost no
/// references, so it could not see an O(n^2) in reference resolution: a
/// reference-heavy document was 12x slower than a typed-record one of the same
/// node count, with per-node cost growing linearly with n. Every benchmark here
/// previously used a reference-poor shape, which is how that went unnoticed.
std::string make_reference_dense_source(int n) {
    std::string s;
    s.reserve(static_cast<size_t>(n) * 80 + 128);
    s += "package /refdense\n";
    s += "Leaf : int32 = 1\n";
    for (int i = 0; i < n; ++i) {
        s += "N" + std::to_string(i) + " : int32 = ${Leaf}\n";
        s += "M" + std::to_string(i) + " : int32 = ${N" + std::to_string(i) + "}\n";
    }
    return s;
}

/// Semantically heavy document: `clusters` independent Overlay + decorator +
/// eval chains of `depth` elements each.
///
/// This is the shape where an Entry-level cache could pay off: every element
/// costs real sema work (Overlay base resolution + merged decorator bags +
/// record field validation + recursive `${ref}` eval), and clusters are
/// independent so an edit invalidates only its own chain.
std::string make_heavy_source(int clusters, int depth) {
    std::string s;
    s.reserve(static_cast<size_t>(clusters) * static_cast<size_t>(depth) * 96 + 512);
    s += "package /heavy\n";
    s += "Item : Type {\n"
         "    kind = .record\n"
         "    fields = [\n"
         "        { name = \"a\", type = int32 }\n"
         "        { name = \"b\", type = int32 }\n"
         "        { name = \"c\", type = int32 }\n"
         "        { name = \"d\", type = int32 }\n"
         "    ]\n"
         "}\n";
    s += "Doc : Type {\n"
         "    kind = .decorator\n"
         "    target = [.entry]\n"
         "    fields = [ { name = \"text\", type = string } ]\n"
         "}\n";

    for (int c = 0; c < clusters; ++c) {
        // Overlay chain: each element bases on the previous one.
        // NOTE: category decorators must be PREFIX (E0135 rejects trailing form).
        for (int d = 0; d < depth; ++d) {
            s += "#[Doc{ text = \"c" + std::to_string(c) + "d" + std::to_string(d) + "\" }]\n";
            s += "C" + std::to_string(c) + "_" + std::to_string(d) + " : Item {\n";
            if (d > 0) {
                s += "    base = C" + std::to_string(c) + "_" + std::to_string(d - 1) + "\n";
            }
            s += "    a = " + std::to_string(c * 7 + d) + "\n";
            s += "    b = " + std::to_string(c * 13 + d) + "\n";
            s += "    c = " + std::to_string(c * 17 + d) + "\n";
            s += "    d = " + std::to_string(c * 19 + d) + "\n";
            s += "}\n";
        }
        // Eval chain: deep `${ref}` recursion within the same cluster.
        for (int d = 0; d < depth; ++d) {
            s += "E" + std::to_string(c) + "_" + std::to_string(d) + " : int32 = ";
            if (d == 0) {
                s += std::to_string(c);
            } else {
                s += "${E" + std::to_string(c) + "_" + std::to_string(d - 1) + "}";
            }
            s += "\n";
        }
    }
    return s;
}

/// Replace the single `a = <n>` line of one specific chain element.
std::string edit_heavy(const std::string& src, int cluster, int depth_idx, int new_value) {
    const std::string head =
        "C" + std::to_string(cluster) + "_" + std::to_string(depth_idx) + " : Item {\n";
    const size_t at = src.find(head);
    if (at == std::string::npos) return src;
    const size_t a_pos = src.find("    a = ", at);
    if (a_pos == std::string::npos) return src;
    const size_t val_begin = a_pos + 8;
    size_t val_end = val_begin;
    while (val_end < src.size() && std::isdigit(static_cast<unsigned char>(src[val_end]))) {
        ++val_end;
    }
    std::string out = src;
    out.replace(val_begin, val_end - val_begin, std::to_string(new_value));
    return out;
}

/// Flat scalar document where only the first `decorated` roots carry a decorator.
/// Used to sweep semantic density and locate the cache crossover point.
std::string make_density_source(int n, int decorated) {
    std::string s;
    s.reserve(static_cast<size_t>(n) * 24 + 256);
    s += "package /density\n";
    s += "Doc : Type {\n"
         "    kind = .decorator\n"
         "    target = [.entry]\n"
         "    fields = [ { name = \"text\", type = string } ]\n"
         "}\n";
    for (int i = 0; i < n; ++i) {
        if (i < decorated) {
            s += "#[Doc{ text = \"d" + std::to_string(i) + "\" }]\n";
        }
        s += "X" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    }
    return s;
}

/// Isolated-feature document for gate calibration: each variant turns on exactly
/// one source of sema cost so we can see which one actually makes the cache pay off.
std::string make_variant_source(int clusters, int depth, bool overlay, bool eval_chain,
                                bool typed_record, bool decorators) {
    std::string s;
    s.reserve(static_cast<size_t>(clusters) * static_cast<size_t>(depth) * 80 + 512);
    s += "package /variant\n";
    s += "Item : Type {\n"
         "    kind = .record\n"
         "    fields = [\n"
         "        { name = \"a\", type = int32 }\n"
         "        { name = \"b\", type = int32 }\n"
         "        { name = \"c\", type = int32 }\n"
         "        { name = \"d\", type = int32 }\n"
         "    ]\n"
         "}\n";
    s += "Doc : Type {\n"
         "    kind = .decorator\n"
         "    target = [.entry]\n"
         "    fields = [ { name = \"text\", type = string } ]\n"
         "}\n";

    for (int c = 0; c < clusters; ++c) {
        for (int d = 0; d < depth; ++d) {
            const std::string nm = "C" + std::to_string(c) + "_" + std::to_string(d);
            if (decorators) {
                s += "#[Doc{ text = \"" + nm + "\" }]\n";
            }
            if (typed_record) {
                s += nm + " : Item {\n";
                if (overlay && d > 0) {
                    s += "    base = C" + std::to_string(c) + "_" + std::to_string(d - 1) + "\n";
                }
                s += "    a = " + std::to_string(c * 7 + d) + "\n";
                s += "    b = " + std::to_string(c * 13 + d) + "\n";
                s += "    c = " + std::to_string(c * 17 + d) + "\n";
                s += "    d = " + std::to_string(c * 19 + d) + "\n";
                s += "}\n";
            } else {
                s += nm + " : int32 = " + std::to_string(c * 7 + d) + "\n";
            }
        }
        if (eval_chain) {
            for (int d = 0; d < depth; ++d) {
                s += "E" + std::to_string(c) + "_" + std::to_string(d) + " : int32 = ";
                if (d == 0) {
                    s += std::to_string(c);
                } else {
                    s += "${E" + std::to_string(c) + "_" + std::to_string(d - 1) + "}";
                }
                s += "\n";
            }
        }
    }
    return s;
}

/// Flat document where the first `k` roots carry a `${ref}` into a shared base,
/// giving weight ~= k/n. Used to locate the cached-vs-fresh crossover.
std::string make_ref_density_source(int n, int k) {
    std::string s;
    s.reserve(static_cast<size_t>(n) * 32 + 256);
    s += "package /refdensity\n";
    s += "Base : int32 = 1\n";
    for (int i = 0; i < n; ++i) {
        if (i < k) {
            s += "X" + std::to_string(i) + " : int32 = ${Base}\n";
        } else {
            s += "X" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
        }
    }
    return s;
}

}  // namespace

int main() {
    std::cout << "verySL LSP incremental benchmark (open / edit-parse / pull-analyze)\n";
    for (int n : {1000, 10000, 100000}) {
        std::string src = make_source(n);

        vsl::lsp::DocumentSession sess;
        auto t0 = std::chrono::steady_clock::now();
        sess.open_document("file:///bench.vsl", src);
        double open_ms = ms_since(t0);

        // Comment-only edit: model hash unchanged; should skip L3/L4 after parse.
        sess.reset_stats();
        std::string comment = "// incremental comment\n" + src;
        auto t1 = std::chrono::steady_clock::now();
        sess.update_document("file:///bench.vsl", comment, 1);
        double comment_ms = ms_since(t1);
        double comment_parse_ms = sess.stats().last_parse_ms;
        auto comment_skipped = sess.stats().skipped_unchanged_docs;
        auto comment_analyzed = sess.stats().reanalyzed_docs;

        // Single value edit near the end: P0 parses, but does not run L3/L4.
        std::string edited = comment;
        size_t eq = edited.rfind("= ");
        if (eq != std::string::npos) {
            size_t p = eq + 2;
            while (p < edited.size() && std::isdigit(static_cast<unsigned char>(edited[p]))) ++p;
            edited.replace(eq + 2, p - (eq + 2), "1");
        }
        auto t2 = std::chrono::steady_clock::now();
        sess.update_document("file:///bench.vsl", edited, n + 2);
        double edit_ms = ms_since(t2);
        double edit_parse_ms = sess.stats().last_parse_ms;
        bool dirty_after_edit = sess.is_dirty("file:///bench.vsl");

        auto t3 = std::chrono::steady_clock::now();
        (void)sess.diagnostics("file:///bench.vsl");
        double pull_ms = ms_since(t3);
        double pull_sema_ms = sess.stats().last_sema_ms;
        double pull_rules_ms = sess.stats().last_rules_ms;

        std::cout << "  n=" << n
                  << " open=" << open_ms << "ms"
                  << " comment_update=" << comment_ms << "ms"
                  << " (li=" << sess.stats().last_line_index_ms
                  << ", lex=" << sess.stats().last_lex_ms
                  << ", parse=" << comment_parse_ms
                  << ", ws=" << sess.stats().last_workspace_ms
                  << ", skipped=" << comment_skipped
                  << ", analyzed=" << comment_analyzed << ")"
                  << " edit_update=" << edit_ms << "ms"
                  << " (li=" << sess.stats().last_line_index_ms
                  << ", lex=" << sess.stats().last_lex_ms
                  << ", parse=" << edit_parse_ms
                  << ", ws=" << sess.stats().last_workspace_ms
                  << ", inc=" << sess.stats().incremental_parses
                  << ", full=" << sess.stats().full_parses
                  << ", dirty=" << (dirty_after_edit ? "yes" : "no") << ")"
                  << " pull_diagnostics=" << pull_ms << "ms"
                  << " (sema=" << pull_sema_ms << ", rules=" << pull_rules_ms << ")\n";
    }

    // Entry-level Sema cache benchmark: fresh analyze() vs incremental SemaEntryCache
    std::cout << "\nverySL Entry-level Sema cache benchmark (fresh vs cached 1-entry edit)\n";
    for (int n : {1000, 10000}) {
        std::string src = make_source(n);
        std::string edited = src;
        size_t eq = edited.rfind("= ");
        if (eq != std::string::npos) edited.replace(eq + 2, edited.size() - (eq + 2), "999999\n");

        vsl::profile::ProfileIndex prof;
        vsl::sema::SemaEntryCache cache;
        auto p1 = vsl::text::parse_text(src);
        auto p2 = vsl::text::parse_text(edited);

        (void)vsl::sema::analyze(p1.model, prof, {}, nullptr, nullptr, &cache);

        auto tf = std::chrono::steady_clock::now();
        auto fresh = vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, nullptr);
        double fresh_ms = ms_since(tf);

        auto tc = std::chrono::steady_clock::now();
        auto inc = vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, &cache);
        double cached_ms = ms_since(tc);

        std::cout << "  flat n=" << n
                  << " fresh_sema=" << fresh_ms << "ms"
                  << " cached_sema=" << cached_ms << "ms"
                  << " (cached_roots=" << cache.last_cached_roots
                  << ", recomputed_roots=" << cache.last_recomputed_roots
                  << ", nodes=" << inc.graph.nodes.size() << ")\n";
    }

    // Decision experiment: does the cache win when sema work per root is real?
    // Heavy document = independent clusters of Overlay + decorator + eval chains.
    // `leaf` edit dirties 1 root; `head` edit dirties the whole chain of that cluster.
    std::cout << "\nverySL Entry-level Sema cache on semantically HEAVY docs\n"
                 "  (clusters x depth; fresh vs cached; ratio<1 means cache wins)\n";
    struct Shape { int clusters; int depth; };
    for (Shape shape : {Shape{200, 10}, Shape{2000, 10}, Shape{200, 50}}) {
        const std::string src = make_heavy_source(shape.clusters, shape.depth);
        const int last_cluster = shape.clusters - 1;

        for (int variant = 0; variant < 2; ++variant) {
            const bool head_edit = (variant == 1);
            const int depth_idx = head_edit ? 0 : shape.depth - 1;
            const std::string edited = edit_heavy(src, last_cluster, depth_idx, 999999);

            vsl::profile::ProfileIndex prof = vsl::profile::ProfileIndex::with_bootstrap();
            vsl::sema::SemaEntryCache cache;
            auto p1 = vsl::text::parse_text(src);
            auto p2 = vsl::text::parse_text(edited);
            if (p1.diags.has_errors() || p2.diags.has_errors()) {
                std::cout << "  (heavy source failed to parse; skipping)\n";
                continue;
            }

            (void)vsl::sema::analyze(p1.model, prof, {}, nullptr, nullptr, &cache);

            auto tf = std::chrono::steady_clock::now();
            auto fresh = vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, nullptr);
            double fresh_ms = ms_since(tf);

            auto tc = std::chrono::steady_clock::now();
            auto inc = vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, &cache);
            double cached_ms = ms_since(tc);

            std::cout << "  " << shape.clusters << "x" << shape.depth
                      << " " << (head_edit ? "head" : "leaf")
                      << " fresh=" << fresh_ms << "ms"
                      << " cached=" << cached_ms << "ms"
                      << " ratio=" << (fresh_ms > 0 ? cached_ms / fresh_ms : 0.0)
                      << " (cached_roots=" << cache.last_cached_roots
                      << ", recomputed=" << cache.last_recomputed_roots
                      << ", diags_fresh=" << fresh.diags.size()
                      << ", diags_cached=" << inc.diags.size() << ")\n";
        }
    }
    // Density sweep: locate where cached stops being slower than fresh, so the
    // Auto gate threshold is placed on evidence rather than a guess.
    std::cout << "\nverySL Sema cache density sweep (2000 flat roots, k decorated)\n"
                 "  (ratio<1 => cache wins)\n";
    for (int k : {0, 20, 50, 100, 200, 400, 800, 2000}) {
        const std::string src = make_density_source(2000, k);
        std::string edited = src;
        // Edit the last root so exactly one root is dirty.
        const size_t eq = edited.rfind("= ");
        if (eq != std::string::npos) {
            const size_t nl = edited.find('\n', eq);
            edited.replace(eq + 2, nl - (eq + 2), "999999");
        }

        vsl::profile::ProfileIndex prof = vsl::profile::ProfileIndex::with_bootstrap();
        vsl::sema::SemaEntryCache cache;
        auto p1 = vsl::text::parse_text(src);
        auto p2 = vsl::text::parse_text(edited);
        if (p1.diags.has_errors() || p2.diags.has_errors()) {
            std::cout << "  k=" << k << " (parse failed)\n";
            continue;
        }
        (void)vsl::sema::analyze(p1.model, prof, {}, nullptr, nullptr, &cache);

        auto tf = std::chrono::steady_clock::now();
        (void)vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, nullptr);
        double fresh_ms = ms_since(tf);
        auto tc = std::chrono::steady_clock::now();
        (void)vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, &cache);
        double cached_ms = ms_since(tc);

        std::cout << "  k=" << k
                  << " fresh=" << fresh_ms << "ms"
                  << " cached=" << cached_ms << "ms"
                  << " ratio=" << (fresh_ms > 0 ? cached_ms / fresh_ms : 0.0) << "\n";
    }
    // Feature isolation: which source of sema cost actually makes the cache pay off?
    std::cout << "\nverySL Sema cache feature isolation (200 clusters x depth 10)\n";
    struct Variant { const char* name; bool overlay, eval_chain, typed, deco; };
    for (Variant v : {
             Variant{"decorators only",   false, false, false, true},
             Variant{"typed record only", false, false, true,  false},
             Variant{"overlay chain only",true,  false, true,  false},
             Variant{"eval chain only",   false, true,  false, false},
             Variant{"typed+overlay+eval",true,  true,  true,  false},
             Variant{"all four",          true,  true,  true,  true},
         }) {
        const std::string src = make_variant_source(200, 10, v.overlay, v.eval_chain,
                                                    v.typed, v.deco);
        const std::string edited = edit_heavy(src, 199, 9, 999999);

        vsl::profile::ProfileIndex prof = vsl::profile::ProfileIndex::with_bootstrap();
        vsl::sema::SemaEntryCache cache;
        auto p1 = vsl::text::parse_text(src);
        auto p2 = vsl::text::parse_text(edited);
        if (p1.diags.has_errors() || p2.diags.has_errors()) {
            std::cout << "  " << v.name << ": (parse failed)\n";
            continue;
        }
        (void)vsl::sema::analyze(p1.model, prof, {}, nullptr, nullptr, &cache);

        auto tf = std::chrono::steady_clock::now();
        (void)vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, nullptr);
        double fresh_ms = ms_since(tf);
        auto tc = std::chrono::steady_clock::now();
        (void)vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, &cache);
        double cached_ms = ms_since(tc);

        std::cout << "  " << v.name
                  << ": fresh=" << fresh_ms << "ms"
                  << " cached=" << cached_ms << "ms"
                  << " ratio=" << (fresh_ms > 0 ? cached_ms / fresh_ms : 0.0) << "\n";
    }
    // Ref-density sweep: locate the cached-vs-fresh crossover for the gate metric.
    std::cout << "\nverySL Sema cache REF-density sweep (2000 roots, k with ${ref})\n";
    for (int k : {0, 40, 100, 200, 400, 800, 1400, 2000}) {
        const std::string src = make_ref_density_source(2000, k);
        std::string edited = src;
        const size_t eq = edited.rfind("= ");
        if (eq != std::string::npos) {
            const size_t nl = edited.find('\n', eq);
            edited.replace(eq + 2, nl - (eq + 2), "999999");
        }

        vsl::profile::ProfileIndex prof = vsl::profile::ProfileIndex::with_bootstrap();
        vsl::sema::SemaEntryCache cache;
        auto p1 = vsl::text::parse_text(src);
        auto p2 = vsl::text::parse_text(edited);
        if (p1.diags.has_errors() || p2.diags.has_errors()) {
            std::cout << "  k=" << k << " (parse failed)\n";
            continue;
        }
        (void)vsl::sema::analyze(p1.model, prof, {}, nullptr, nullptr, &cache);

        auto tf = std::chrono::steady_clock::now();
        (void)vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, nullptr);
        double fresh_ms = ms_since(tf);
        auto tc = std::chrono::steady_clock::now();
        (void)vsl::sema::analyze(p2.model, prof, {}, nullptr, nullptr, &cache);
        double cached_ms = ms_since(tc);

        std::cout << "  k=" << k
                  << " fresh=" << fresh_ms << "ms cached=" << cached_ms << "ms"
                  << " ratio=" << (fresh_ms > 0 ? cached_ms / fresh_ms : 0.0) << "\n";
    }

    // Typed-record documents: the shape that reaches ProfileIndex::resolve_fields
    // in check_node. Reported separately because no other benchmark here
    // produces a record-typed node, so a regression in that path would be
    // invisible elsewhere.
    std::cout << "\nverySL typed-record documents (reach resolve_fields in check_node)\n"
                 "  (n record-typed roots; sema is the cost of interest)\n";
    // Single samples on this path vary by ~20% (observed 90-108 ms at n=100000),
    // which is enough to invent or hide a regression. Take several samples and
    // report min/median so a change is judged on a stable number.
    constexpr int kSamples = 7;
    for (int n : {1000, 10000, 100000}) {
        const std::string src = make_typed_record_source(n);
        vsl::profile::ProfileIndex prof = typed_profile();
        auto parsed = vsl::text::parse_text(src);
        if (parsed.diags.has_errors()) {
            std::cout << "  n=" << n << " (parse failed)\n";
            continue;
        }

        std::vector<double> samples;
        size_t nodes = 0, diags = 0;
        for (int i = 0; i < kSamples; ++i) {
            auto t0 = std::chrono::steady_clock::now();
            auto res = vsl::sema::analyze(parsed.model, prof);
            samples.push_back(ms_since(t0));
            nodes = res.graph.nodes.size();
            diags = res.diags.size();
        }
        std::sort(samples.begin(), samples.end());
        const double median = samples[samples.size() / 2];

        std::cout << "  n=" << n
                  << " sema_median=" << median << "ms"
                  << " min=" << samples.front() << "ms"
                  << " max=" << samples.back() << "ms"
                  << " per_node_us=" << (n > 0 ? median * 1000.0 / n : 0.0)
                  << " nodes=" << nodes
                  << " diags=" << diags
                  << " (" << kSamples << " samples)\n";
    }

    // Reference-dense documents. The per_node_us column is the point: on a
    // linear analyzer it stays flat as n grows. A value that climbs with n is an
    // O(n^2) in resolution, which is exactly what this shape was added to catch.
    std::cout << "\nverySL reference-dense documents (per_node_us MUST stay flat)\n"
                 "  (n two-level eval chains; rising per_node_us means super-linear)\n";
    for (int n : {2500, 5000, 10000, 20000}) {
        const std::string src = make_reference_dense_source(n);
        vsl::profile::ProfileIndex prof = vsl::profile::ProfileIndex::with_bootstrap();
        auto parsed = vsl::text::parse_text(src);
        if (parsed.diags.has_errors()) {
            std::cout << "  n=" << n << " (parse failed)\n";
            continue;
        }

        std::vector<double> samples;
        size_t nodes = 0, diags = 0;
        for (int i = 0; i < kSamples; ++i) {
            auto t0 = std::chrono::steady_clock::now();
            auto res = vsl::sema::analyze(parsed.model, prof);
            samples.push_back(ms_since(t0));
            nodes = res.graph.nodes.size();
            diags = res.diags.size();
        }
        std::sort(samples.begin(), samples.end());
        const double median = samples[samples.size() / 2];
        const double per_node = nodes > 0 ? median * 1000.0 / static_cast<double>(nodes) : 0.0;

        std::cout << "  n=" << n
                  << " sema_median=" << median << "ms"
                  << " min=" << samples.front() << "ms"
                  << " max=" << samples.back() << "ms"
                  << " per_node_us=" << per_node
                  << " nodes=" << nodes
                  << " diags=" << diags
                  << " (" << kSamples << " samples)\n";
    }
    return 0;
}
