#pragma once
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/blueprint_graph.hpp"
#include <compare>
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
enum class BlueprintUseKind { Call, Read, Write };
struct BlueprintUse {
    std::string package, graph, node, raw_owner, raw_name;
    i32 graph_index = 0, node_index = 0;
    BlueprintUseKind kind = BlueprintUseKind::Call;
    MemberBinding binding;
};
struct BlueprintStep {
    i32 from = 0, to = 0;
    std::string output, input;
    bool exec = false;
};
struct BlueprintCall {
    std::size_t depth = 0;
    std::string caller;
    BlueprintUse site;
};
struct BlueprintOrigin {
    std::size_t parent = 0;
    std::string package;
    i32 node = 0;
    std::string pin, kind;
};
struct BlueprintDefinition {
    i32 consumer = 0, source = 0;
    std::string kind, input;
    std::vector<BlueprintStep> path, values;
};
struct BlueprintSite {
    std::string package;
    i32 node = 0;
    auto operator<=>(const BlueprintSite&) const = default;
};
struct BlueprintEffect {
    std::string kind;
    MemberBinding member;
    BlueprintSite site, source;
    i32 consumer = 0;
    std::vector<BlueprintSite> calls, source_calls;
    std::vector<BlueprintStep> data;
    BlueprintSite entry;
};
struct BlueprintInfluence {
    std::size_t parent = 0;
    std::string kind, output, input, type, name;
    BlueprintSite site, entry;
    i32 consumer = 0;
    std::vector<BlueprintSite> calls;
};

class BlueprintAnalysis {
  public:
    static BlueprintAnalysis scan(const std::vector<AssetMount>& mounts, const BootstrapRegistry* native = nullptr,
                                  const std::string& source_package = {});
    void add(const std::string& package, const BlueprintGraph& bound);
    const std::vector<BlueprintUse>& uses() const { return uses_; }
    bool contains(const std::string& package) const { return pages_.contains(package); }
    const std::vector<std::string>& diagnostics() const { return diagnostics_; }
    std::vector<BlueprintUse> references(BlueprintUseKind kind, const std::string& owner,
                                         const std::string& name) const;
    // Node export indices are package-local. Reverse traversal keeps the original wire direction.
    std::vector<BlueprintStep> trace(const std::string& package, i32 start, bool exec, bool reverse = false,
                                     i32 destination = 0) const;
    std::vector<BlueprintCall> chain(const std::string& owner, const std::string& name, bool reverse = false) const;
    std::vector<BlueprintOrigin> origins(const std::string& package, i32 node, const std::string& input) const;
    std::vector<BlueprintDefinition> reaching(const std::string& package, i32 read) const;
    std::vector<BlueprintEffect> effects(const BlueprintSite& entry) const;
    std::vector<BlueprintEffect> impact(const BlueprintSite& write, const BlueprintSite& entry = {}) const;
    std::vector<BlueprintInfluence> influence(const BlueprintSite& start, const BlueprintSite& entry = {}) const;
  private:
    using Function = std::pair<std::string, std::string>;
    struct Node {
        std::string type;
        std::map<std::string, unsigned> inputs, outputs;
        bool executable = false, self = false;
        bool open_exit = false;
    };
    struct Page {
        std::string package;
        Function function;
        std::map<i32, std::size_t> calls, variables;
        std::vector<BlueprintStep> wires;
        std::map<i32, Node> nodes;
    };
    const Page& locate(const std::string& package, i32 node) const;
    struct Context {
        const Page* page = nullptr;
        std::vector<BlueprintSite> calls;
        std::vector<i32> reachable;
    };
    std::vector<BlueprintEffect> effects(const BlueprintSite& entry, std::vector<Context>* contexts) const;
    void add_page(const std::string& package, const BlueprintGraph& graph);
    void add_uses(const std::string& package, const BlueprintGraph& graph, Page& page);
    std::map<std::string, std::vector<Page>> pages_;
    std::vector<BlueprintUse> uses_;
    std::vector<std::string> diagnostics_;
};
} // namespace vsl::ext::ue_asset
