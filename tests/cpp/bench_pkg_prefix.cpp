// Experiment: how much of the L3 cost is the PACKAGE PREFIX carried inside
// every node's canonical_path?
//
// Same node count and structure; only the package path length varies. This is
// the measurement behind the "treat the package level separately" proposal:
// if the cost scales with prefix length, indexing packages on their own and
// using package-local paths inside has a measurable payoff.
//
// Result: cost rises from ~36 ms (2-char package) to ~50 ms (21-char package)
// and then plateaus — roughly 40%, bounded, not an order of magnitude.
#include "vsl/profile/profile.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/text/parser.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

using namespace vsl;
using Clock = std::chrono::steady_clock;
static double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

static const char* kProf = R"(
package /typed/schema
Base : Type { kind = .record, fields = [ { name = "a", type = int32 } { name = "b", type = int32 } ] }
Mid : Type { kind = .record, base = [Base], fields = [ { name = "c", type = int32 } { name = "d", type = int32 } ] }
Item : Type { kind = .record, base = [Mid], fields = [ { name = "e", type = int32 } { name = "f", type = int32 } ] }
)";

static std::string make_doc(const std::string& pkg, int n) {
    std::string s = "package " + pkg + "\n";
    for (int i = 0; i < n; ++i) {
        s += "R" + std::to_string(i) + " : Item { a = " + std::to_string(i) + ", c = 1, e = 2 }\n";
    }
    return s;
}

int main() {
    profile::ProfileIndex prof = profile::ProfileIndex::with_bootstrap();
    std::vector<profile::ProfileDiag> d;
    profile::LoadOptions o;
    o.allow_bootstrap_redefine = true;
    prof.load_model(text::parse_text(kProf).model, d, o);

    const int N = 50000;
    // Sweep the prefix length across the libc++ SSO boundary (~22 bytes).
    // Node names are "R<i>" with i up to 5 digits, so the path is
    // prefix_len + 1 + 6 characters.
    const char* pkgs[] = {
        "/a",                       //  2
        "/aaaaaaaaaa",              // 11
        "/aaaaaaaaaaaa",            // 13
        "/aaaaaaaaaaaaa",           // 14
        "/aaaaaaaaaaaaaa",          // 15
        "/aaaaaaaaaaaaaaa",         // 16
        "/aaaaaaaaaaaaaaaa",        // 17
        "/aaaaaaaaaaaaaaaaa",       // 18
        "/aaaaaaaaaaaaaaaaaa",      // 19
        "/aaaaaaaaaaaaaaaaaaa",     // 20
        "/aaaaaaaaaaaaaaaaaaaa",    // 21
    };

    std::printf("%-52s %8s %12s %12s %14s\n", "package", "len", "median_ms", "per_node_us", "path_bytes");
    for (const char* pkg : pkgs) {
        auto parsed = text::parse_text(make_doc(pkg, N));
        if (parsed.diags.has_errors()) {
            std::printf("%-52s parse failed\n", pkg);
            continue;
        }
        std::vector<double> samples;
        size_t path_bytes = 0;
        size_t nodes = 0;
        for (int i = 0; i < 7; ++i) {
            auto t0 = Clock::now();
            auto res = sema::analyze(parsed.model, prof);
            samples.push_back(ms_since(t0));
            if (i == 0) {
                nodes = res.graph.nodes.size();
                for (const auto& nd : res.graph.nodes) path_bytes += nd.canonical_path.size();
            }
        }
        std::sort(samples.begin(), samples.end());
        const double med = samples[samples.size() / 2];
        std::printf("%-52s %8zu %12.3f %12.4f %14zu\n", pkg, std::string(pkg).size(),
                    med, med * 1000.0 / N, path_bytes);
        (void)nodes;
    }
    return 0;
}
