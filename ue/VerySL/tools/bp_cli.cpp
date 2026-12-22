#include "vsl/ext/ue_asset/blueprint_analysis.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include <charconv>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

using namespace vsl::ext::ue_asset;
namespace {
i32 node_id(const std::string& text) {
    i32 value{};
    const auto end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end || value <= 0) throw std::invalid_argument("expected positive node index");
    return value;
}
std::string field(std::string value) {
    for (auto& c : value) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return value;
}
void row(const BlueprintUse& use) {
    const auto& b = use.binding;
    const auto kind = use.kind == BlueprintUseKind::Call ? "call" : use.kind == BlueprintUseKind::Read ? "read" : "write";
    std::cout << field(use.package) << '\t' << use.graph_index << '\t' << field(use.graph) << '\t' << use.node_index
              << '\t' << field(use.node) << '\t' << kind << '\t' << field(use.raw_owner) << '\t' << field(use.raw_name)
              << '\t' << (b.status.empty() ? "Unknown" : b.status) << '\t' << field(b.owner) << '\t' << field(b.name) << '\n';
}
} // namespace
int run_bp_cli(int argc, char** argv) try {
    const std::string mode = argv[2];
    const bool trace = mode == "exec" || mode == "data";
    const bool uses = mode == "uses";
    const bool chain = mode == "chain", origins = mode == "origins";
    const bool reaching = mode == "reaching";
    const bool influence = mode == "influence";
    const bool flow = mode == "effects" || mode == "impact" || influence;
    BlueprintSite entry;
    const bool local = uses || trace || reaching;
    if (!local && !chain && !origins && !flow && mode != "callers" && mode != "reads" && mode != "writes")
        throw std::invalid_argument("expected uses, callers, reads, writes, exec, data, chain, origins, reaching, effects, impact or influence");
    std::vector<AssetMount> mounts;
    BootstrapLayers layers;
    std::vector<std::string> args;
    bool reverse = false;
    i32 destination = 0;
    for (int i = 3; i < argc; ++i) {
        std::string opt = argv[i];
        auto value = [&]() -> std::string {
            if (++i >= argc || !*argv[i]) throw std::invalid_argument("missing value for " + opt);
            return argv[i];
        };
        if (opt == "--mount") {
            auto text = value();
            auto pos = text.find('=');
            if (!pos || pos == std::string::npos || pos + 1 == text.size()) throw std::invalid_argument("expected /Root=Content");
            mounts.push_back({text.substr(0, pos), text.substr(pos + 1)});
        } else if (opt == "--bootstrap") layers.engine.push_back(value());
        else if (opt == "--fork-bootstrap") layers.fork_overrides.push_back(value());
        else if (opt == "--override-bootstrap") layers.project_overrides.push_back(value());
        else if ((mode == "impact" || influence) && opt == "--entry" && !entry.node) {
            entry.package = value();
            if (!entry.package.starts_with('/') || entry.package != AssetIndex::package_of(entry.package))
                throw std::invalid_argument("expected package path for --entry");
            entry.node = node_id(value());
        } else if ((trace || chain) && opt == "--reverse") reverse = true;
        else if (trace && opt == "--to" && !destination) destination = node_id(value());
        else if (opt.starts_with("--")) throw std::invalid_argument("invalid option: " + opt);
        else args.push_back(opt);
    }
    if (mounts.empty() || args.size() != (uses ? 1u : origins ? 3u : 2u) || !args[0].starts_with('/') ||
        ((local || origins || flow) != (args[0] == AssetIndex::package_of(args[0]))) || (!uses && args[1].empty()))
        throw std::invalid_argument("provide mounts and the expected package or member arguments");
    if (layers.engine.empty() && (!layers.fork_overrides.empty() || !layers.project_overrides.empty()))
        throw std::invalid_argument("bootstrap overrides require --bootstrap");
    auto start = trace || origins || reaching || flow ? node_id(args[1]) : 0;
    BootstrapRegistry native;
    std::string error;
    if (!layers.engine.empty() && !native.load_files(layers, error)) throw std::runtime_error(error);
    auto analysis = BlueprintAnalysis::scan(mounts, layers.engine.empty() ? nullptr : &native,
                                            local ? args[0] : std::string{});
    if (!analysis.diagnostics().empty()) {
        std::cerr << "partial results, graph diagnostics=" << analysis.diagnostics().size() << '\n';
        for (const auto& message : analysis.diagnostics()) std::cerr << message << '\n';
    }
    if (flow) {
        BlueprintSite site{args[0], start};
        auto calls = [](const std::vector<BlueprintSite>& stack) {
            for (std::size_t i = 0; i < stack.size(); ++i)
                std::cout << (i ? " -> " : "") << field(stack[i].package) << '#' << stack[i].node;
        };
        if (influence) {
            auto rows = analysis.influence(site, entry);
            std::cout << "id\tparent\tkind\tpackage\tnode\ttype\tname\toutput\tinput\tconsumer\tcalls\tentry\n";
            std::size_t id = 0;
            for (const auto& r : rows) {
                std::cout << ++id << '\t' << r.parent << '\t' << r.kind << '\t' << field(r.site.package) << '\t'
                          << r.site.node << '\t' << field(r.type) << '\t' << field(r.name) << '\t' << field(r.output)
                          << '\t' << field(r.input) << '\t' << r.consumer << '\t';
                calls(r.calls);
                std::cout << '\t' << field(r.entry.package) << '#' << r.entry.node << '\n';
            }
            return 0;
        }
        auto rows = mode == "effects" ? analysis.effects(site) : analysis.impact(site, entry);
        std::cout << "kind\towner\tname\tpackage\tnode\tconsumer\tsource_package\tsource\tcalls\tsource_calls\tdata_path\tentry\n";
        for (const auto& r : rows) {
            std::cout << r.kind << '\t' << field(r.member.owner) << '\t' << field(r.member.name) << '\t'
                      << field(r.site.package) << '\t' << r.site.node << '\t' << r.consumer << '\t'
                      << field(r.source.package) << '\t' << r.source.node << '\t';
            calls(r.calls);
            std::cout << '\t';
            calls(r.source_calls);
            std::cout << '\t';
            for (const auto& w : r.data) std::cout << w.from << '.' << field(w.output) << " -> ";
            if (r.consumer) std::cout << r.consumer;
            std::cout << '\t' << field(r.entry.package) << '#' << r.entry.node << '\n';
        }
        return 0;
    }
    if (reaching) {
        auto rows = analysis.reaching(args[0], start);
        std::cout << "read\tconsumer\tkind\tsource\tinput\tvalues\texec_path\n";
        for (const auto& r : rows) {
            std::cout << start << '\t' << r.consumer << '\t' << r.kind << '\t' << r.source << '\t' << field(r.input) << '\t';
            for (std::size_t i = 0; i < r.values.size(); ++i)
                std::cout << (i ? ", " : "") << r.values[i].from << '.' << field(r.values[i].output);
            std::cout << '\t';
            for (const auto& w : r.path) std::cout << w.from << '.' << field(w.output) << " -> ";
            if (r.source) std::cout << r.consumer;
            std::cout << '\n';
        }
        return 0;
    }
    if (origins) {
        auto rows = analysis.origins(args[0], start, args[2]);
        std::cout << "id\tparent\tpackage\tnode_id\tpin\tkind\n";
        std::size_t id = 0;
        for (const auto& r : rows)
            std::cout << ++id << '\t' << r.parent << '\t' << field(r.package) << '\t' << r.node << '\t'
                      << field(r.pin) << '\t' << r.kind << '\n';
        return 0;
    }
    if (trace) {
        auto steps = analysis.trace(args[0], start, mode == "exec", reverse, destination);
        std::cout << "from\toutput\tto\tinput\n";
        for (const auto& edge : steps)
            std::cout << edge.from << '\t' << field(edge.output) << '\t' << edge.to << '\t' << field(edge.input) << '\n';
        return 0;
    }
    if (uses && !analysis.contains(args[0])) throw std::runtime_error("no indexed graph: " + args[0]);
    const auto header = "package\tgraph_id\tgraph\tnode_id\tnode\tkind\traw_owner\traw_name\tstatus\towner\tname\n";
    if (chain) {
        auto calls = analysis.chain(args[0], args[1], reverse);
        std::cout << "depth\tcaller_class\t" << header;
        for (const auto& call : calls) {
            std::cout << call.depth << '\t' << field(call.caller) << '\t';
            row(call.site);
        }
        return 0;
    }
    std::cout << header;
    if (uses) {
        for (const auto& use : analysis.uses()) if (use.package == args[0]) row(use);
    } else {
        auto kind = mode == "callers" ? BlueprintUseKind::Call : mode == "reads" ? BlueprintUseKind::Read : BlueprintUseKind::Write;
        for (const auto& use : analysis.references(kind, args[0], args[1])) row(use);
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "bp: " << e.what() << '\n';
    return 1;
}
