#include "vsl/ext/ue_asset/blueprint_graph.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
using Errors = std::vector<std::string>;

i32 word(std::span<const u8> bytes) {
    return static_cast<i32>(bytes[0] | (u32(bytes[1]) << 8) | (u32(bytes[2]) << 16) | (u32(bytes[3]) << 24));
}

const ExportEntry* exported(const PackageData& pkg, i32 ref) {
    return ref > 0 && size_t(ref) <= pkg.exports.size() ? &pkg.exports[ref - 1] : nullptr;
}

bool properties(const PackageData& pkg, const ExportEntry& e, TaggedPropertyBlock& block, std::string& error) {
    std::span<const u8> tail;
    return read_export_properties(pkg, e, e.raw_tail, block, tail, error);
}

std::vector<i32> references(const TaggedPropertyBlock& block, const std::string& field,
                            const std::string& context, Errors& errors) {
    std::vector<i32> result;
    const auto it = std::find_if(block.props.begin(), block.props.end(), [&](const auto& p) { return p.name == field; });
    if (it == block.props.end()) return result;
    const auto bytes = std::span(it->raw_value);
    if (it->type_nodes.size() < 2 || it->type_nodes[0].name != "ArrayProperty" ||
        it->type_nodes[1].name != "ObjectProperty" || bytes.size() < 4 || bytes.size() % 4 ||
        word(bytes) < 0 || size_t(word(bytes)) != bytes.size() / 4 - 1) {
        errors.push_back(context + ": invalid " + field + " array");
        return result;
    }
    std::set<i32> seen;
    for (size_t offset = 4; offset < bytes.size(); offset += 4) {
        const i32 ref = word(bytes.subspan(offset));
        if (seen.insert(ref).second) result.push_back(ref);
        else errors.push_back(context + ": duplicate " + field + " reference " + std::to_string(ref));
    }
    return result;
}

std::string fname(const PackageData& pkg, const TaggedProperty& prop) {
    const auto bytes = std::span(prop.raw_value);
    if (bytes.size() != 8) return {};
    const i32 index = word(bytes), number = word(bytes.subspan(4));
    if (index < 0 || size_t(index) >= pkg.names.size() || number < 0) return {};
    return pkg.names[index] + (number ? "_" + std::to_string(number - 1) : "");
}

bool nested_fields(const PackageData& pkg, const TaggedProperty& prop, TaggedPropertyBlock& block) {
    // Nested structs omit the object serialization control byte expected by the public decoder.
    std::vector<u8> payload;
    if (pkg.summary.ue5_version >= 1011) payload.push_back(0);
    payload.insert(payload.end(), prop.raw_value.begin(), prop.raw_value.end());
    std::string error;
    return decode_tagged_properties(pkg, payload, block, error) && block.remaining_tail.empty();
}

bool member(const PackageData& pkg, const TaggedPropertyBlock& block, std::string& name, std::string& owner, bool& local, bool& self) {
    for (const auto& p : block.props) {
        if (p.name == "MemberName") {
            name = fname(pkg, p);
            if (name.empty()) return false;
        } else if (p.name == "bSelfContext") {
            self = p.bool_val;
        } else if (p.name == "MemberScope") {
            if (p.type_display != "StrProperty" || p.raw_value.size() < 4) return false;
            const i32 len = word(p.raw_value);
            const size_t body = p.raw_value.size() - 4;
            if (len == 0) {
                if (body != 0) return false;
                local = false;
            } else if (len > 0) {
                if (body != size_t(len)) return false;
                local = len > 1;
            } else {
                if (len == std::numeric_limits<i32>::min() || body % 2 != 0 || size_t(-len) != body / 2) return false;
                local = len < -1;
            }
        } else if (p.name == "MemberParent") {
            if (p.raw_value.size() != 4) return false;
            const auto ref = word(p.raw_value);
            owner = asset_object_path(pkg, ref);
            if (ref && owner.empty()) return false;
        }
    }
    return true;
}

std::string display_value(const PackageData& pkg, const TaggedProperty& p) {
    if (p.type_nodes.empty()) return {};
    const auto& kind = p.type_nodes.front().name;
    if (kind == "NameProperty") return fname(pkg, p);
    if (kind == "ObjectProperty" && p.raw_value.size() == 4) {
        const auto index = word(p.raw_value);
        if (auto* object = exported(pkg, index)) return object->object_name;
        if (index < 0 && size_t(-(index + 1)) < pkg.imports.size()) return pkg.imports[-(index + 1)].object_name;
    }
    std::string value;
    if (kind == "StrProperty") decode_graph_string(pkg, p.raw_value, value);
    return value;
}

void read_node(const PackageData& pkg, const ExportEntry& e, BlueprintNode& node, Errors& errors) {
    node.name = e.object_name;
    node.class_path = asset_object_path(pkg, e.class_index);
    node.class_name = node.class_path.substr(node.class_path.rfind('.') + 1);
    if (node.class_name.empty()) errors.push_back(node.name + ": invalid class reference");
    TaggedPropertyBlock block;
    std::string error;
    std::span<const u8> bytes;
    if (!read_export_properties(pkg, e, e.raw_tail, block, bytes, error)) {
        errors.push_back(node.name + ": " + error);
        return;
    }
    node.properties = std::move(block.props);
    for (const auto& p : node.properties) {
        if (auto value = display_value(pkg, p); !value.empty()) node.display_values.emplace(p.name, std::move(value));
        TaggedPropertyBlock fields;
        const bool reference = p.name == "FunctionReference" || p.name == "EventReference" || p.name == "VariableReference";
        const bool nested = reference || (p.type_nodes.size() >= 2 && p.type_nodes[0].name == "StructProperty" &&
            (p.type_nodes[1].name == "Key" || p.type_nodes[1].name == "MemberReference" || p.type_nodes[1].name == "GraphReference"));
        const bool decoded = nested && nested_fields(pkg, p, fields);
        if (decoded) {
            for (const auto& field : fields.props) {
                if (p.name == "MacroGraphReference" && !field.type_nodes.empty() &&
                    field.type_nodes.front().name == "ObjectProperty" && field.raw_value.size() == 4) {
                    if (field.name == "GraphBlueprint") node.macro_blueprint = asset_object_path(pkg, word(field.raw_value));
                    if (field.name == "MacroGraph") node.macro_graph = display_value(pkg, field);
                }
                if (auto value = display_value(pkg, field); !value.empty())
                    node.display_fields[p.name].emplace(field.name, std::move(value));
            }
        }
        bool valid = true;
        if (p.name == "NodePosX" || p.name == "NodePosY") {
            valid = p.raw_value.size() == 4;
            if (valid) (p.name == "NodePosX" ? node.x : node.y) = word(p.raw_value);
        } else if (p.name == "NodeGuid") {
            valid = p.raw_value.size() == 16;
            if (valid) node.guid = format_ue_guid_from_disk(p.raw_value);
        } else if (p.name == "FunctionReference" || p.name == "EventReference") {
            valid = decoded && member(pkg, fields, node.function_name, node.function_owner, node.function_local, node.function_self);
        } else if (p.name == "VariableReference") {
            valid = decoded && member(pkg, fields, node.variable_name, node.variable_owner, node.variable_local, node.variable_self);
        } else if (p.name == "InputAction" && node.class_path == "/Script/InputBlueprintNodes.K2Node_EnhancedInputAction") {
            valid = !p.type_nodes.empty() && p.type_nodes.front().name == "ObjectProperty" && p.raw_value.size() == 4;
            if (valid) {
                const auto ref = word(p.raw_value);
                node.input_action = asset_object_path(pkg, ref);
                valid = !ref || !node.input_action.empty();
            }
        } else if (p.name == "CustomFunctionName") {
            node.function_name = fname(pkg, p);
            valid = !node.function_name.empty();
        }
        if (!valid) errors.push_back(node.name + ": invalid " + p.name);
    }
    if (!skip_object_guid(bytes)) {
        errors.push_back(node.name + ": invalid UObject GUID prefix");
        return;
    }
    size_t consumed = 0;
    if (!decode_graph_pins(pkg, bytes, node.pins, consumed, error) || consumed > bytes.size()) {
        errors.push_back(node.name + ": cannot decode pins: " + error);
        node.pins.clear();
    } else node.pins_loaded = true;
}

void resolve_links(BlueprintGraph& graph, std::string_view graph_type, Errors& errors) {
    using Key = std::pair<i32, std::string>;
    using Position = std::pair<size_t, size_t>;
    std::map<Key, Position> pins;
    std::set<Key> ambiguous;
    for (size_t n = 0; n < graph.nodes.size(); ++n) {
        const auto& node = graph.nodes[n];
        for (size_t p = 0; p < node.pins.size(); ++p) {
            const auto& pin = node.pins[p];
            if (pin.is_null) continue;
            if (pin.owner != node.export_index || pin.pin_id.empty() || pin.direction > 1 ||
                pin.header.owner != pin.owner || pin.header.pin_id != pin.pin_id) {
                errors.push_back(node.name + ": invalid pin " + pin.name);
                continue;
            }
            Key key{pin.owner, pin.pin_id};
            if (!pins.emplace(key, Position{n, p}).second) {
                ambiguous.insert(key);
                errors.push_back(node.name + ": duplicate pin " + pin.pin_id);
            }
        }
    }
    for (const auto& key : ambiguous) pins.erase(key);
    std::map<std::pair<Position, Position>, size_t> arcs;
    struct Arc { Position from, to; size_t occurrence; };
    std::vector<Arc> ordered;
    for (size_t n = 0; n < graph.nodes.size(); ++n) {
        const auto& node = graph.nodes[n];
        for (size_t p = 0; p < node.pins.size(); ++p) {
            const auto& pin = node.pins[p];
            const auto source = pins.find({node.export_index, pin.pin_id});
            if (source == pins.end() || source->second != Position{n, p}) continue;
            for (const auto& ref : pin.linked_to) {
                auto target = pins.find({ref.owner, ref.pin_id});
                if (target == pins.end()) {
                    errors.push_back(node.name + "." + pin.name + ": unresolved pin " + ref.pin_id);
                    continue;
                }
                const auto count = ++arcs[{source->second, target->second}];
                if (count == 2) {
                    const auto reverse = arcs.find({target->second, source->second});
                    if (reverse == arcs.end() || reverse->second < 2 || source == target)
                        errors.push_back(node.name + "." + pin.name + ": duplicate connection to " +
                                         graph.nodes[target->second.first].name + " (export " + std::to_string(ref.owner) + ")");
                }
                if (count == 1 || graph_type == "/Script/NiagaraEditor.NiagaraGraph")
                    ordered.push_back({source->second, target->second, count});
            }
        }
    }
    for (const auto& [a, b, occurrence] : ordered) {
        const auto& node = graph.nodes[a.first];
        const auto& from = node.pins[a.second];
        const auto& target = graph.nodes[b.first];
        const auto& to = target.pins[b.second];
        const auto reverse = arcs.find({b, a});
        const auto matched = reverse == arcs.end() ? 0 : reverse->second;
        if (occurrence > matched) {
            if (occurrence == matched + 1) errors.push_back(node.name + "." + from.name + ": one-sided connection");
        } else if (from.direction == to.direction) {
            if (a <= b) errors.push_back(node.name + "." + from.name + ": incompatible connection");
        } else if (from.direction == 1) {
            const bool entry = graph_type == "/Script/AnimGraph.AnimationStateMachineGraph" &&
                node.class_path == "/Script/AnimGraph.AnimStateEntryNode" && from.name == "Entry" && from.is_exec() &&
                target.class_path == "/Script/AnimGraph.AnimStateNode" && to.name == "In" && to.type.category == "Transition";
            if (from.is_exec() != to.is_exec() && !entry)
                errors.push_back(node.name + "." + from.name + ": incompatible connection");
            else graph.links.push_back({a.first, a.second, b.first, b.second, from.is_exec()});
        }
    }
}
} // namespace

BlueprintGraph read_editor_graph(const PackageData& pkg, i32 page, std::vector<std::string>& errors) {
    BlueprintGraph graph;
    const auto* e = exported(pkg, page);
    if (!e) {
        errors.push_back("invalid graph reference " + std::to_string(page));
        return graph;
    }
    graph.export_index = page;
    graph.name = e->object_name;
    TaggedPropertyBlock block;
    std::string error;
    if (!properties(pkg, *e, block, error)) {
        errors.push_back(graph.name + ": " + error);
        return graph;
    }
    for (const auto index : references(block, "Nodes", graph.name, errors)) {
        const auto* item = exported(pkg, index);
        if (!item || item->outer_index != page) {
            errors.push_back(graph.name + ": invalid Nodes reference " + std::to_string(index));
            continue;
        }
        auto& node = graph.nodes.emplace_back();
        node.export_index = index;
        read_node(pkg, *item, node, errors);
    }
    resolve_links(graph, asset_object_path(pkg, e->class_index), errors);
    return graph;
}

std::vector<BlueprintGraph> extract_blueprint_graphs(const PackageData& pkg, std::vector<std::string>& errors,
                                                     bool include_functions) {
    errors.clear();
    std::vector<BlueprintGraph> graphs;
    std::set<i32> seen_pages;
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        const auto& bp = pkg.exports[i];
        if (bp.object_flags & 0x10u) continue; // RF_ClassDefaultObject
        const bool blueprint = asset_object_path(pkg, bp.class_index).ends_with("Blueprint");
        if (!blueprint && bp.outer_index != 0) continue;
        TaggedPropertyBlock root;
        std::string error;
        if (!properties(pkg, bp, root, error)) {
            if (blueprint) errors.push_back(bp.object_name + ": " + error);
            continue;
        }
        for (const std::string field : {"UbergraphPages", "FunctionGraphs"}) {
          if (!include_functions && field == "FunctionGraphs") continue;
          for (const auto page : references(root, field, bp.object_name, errors)) {
            const auto* e = exported(pkg, page);
            if (!e || e->outer_index != i32(i + 1)) {
                errors.push_back(bp.object_name + ": invalid " + field + " reference " + std::to_string(page));
                continue;
            }
            if (!seen_pages.insert(page).second) {
                errors.push_back(bp.object_name + ": repeated graph " + std::to_string(page));
                continue;
            }
            auto& graph = graphs.emplace_back(read_editor_graph(pkg, page, errors));
            graph.is_function = field == "FunctionGraphs";
            graph.blueprint_index = i32(i + 1);
          }
        }
    }
    return graphs;
}
void bind_blueprint_members(std::span<BlueprintGraph> graphs, const AssetIndex& index,
                            const std::string& package, const BootstrapRegistry* native) {
    const auto record = index.find(package);
    for (auto& graph : graphs) {
        graph.generated_class.clear();
        if (record && record->generated_classes.contains(graph.blueprint_index))
            graph.generated_class = record->generated_classes.at(graph.blueprint_index);
        auto bind = [&](std::string owner, const std::string& name, bool function, bool local, bool self) -> MemberBinding {
            if (name.empty()) return {};
            if (local) return {"Local", {}, name};
            if (owner.empty() && !self) return {"Unknown", {}, name};
            if (self) owner = graph.generated_class;
            else if (!owner.starts_with('/')) owner = package + "." + owner;
            std::set<std::string> seen;
            while (!owner.empty()) {
                auto target = index.resolve(owner, native);
                owner = target.path;
                if (target.status == Resolution::Cycle || !seen.insert(owner).second) return {"Cycle", owner, name};
                if (target.status == Resolution::MissingPackage) return {"MissingPackage", owner, name};
                if (target.status == Resolution::MissingObject) return {"MissingObject", owner, name};
                if (target.status == Resolution::Invalid) return {"Invalid", owner, name};
                if (owner.starts_with("/Script/") && native) {
                    auto decl = native->declaration(owner, name, function);
                    if (!decl.owner.empty()) return {"Native", decl.owner, decl.name};
                }
                auto source = index.find(index.owner(owner));
                if (!source) return {target.status == Resolution::External ? "External" : "Unknown", owner, name};
                const auto& members = function ? source->functions : source->variables;
                auto found = members.find(owner);
                if (found != members.end() && found->second.contains(name)) return {"Blueprint", owner, name};
                if (!function && source->incomplete_variables.contains(owner)) return {"Incomplete", owner, name};
                auto parent = source->parents.find(owner);
                if (parent == source->parents.end() || parent->second.empty()) return {"Unknown", owner, name};
                owner = parent->second;
            }
            return {"Unknown", {}, name};
        };
        for (auto& node : graph.nodes) {
            node.function_binding = bind(node.function_owner, node.function_name, true, node.function_local, node.function_self);
            if (graph.is_function && record && node.class_path == "/Script/BlueprintGraph.K2Node_FunctionEntry" &&
                !node.function_local && node.function_owner.empty() && node.function_name == graph.name) {
                auto declared = record->functions.find(graph.generated_class);
                if (declared != record->functions.end() && declared->second.contains(graph.name))
                    node.function_binding = {"Blueprint", graph.generated_class, graph.name};
            }
            node.variable_binding = bind(node.variable_owner, node.variable_name, false, node.variable_local, node.variable_self);
        }
    }
}
} // namespace vsl::ext::ue_asset
