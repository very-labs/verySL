#pragma once

#include "vsl/ext/ue_asset/blueprint_graph.hpp"
#include "vsl/ext/ue_asset/graph_node_registry.hpp"
#include <memory>
#include <span>

namespace vsl::ext::ue_asset {
class BootstrapRegistry;
class CodecRegistry;
// Verbatim retains the exact ExportText spelling of structured defaults for encode_tail without source slices.
enum class PinDefaults { Structured, Verbatim };
void register_graph_pin_codec(CodecRegistry& codecs, std::shared_ptr<const BootstrapRegistry> reflection = {},
                              PinDefaults defaults = PinDefaults::Structured);

// Changes both LinkedTo arrays in a real package; does not compile Blueprint bytecode.
bool rewrite_graph_link(std::span<const u8> original, const GraphPinRef& output, const GraphPinRef& input,
                        bool connect, std::vector<u8>& result, std::string& error);

// Links use graph-local indices. Event reachability follows execution forward and data inputs backward.
bool project_event_graphs(std::span<const BlueprintGraph> graphs, const GraphNodeRegistry& rules,
                          const BootstrapRegistry* bootstrap, std::string& text, std::string& error,
                          const PackageData* package = nullptr);
}
