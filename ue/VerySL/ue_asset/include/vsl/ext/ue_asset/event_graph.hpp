#pragma once

#include "vsl/ext/ue_asset/blueprint_graph.hpp"
#include "vsl/ext/ue_asset/graph_node_registry.hpp"
#include <memory>
#include <span>

namespace vsl::ext::ue_asset {
class BootstrapRegistry;
class CodecRegistry;
void register_graph_pin_codec(CodecRegistry& codecs, std::shared_ptr<const BootstrapRegistry> reflection = {});

// Links use graph-local indices. Event reachability follows execution forward and data inputs backward.
bool project_event_graphs(std::span<const BlueprintGraph> graphs, const GraphNodeRegistry& rules,
                          const BootstrapRegistry* bootstrap, std::string& text, std::string& error,
                          const PackageData* package = nullptr);
}
