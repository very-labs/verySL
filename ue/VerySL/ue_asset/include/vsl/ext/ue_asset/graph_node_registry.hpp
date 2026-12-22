#pragma once

#include "vsl/ext/ue_asset/blueprint_graph.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsl::ext::ue_asset {

class BootstrapRegistry;

struct GraphPinRepeat {
    enum class Count { Inputs, Outputs } count = Count::Inputs;
    std::size_t position = 0, first = 0, minimum = 0, maximum = 0;
    struct Item {
        GraphPin pin;
        std::string prefix, suffix;
        bool letter = false;
    };
    std::vector<Item> group;
};

struct GraphPinOverride {
    enum class DefaultKind { Keep, Text, Integer, Boolean } kind = DefaultKind::Keep;
    std::string name, type, default_value;
    bool output = false;
};

struct GraphTitlePart {
    enum class Kind { Member, PinDefault, Condition } kind = Kind::Member;
    std::string key, field, prefix, suffix, fallback, then_text;
};

struct GraphNodeRule {
    std::string class_path, title, pattern, handler;
    std::string base;
    bool replace_pins = false, override_title = false, override_pattern = false;
    std::vector<GraphPinOverride> overrides;
    std::vector<GraphPin> pins;
    std::string source;
    std::optional<GraphPinRepeat> repeat;
    std::string expansion;
    std::vector<GraphTitlePart> title_parts;
    std::string tail_base;
    struct Macro {
        std::string blueprint, graph, title;
        std::vector<GraphPin> pins;
    };
    std::vector<Macro> macros;
};

struct GraphNodeProfile {
    std::string_view source, text;
};

struct GraphNodeContext {
    std::optional<std::size_t> output_count, input_count;
    std::optional<std::vector<std::string>> arguments;
};

struct GraphSourceRow {
    std::string name, default_value;
    GraphPinType type;
    bool output = false;
};

struct GraphSourceData {
    std::string label;
    std::unordered_set<std::string> flags;
    std::vector<GraphSourceRow> rows;
};

using GraphNodeSource = std::function<GraphSourceData(const BlueprintNode&, const BootstrapRegistry*,
                                                     const GraphNodeContext&)>;

struct GraphPinBinding {
    enum class Each { None, Rows, Inputs, Outputs } each = Each::None;
    enum class Direction { In, Out, Row } direction = Direction::In;
    std::string name, suffix, type, default_value, when;
    bool row_name = false, row_type = false, row_default = false, negate = false;
};

struct GraphExpansion {
    enum class Title { Keep, Label, Append } title = Title::Keep;
    std::string source, separator, require, reject, pattern_if, pattern, origin;
    std::vector<GraphPinBinding> pins;
};

enum class GraphPinSource { None, Instance, Profile, Handler, Bootstrap };

struct ResolvedGraphNode {
    std::string title, pattern = "Unknown";
    bool known = false, inferred = false;
    std::vector<GraphPin> pins;
    GraphPinSource pin_source = GraphPinSource::None;
    std::string rule_source, handler, diagnostic;
    std::string expansion_source, data_source;
};

using GraphNodeHandler = std::function<void(const BlueprintNode&, const BootstrapRegistry*, ResolvedGraphNode&)>;
using GraphNodeExpander = std::function<void(const BlueprintNode&, const BootstrapRegistry*, const GraphNodeContext&,
                                             ResolvedGraphNode&)>;

class GraphNodeRegistry {
public:
    GraphNodeRegistry();
    bool register_source(std::string name, GraphNodeSource source, std::string& error);
    bool register_handler(std::string name, GraphNodeHandler handler);
    bool register_expander(std::string name, GraphNodeExpander handler, std::string& error);
    bool load_profiles(std::span<const GraphNodeProfile> profiles, std::string& error);
    bool load_text(std::string_view text, std::string& error);
    bool load_directory(const std::filesystem::path& directory, std::string& error);
    const GraphNodeRule* find(std::string_view class_path) const;
    std::size_t size() const { return rules_.size(); }

    // Inferred pins are previews. Only serialized pins carry identity and graph links.
    ResolvedGraphNode resolve(const BlueprintNode& node, const BootstrapRegistry* bootstrap = nullptr,
                              const GraphNodeContext& context = {}) const;

private:
    std::unordered_map<std::string, GraphNodeSource> sources_;
    std::unordered_map<std::string, GraphExpansion> expansions_;
    bool commit_profiles(GraphNodeRegistry& staged, std::string& error);
    std::unordered_map<std::string, GraphNodeRule> rules_;
    bool append_profile(const GraphNodeProfile& profile, std::string& error);
    std::unordered_map<std::string, GraphNodeExpander> handlers_;
};

} // namespace vsl::ext::ue_asset
