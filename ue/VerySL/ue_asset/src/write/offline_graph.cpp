#include "offline_steps.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl/ext/ue_asset/graph_pin_codec.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::offline {
namespace {

const TaggedProperty* field(const TaggedPropertyBlock& block, std::string_view name) {
    const TaggedProperty* found = nullptr;
    for (const auto& p : block.props) if (p.name == name) {
        if (found || p.array_index != 0) return nullptr;
        found = &p;
    }
    return found;
}

struct VariableType {
    std::string_view name, category, subcategory, property;
};

constexpr VariableType types[] = {
    {"Bool", "bool", "None", "BoolProperty"},
    {"Int", "int", "None", "IntProperty"},
    {"Int32", "int", "None", "IntProperty"},
    {"Int64", "int64", "None", "Int64Property"},
    {"String", "string", "None", "StrProperty"},
    {"Name", "name", "None", "NameProperty"},
    {"Float", "real", "float", "FloatProperty"},
    {"Double", "real", "double", "DoubleProperty"},
};

bool variable(State& state, const ApplyStep& step) {
    const auto type = std::ranges::find(types, step.get("Type"), &VariableType::name);
    if (type == std::end(types)) return state.fail("unsupported Blueprint variable type");
    TaggedPropertyBlock root;
    if (!state.properties(state.asset, root)) return false;
    const auto* vars = field(root, "NewVariables");
    std::vector<TaggedPropertyBlock> rows;
    if (!vars || vars->type_nodes.size() < 3 || vars->type_nodes[2].name != "BPVariableDescription" ||
        !decode_struct_array(state.pkg, *vars, rows)) return state.fail("expected existing Blueprint variables");
    const auto name = step.get("Name");
    if (name.empty() || name.find_first_of(".[]\"\\") != name.npos) return state.fail("invalid variable name");
    const auto quoted = "\"" + std::string(name) + "\"";
    const TaggedProperty* pin = nullptr;
    for (const auto& row : rows) {
        const auto* key = field(row, "VarName");
        if (!key || key->type_display != "NameProperty" || key->opaque_value) return state.fail("invalid Blueprint variable name");
        if (key->vsl_value != quoted) continue;
        if (pin) return state.fail("ambiguous Blueprint variable");
        pin = field(row, "VarType");
        if (!pin || pin->type_nodes.size() < 2 || pin->type_nodes[0].name != "StructProperty" ||
            pin->type_nodes[1].name != "EdGraphPinType") return state.fail("invalid Blueprint variable type");
    }
    if (!pin) return state.fail("variable creation requires the Blueprint compiler");
    GraphPinType actual, expected;
    std::size_t used = 0;
    expected.category = type->category;
    expected.subcategory = type->subcategory;
    expected.member_name = "None";
    expected.member_guid.assign(32, '0');
    if (!decode_graph_pin_type(state.pkg, pin->raw_value, actual, used, state.error)) return false;
    if (used != pin->raw_value.size() || actual != expected) return state.fail("Blueprint variable type mismatch");
    if (!step.fields.contains("Default")) return true;
    const auto* cdo = state.find("CDO");
    if (!cdo || cdo->size() != 1 || !step.value_id || step.value_id >= state.plan.values.values.size())
        return state.fail("expected one generated CDO and a typed Default");
    TaggedPropertyBlock defaults;
    if (!state.properties(cdo->front(), defaults)) return false;
    const auto* value = field(defaults, name);
    if (!value || value->type_display != type->property) return state.fail("missing or incompatible CDO default");
    return state.set(cdo->front(), name, state.plan.values, step.value_id);
}

bool coordinate(State& state, const ApplyStep& step, std::size_t index, std::string_view axis, i32 current) {
    if (!step.fields.contains(axis)) return true;
    const auto text = step.get(axis);
    i32 wanted;
    auto result = std::from_chars(text.data(), text.data() + text.size(), wanted);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) return state.fail("invalid node coordinate");
    if (wanted == current) return true;
    Model model;
    const auto id = model.add_value({std::bit_cast<u64>(i64(wanted)), 0, ValueKind::Int});
    return state.set(index, axis == "X" ? "NodePosX" : "NodePosY", model, id);
}

bool node_step(State& state, const ApplyStep& step, const std::vector<BlueprintGraph>& graphs) {
    const auto raw = step.get("Guid");
    const auto guid = normalize_ue_guid(raw);
    if (guid.empty() || guid.find_first_not_of('0') == guid.npos ||
        !(raw.size() == 32 || (raw.size() == 36 && raw[8] == '-' && raw[13] == '-' && raw[18] == '-' && raw[23] == '-')))
        return state.fail("invalid node Guid");
    const auto name = step.fields.contains("Graph") ? step.get("Graph") : std::string_view("EventGraph");
    const BlueprintGraph* page = nullptr;
    const BlueprintNode* node = nullptr;
    for (const auto& graph : graphs) {
        if (graph.name == name) {
            if (page) return state.fail("ambiguous event graph");
            page = &graph;
        }
        for (const auto& candidate : graph.nodes) if (candidate.guid == guid) {
            if (node) return state.fail("ambiguous node Guid");
            node = &candidate;
        }
    }
    if (!node) return state.fail("node not found; offline apply cannot create or compile Blueprint nodes");
    const auto index = std::size_t(node->export_index - 1);
    if (!page || state.pkg.exports[index].outer_index != page->export_index) return state.fail("event graph mismatch");
    const bool event = step.kind == "Event";
    const auto target = event ? "CustomFunctionName" : "FunctionReference";
    if (std::ranges::count(node->properties, target, &TaggedProperty::name) != 1 ||
        std::ranges::count(node->properties, "NodeGuid", &TaggedProperty::name) != 1 ||
        std::ranges::count(node->properties, "NodePosX", &TaggedProperty::name) > 1 ||
        std::ranges::count(node->properties, "NodePosY", &TaggedProperty::name) > 1)
        return state.fail("missing or ambiguous Blueprint node properties");
    for (const auto& p : node->properties) {
        if ((p.name == "NodePosX" || p.name == "NodePosY") && (p.array_index || p.type_display != "IntProperty"))
            return state.fail("invalid Blueprint node position");
        if (p.name == "CustomFunctionName" && (!event || p.type_display != "NameProperty"))
            return state.fail("invalid custom event reference");
        if (p.name == "FunctionReference" && (event || p.type_nodes.size() < 2 || p.type_nodes[0].name != "StructProperty" ||
                                              p.type_nodes[1].name != "MemberReference"))
            return state.fail("invalid function reference");
        if (!event && p.name == "EventReference") return state.fail("unexpected event reference on call");
    }
    TaggedPropertyBlock graph;
    if (!state.properties(std::size_t(page->export_index - 1), graph)) return false;
    const auto* schema = field(graph, "Schema");
    i32 ref;
    if (!schema || schema->type_display != "ObjectProperty" || schema->raw_value.size() != sizeof(ref))
        return state.fail("missing event graph schema");
    std::memcpy(&ref, schema->raw_value.data(), sizeof(ref));
    if (asset_object_path(state.pkg, ref) != "/Script/BlueprintGraph.EdGraphSchema_K2" ||
        std::ranges::any_of(graph.props, [](const auto& p) { return p.name == "bEditable" && !p.bool_val; }))
        return state.fail("expected an editable K2 graph");
    if (event) {
        const auto custom = node->display_values.find("CustomFunctionName");
        if (node->class_path != "/Script/BlueprintGraph.K2Node_CustomEvent" || custom == node->display_values.end() ||
            custom->second != step.get("Name"))
            return state.fail("custom event name or class mismatch");
    } else if (node->class_path != "/Script/BlueprintGraph.K2Node_CallFunction" || node->function_self || node->function_local ||
               !node->function_owner.starts_with("/Script/") || node->function_name.empty() ||
               node->function_owner + ":" + node->function_name != step.get("Function")) {
        return state.fail("function owner, name or node class mismatch");
    }
    return coordinate(state, step, index, "X", node->x) && coordinate(state, step, index, "Y", node->y) &&
           state.bind(step, {index});
}

const GraphPin* endpoint(const BlueprintGraph& graph, std::size_t index, std::string_view name, u8 direction) {
    const GraphPin* result = nullptr;
    for (const auto& node : graph.nodes) if (std::size_t(node.export_index - 1) == index) {
        for (const auto& pin : node.pins) if (!pin.is_null && pin.direction == direction && pin.name == name) {
            if (result || (pin.flags & 0x22u)) return nullptr;
            result = &pin;
        }
    }
    return result;
}

bool link_step(State& state, const ApplyStep& step, const std::vector<BlueprintGraph>& graphs) {
    const auto* from = state.find(step.get("From"));
    const auto* to = state.find(step.get("To"));
    if (!from || !to || from->size() != 1 || to->size() != 1 || from->front() == to->front())
        return state.fail("expected two distinct bound nodes");
    for (const auto& graph : graphs) {
        const auto* out = endpoint(graph, from->front(), step.get("Output"), 1);
        const auto* in = endpoint(graph, to->front(), step.get("Input"), 0);
        if (!out || !in) continue;
        const auto forward = std::ranges::count(out->linked_to, in->header);
        const auto reverse = std::ranges::count(in->linked_to, out->header);
        if (forward != reverse || forward > 1) return state.fail("non-reciprocal or duplicate graph link");
        const bool connect = step.kind == "Link";
        if (bool(forward) == connect) return true;
        if (state.verify) return state.fail("graph link verification failed");
        std::vector<u8> next;
        return rewrite_graph_link(state.bytes, out->header, in->header, connect, next, state.error) && state.commit(std::move(next));
    }
    return state.fail("expected unique connectable output and input on the same event graph");
}

}

bool graph(State& state, const ApplyStep& step) {
    const auto asset_class = state.class_path(state.asset);
    if (asset_class != "/Script/Engine.Blueprint" && asset_class != "/Script/UMGEditor.WidgetBlueprint")
        return state.fail("expected a Blueprint asset");
    if (step.kind == "Variable") return variable(state, step);
    const bool link = step.kind == "Link" || step.kind == "Disconnect";
    if (!link && step.kind != "Event" && step.kind != "Call") return state.fail("unsupported offline Blueprint step");
    std::vector<std::string> errors;
    auto graphs = extract_blueprint_graphs(state.pkg, errors);
    if (!errors.empty()) return state.fail(errors.front());
    std::erase_if(graphs, [&](const auto& g) { return std::size_t(g.blueprint_index - 1) != state.asset; });
    return link ? link_step(state, step, graphs) : node_step(state, step, graphs);
}

}
