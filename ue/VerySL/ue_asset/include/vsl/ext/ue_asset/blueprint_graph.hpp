#pragma once

#include "vsl/ext/ue_asset/graph_pin_codec.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace vsl::ext::ue_asset {

struct MemberBinding {
    std::string status, owner, name;
};

struct BlueprintNode {
    i32 export_index = 0, x = 0, y = 0;
    std::string name, class_name, class_path, guid;
    std::string function_name, function_owner, variable_name, variable_owner;
    std::string macro_blueprint, macro_graph;
    std::vector<TaggedProperty> properties;
    std::vector<GraphPin> pins;
    std::string input_action;
    MemberBinding function_binding, variable_binding;
    bool function_local = false, variable_local = false;
    bool function_self = false, variable_self = false;
    bool pins_loaded = false;
    std::unordered_map<std::string, std::string> display_values;
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> display_fields;
};

// Zero-based vector offsets. UE object references elsewhere remain one-based package indices.
struct BlueprintLink {
    size_t from_node, from_pin, to_node, to_pin;
    bool is_exec;
};

struct BlueprintGraph {
    i32 export_index = 0, blueprint_index = 0;
    std::string name;
    std::vector<BlueprintNode> nodes;
    std::vector<BlueprintLink> links;
    bool is_function = false;
    std::string generated_class;
};

// Returns partial graphs on errors. Only resolved, reciprocal connections enter links.
BlueprintGraph read_editor_graph(const PackageData& pkg, i32 page, std::vector<std::string>& errors);
std::vector<BlueprintGraph> extract_blueprint_graphs(const PackageData& pkg, std::vector<std::string>& errors,
                                                     bool include_functions = false);

class AssetIndex;
class BootstrapRegistry;
void bind_blueprint_members(std::span<BlueprintGraph> graphs, const AssetIndex& index,
                            const std::string& package, const BootstrapRegistry* native = nullptr);

} // namespace vsl::ext::ue_asset
