// L4 staged benchmark: per-stage cost of the R1-R4 rule pipeline.
//
// Before this existed there was no measurement of L4 at all; the only L4 number
// anywhere was R2 Preview seen indirectly through LSP pull_diagnostics. R1, R3
// (including its fixpoint loop) and R4 had no numbers.
//
// Method: run the pipeline four times with max_stage = R1, R2, R3, R4 and
// difference the totals. Each run constructs a fresh RuleContext and copies the
// sema graph, so that fixed cost lands in the R1 bucket; the deltas isolate
// the incremental cost of each later stage.
#include "vsl/profile/profile.hpp"
#include "vsl/rules/pipeline.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

using namespace vsl;

static double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now() - t0).count();
}

/// Profile with work at every declarative stage: R2 preview ports, a two-round
/// R3 expansion fixpoint (HighNode -> MidNode -> LowNode), and an R4 lowering.
static const char* kProfile = R"(
package /bench/rules
HighNode : Type {
    kind = .node
    fields = [
        { name = "Tag", type = string }
        { name = "Payload", type = int32 }
        { name = "Out", type = int32, dir = .out }
    ]
}
MidNode : Type {
    kind = .node
    fields = [ { name = "Out", type = int32, dir = .out } ]
}
LowNode : Type {
    kind = .node
    fields = [ { name = "Out", type = int32, dir = .out } ]
}
Source : Type {
    kind = .node
    fields = [ { name = "Out", type = int32, dir = .out } ]
}
Sink : Type {
    kind = .node
    fields = [ { name = "In", type = int32, dir = .in } ]
}

PreviewHigh : Rule {
    stage = .R2
    match = "HighNode"
    emit = [
        { kind = .derive_port, name = "Dyn", type = int32 }
    ]
}

ExpandHigh : Rule {
    stage = .R3
    match = "HighNode"
    emit = [
        { kind = .emit_node,  name = "${.name}_${.Tag}_Mid", type = "MidNode" }
        { kind = .rewire_in,  to   = "${.name}_${.Tag}_Mid" }
        { kind = .rewire_out, from = "${.name}_${.Tag}_Mid" }
        { kind = .replace }
    ]
}

ExpandMid : Rule {
    stage = .R3
    match = "MidNode"
    emit = [
        { kind = .emit_node,  name = "${.name}_Low", type = "LowNode" }
        { kind = .rewire_in,  to   = "${.name}_Low" }
        { kind = .rewire_out, from = "${.name}_Low" }
        { kind = .replace }
    ]
}

LowerAll : Rule {
    stage = .R4
    match = "LowNode"
    emit = [ { kind = .replace } ]
}
)";

/// `n` independent HighNode chains, each with its own source and sink so the
/// clusters do not interact and the fixpoint has real work to do.
static std::string make_doc(int n) {
    std::string s;
    s.reserve(static_cast<size_t>(n) * 128 + 256);
    s += "package /bench/app\n";
    for (int i = 0; i < n; ++i) {
        s += "Src" + std::to_string(i) + " -> H" + std::to_string(i) + "\n";
        s += "H" + std::to_string(i) + " : HighNode { Tag = \"T" + std::to_string(i) +
             "\", Payload = " + std::to_string(i) + " }\n";
        s += "Dst" + std::to_string(i) + " : Sink {}\n";
    }
    return s;
}

int main() {
    auto pp = text::parse_text(kProfile);
    if (pp.diags.has_errors()) {
        std::cout << "profile failed to parse\n";
        return 1;
    }
    auto prof = profile::ProfileIndex::with_bootstrap();
    std::vector<profile::ProfileDiag> pdiags;
    profile::LoadOptions opts;
    opts.allow_bootstrap_redefine = true;
    if (!prof.load_model(pp.model, pdiags, opts)) {
        std::cout << "profile failed to load\n";
        return 1;
    }

    std::cout << "verySL L4 rule pipeline, per-stage cost\n"
                 "  (cumulative run with max_stage = R1..R4; delta = that stage's own cost)\n";

    for (int n : {100, 1000, 10000}) {
        auto dp = text::parse_text(make_doc(n));
        if (dp.diags.has_errors()) {
            std::cout << "  n=" << n << " (doc parse failed)\n";
            continue;
        }
        auto sem = sema::analyze(dp.model, prof);

        rules::RuleRegistry reg;
        struct Row {
            const char* name;
            rules::Stage stage;
            double ms = 0;
            size_t nodes = 0;
            size_t preview = 0;
            size_t diags = 0;
        };
        Row rows[4] = {
            {"R1 Normalize", rules::Stage::R1_Normalize, 0, 0, 0, 0},
            {"R2 Preview  ", rules::Stage::R2_Preview, 0, 0, 0, 0},
            {"R3 Expand   ", rules::Stage::R3_Expand, 0, 0, 0, 0},
            {"R4 Lower    ", rules::Stage::R4_Lower, 0, 0, 0, 0},
        };

        for (auto& r : rows) {
            auto t0 = std::chrono::steady_clock::now();
            auto ctx = reg.run(dp.model, prof, sem, r.stage);
            r.ms = ms_since(t0);
            r.nodes = ctx.graph.nodes.size();
            r.preview = ctx.preview_ports.size();
            r.diags = ctx.diags.size();
        }

        std::cout << "\n  n=" << n << " chains (sema nodes=" << sem.graph.nodes.size() << ")\n";
        double prev = 0;
        for (const auto& r : rows) {
            std::cout << "    " << r.name
                      << " cumulative=" << r.ms << "ms"
                      << " delta=" << (r.ms - prev) << "ms"
                      << " nodes=" << r.nodes
                      << " preview_ports=" << r.preview
                      << " diags=" << r.diags << "\n";
            prev = r.ms;
        }

        // Lowering to a Model was never measured. It walks every node and asks
        // the graph for that node's outgoing edges, which scans the whole edge
        // list, so it is O(nodes x edges) unless the graph is indexed.
        {
            auto full = reg.run(dp.model, prof, sem, rules::Stage::R4_Lower);
            std::vector<double> ex;
            size_t lowered = 0;
            for (int i = 0; i < 5; ++i) {
                auto t0 = std::chrono::steady_clock::now();
                auto lowered_model = rules::export_lowered_model(full);
                ex.push_back(ms_since(t0));
                lowered = lowered_model.entries.size();
            }
            std::sort(ex.begin(), ex.end());
            const double med = ex[ex.size() / 2];
            std::cout << "    export_lowered  median=" << med << "ms"
                      << " per_node_us="
                      << (full.graph.nodes.size() > 1
                              ? med * 1000.0 / static_cast<double>(full.graph.nodes.size() - 1)
                              : 0.0)
                      << " edges=" << full.graph.edges.size()
                      << " lowered_entries=" << lowered << "\n";
        }
    }
    return 0;
}
