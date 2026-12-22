#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace vsl::ext::ue_asset;
namespace {
std::string field(std::string value) {
    for (auto& c : value) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return value;
}
} // namespace
int run_deps_cli(int argc, char** argv) try {
    std::vector<AssetMount> mounts;
    BootstrapLayers layers;
    std::string query = argv[2], base;
    bool reverse = false, closure = false, cycles = false;
    for (int i = 3; i < argc; ++i) {
        std::string option = argv[i];
        auto value = [&]() -> std::string {
            if (++i >= argc || !*argv[i])
                throw std::invalid_argument("missing value for " + option);
            return argv[i];
        };
        if (option == "--mount") {
            auto m = value();
            auto pos = m.find('=');
            if (pos == std::string::npos || pos + 1 == m.size())
                throw std::invalid_argument("expected /Root=Content");
            mounts.push_back({m.substr(0, pos), std::filesystem::path(m.substr(pos + 1))});
        } else if (option == "--reverse")
            reverse = true;
        else if (option == "--closure")
            closure = true;
        else if (option == "--cycles")
            cycles = true;
        else if (option == "--is-a") {
            if (!base.empty()) throw std::invalid_argument("duplicate --is-a");
            base = value();
        } else if (option == "--bootstrap")
            layers.engine.push_back(value());
        else if (option == "--fork-bootstrap")
            layers.fork_overrides.push_back(value());
        else if (option == "--override-bootstrap")
            layers.project_overrides.push_back(value());
        else
            throw std::invalid_argument("unknown option: " + option);
    }
    if (mounts.empty() || !query.starts_with('/') || closure + cycles + !base.empty() > 1 ||
        (reverse && (cycles || !base.empty())) || ((cycles || closure) && query != AssetIndex::package_of(query)))
        throw std::invalid_argument(
            "provide mounts and a full path, use one mode and package paths for closure/cycles");
    if (layers.engine.empty() && (!layers.fork_overrides.empty() || !layers.project_overrides.empty()))
        throw std::invalid_argument("bootstrap overrides require --bootstrap");
    BootstrapRegistry native;
    std::string error;
    if (!layers.engine.empty() && !native.load_files(layers, error))
        throw std::runtime_error(error);
    AssetIndex index;
    index.refresh(mounts);
    auto stats = index.stats();
    std::cerr << "packages=" << index.size() << " objects=" << stats.objects << " references=" << stats.references
              << " unread-properties=" << stats.unread_properties
              << " decoded-redirects=" << stats.decoded_redirects << '/' << stats.redirects;
    for (auto& m : mounts)
        std::cerr << " mount=" << m.root;
    std::cerr << '\n';
    if (!base.empty()) {
        auto answer = ClassOracle(index, &native).is_a(query, base);
        std::cout << (answer == Inheritance::Yes ? "yes" : answer == Inheritance::No ? "no" : "unknown") << '\n';
        return 0;
    }
    auto record = index.find(index.owner(query));
    if (!reverse && (!record || (query != AssetIndex::package_of(query) && !record->objects.contains(query))))
        throw std::runtime_error("not indexed: " + query);
    AssetGraph graph(index);
    if (closure || cycles) {
        for (auto& name : cycles ? graph.cycle_members(query) : graph.closure(query, reverse))
            std::cout << name << '\n';
    } else {
        constexpr const char* kinds[] = {"import", "hard",     "soft",     "class", "super",
                                         "outer",  "template", "redirect", "weak"};
        constexpr const char* states[] = {"found",          "external", "missing-package",
                                          "missing-object", "invalid",  "cycle"};
        std::cout << "source\tkind\tfield\ttarget\tstatus\tresolved\n";
        for (auto ref : graph.edges(query, reverse)) {
            auto resolved = index.resolve(ref->target, &native);
            std::cout << field(ref->source) << '\t' << kinds[static_cast<int>(ref->kind)] << '\t' << field(ref->field)
                      << '\t' << field(ref->target) << '\t' << states[static_cast<int>(resolved.status)] << '\t'
                      << field(resolved.path) << '\n';
        }
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "deps: " << e.what() << '\n';
    return 1;
}
