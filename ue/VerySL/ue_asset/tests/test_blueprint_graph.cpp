#include "vsl/ext/ue_asset/blueprint_graph.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/text/printer.hpp"

#include <algorithm>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace vsl::ext::ue_asset;
using vsl::u8;
using vsl::u32;

namespace {
using Bytes = std::vector<u8>;

enum Name : i32 {
    None, Pages, Nodes, Array, Object, X, Int, Function, Struct, MemberRef, MemberName, NameType,
    Invoke, Execute, Exec, Data, Functions, Generated, Variables, VarName, Parent, Script, AllNodes, Internal, Active, Stale,
    Entry, In, Transition, MacroExec
};

void words(Bytes& bytes, std::initializer_list<i32> values) {
    for (auto value : values) for (int i = 0; i < 4; ++i) bytes.push_back(u8(u32(value) >> (i * 8)));
}

void tag(Bytes& bytes, Name key, Name type, Name inner, const Bytes& payload) {
    words(bytes, {key, 0, type, 0, inner != None});
    if (inner != None) words(bytes, {inner, 0, 0});
    words(bytes, {i32(payload.size())});
    bytes.push_back(0);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
}

Bytes refs(Name property, std::initializer_list<i32> refs) {
    Bytes bytes{0}, payload;
    words(payload, {i32(refs.size())});
    words(payload, refs);
    tag(bytes, property, Array, Object, payload);
    words(bytes, {None, 0, 0});
    return bytes;
}

void empty_text(Bytes& bytes) {
    words(bytes, {0});
    bytes.push_back(255);
    words(bytes, {0});
}

Bytes node(i32 owner, i32 other, u8 direction, Name category = Exec, i32 parent = 0, i32 branch = 0, Name pin = Execute) {
    Bytes bytes{0}, pos, member, name;
    words(pos, {-48});
    tag(bytes, X, Int, None, pos);
    words(name, {Invoke, 0});
    tag(member, MemberName, NameType, None, name);
    if (parent) {
        Bytes ref;
        words(ref, {parent});
        tag(member, Parent, Object, None, ref);
    }
    words(member, {None, 0});
    tag(bytes, Function, Struct, MemberRef, member);
    words(bytes, {None, 0, 1, 1, 2, 3, 4});
    // Identical IDs on different nodes must still resolve through the owning export.
    words(bytes, {1, 0, owner, 7, 2, 3, 4, owner, 7, 2, 3, 4, pin, 0});
    empty_text(bytes);
    words(bytes, {-1, 0});
    bytes.push_back(direction);
    words(bytes, {category, 0, None, 0, 0});
    bytes.push_back(0);
    words(bytes, {0, 0, 0, None, 0, 0, 0, 0, 0, 0, 0, 0});
    words(bytes, {0, 0, 0});
    empty_text(bytes);
    words(bytes, {(other != 0) + (branch != 0)});
    if (other) words(bytes, {0, other, 7, 2, 3, 4});
    if (branch) words(bytes, {0, branch, 7, 2, 3, 4});
    words(bytes, {0, 1, 1, 0, 0, 0, 0, 0});
    return bytes;
}

PackageData fixture() {
    PackageData pkg;
    pkg.summary.ue5_version = 1018;
    for (auto key : {"BlueprintsObject", "FrameworkObject", "EditorObject", "ReleaseObject", "UE5ReleaseStream", "UE5MainStream"})
        pkg.summary.custom_versions.push_back({resolve_custom_version_key(key), 60, key});
    pkg.names = {"None", "UbergraphPages", "Nodes", "ArrayProperty", "ObjectProperty", "NodePosX", "IntProperty",
                 "FunctionReference", "StructProperty", "MemberReference", "MemberName", "NameProperty", "Invoke",
                  "execute", "exec", "bool", "FunctionGraphs", "GeneratedClass", "NewVariables", "VarName",
                  "MemberParent", "SimpleConstructionScript", "AllNodes", "InternalVariableName", "Active", "Stale",
                  "Entry", "In", "Transition", "Exec"};
    for (auto name : {"/Script/Example", "Blueprint", "EdGraph", "K2Node_CallFunction", "CustomNode"}) {
        auto& item = pkg.imports.emplace_back();
        item.object_name = name;
        item.outer_index = pkg.imports.size() == 1 ? 0 : -1;
    }
    auto add = [&](const char* name, i32 cls, i32 outer, Bytes bytes) {
        auto& item = pkg.exports.emplace_back();
        item.object_name = name;
        item.class_index = cls;
        item.outer_index = outer;
        item.raw_tail = std::move(bytes);
    };
    add("BP_Example", -2, 0, refs(Pages, {2, 5}));
    add("Actions", -3, 1, refs(Nodes, {4, 3}));
    add("Source", -4, 2, node(3, 4, 1));
    add("Target", -5, 2, node(4, 3, 0));
    add("Empty", -3, 1, refs(Nodes, {}));
    add("NotAnEventPage", -3, 1, refs(Nodes, {4}));
    return pkg;
}

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void declarations() {
    auto pkg = fixture();
    Bytes root{0}, pages, generated, variables, name;
    words(pages, {1, 6});
    tag(root, Functions, Array, Object, pages);
    words(generated, {7});
    tag(root, Generated, Object, None, generated);
    words(variables, {1});
    words(name, {Invoke, 0});
    tag(variables, VarName, NameType, None, name);
    words(variables, {None, 0});
    tag(root, Variables, Array, Struct, variables);
    words(root, {None, 0});
    pkg.exports[0].raw_tail = root;
    pkg.exports[5].raw_tail = refs(Nodes, {});
    pkg.exports.emplace_back().object_name = "Generated_C";
    pkg.imports.push_back({"", "Package", 0, "/Script/CoreUObject", "", false});
    pkg.imports.push_back({"", "Class", -6, "Function", "", false});
    auto& fn = pkg.exports.emplace_back();
    fn.class_index = -7;
    fn.outer_index = 7;
    fn.object_name = "NotAnEventPage";
    std::vector<std::string> errors;
    require(extract_blueprint_graphs(pkg, errors).empty(), "function opt-in");
    auto graphs = extract_blueprint_graphs(pkg, errors, true);
    require(errors.empty() && graphs.size() == 1 && graphs[0].is_function, "function graph");
    auto duplicate = pkg;
    Bytes both{0};
    tag(both, Pages, Array, Object, pages);
    tag(both, Functions, Array, Object, pages);
    words(both, {None, 0});
    duplicate.exports[0].raw_tail = both;
    require(extract_blueprint_graphs(duplicate, errors, true).size() == 1 && errors.size() == 1,
            "same graph listed as event and function");
    AssetIndex index;
    index.put("/Game/Test", pkg);
    auto& node = graphs[0].nodes.emplace_back();
    node.function_name = graphs[0].name;
    node.class_path = "/Script/BlueprintGraph.K2Node_FunctionEntry";
    node.variable_name = "Invoke";
    bind_blueprint_members(graphs, index, "/Game/Test");
    require(node.function_binding.status == "Blueprint", "declared function entry");
    node.class_path = "/Script/BlueprintGraph.K2Node_CallFunction";
    require(node.variable_binding.status == "Unknown", "absent owner");
    node.variable_self = true;
    bind_blueprint_members(graphs, index, "/Game/Test");
    require(node.function_binding.status == "Unknown", "call without context");
    require(node.variable_binding.status == "Blueprint" && node.variable_binding.owner == "/Game/Test.Generated_C", "self field");
    TaggedProperty broken;
    broken.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 0}};
    broken.raw_value = variables;
    broken.raw_value[0] = 2;
    std::vector<TaggedPropertyBlock> output;
    require(!decode_struct_array(pkg, broken, output) && output.empty(), "partial variable array");
    pkg.imports.push_back({"", "Class", 0, "Generated_C", "/Plugin/Other", false});
    pkg.exports[6].super_index = -8;
    pkg.exports[7].object_name = "Invoke";
    pkg.exports[2].raw_tail = ::node(3, 4, 1, Exec, -8);
    Bytes event = refs(Pages, {2});
    event.resize(event.size() - 12);
    tag(event, Generated, Object, None, generated);
    tag(event, Variables, Array, Struct, broken.raw_value);
    words(event, {None, 0});
    pkg.exports[0].raw_tail = event;
    auto parent = pkg;
    parent.exports[0].raw_tail = root;
    parent.exports[6].super_index = 0;
    index.put("/Plugin/Other", parent);
    index.put("/Game/Test", pkg);
    auto pages_with_calls = extract_blueprint_graphs(pkg, errors);
    require(errors.empty() && pages_with_calls.size() == 1, "member parent extraction");
    auto& call = pages_with_calls.at(0).nodes.at(1);
    bind_blueprint_members(pages_with_calls, index, "/Game/Test");
    require(call.function_binding.owner == "/Plugin/Other.Generated_C" && call.function_binding.status == "Blueprint",
            "outerless import keeps package");
    call.function_self = true;
    call.variable_self = true;
    call.variable_name = "Invoke";
    bind_blueprint_members(pages_with_calls, index, "/Game/Test");
    require(call.function_binding.owner == "/Game/Test.Generated_C" && call.function_owner == "/Plugin/Other.Generated_C",
            "self override keeps raw parent");
    require(call.variable_binding.status == "Incomplete", "damaged variables must not fall through to parent");

    pkg.imports.push_back({"", "Package", 0, "/Script/Engine", "", false});
    pkg.imports.push_back({"", "Class", -9, "SimpleConstructionScript", "", false});
    pkg.imports.push_back({"", "Class", -9, "SCS_Node", "", false});
    Bytes script;
    words(script, {9});
    auto& cls = pkg.exports[6];
    cls.raw_tail = {0};
    tag(cls.raw_tail, Script, Object, None, script);
    words(cls.raw_tail, {None, 0});
    auto& scs = pkg.exports.emplace_back();
    scs.object_name = "Construction";
    scs.class_index = -10;
    scs.outer_index = 7;
    scs.raw_tail = refs(AllNodes, {10});
    for (auto field : {Active, Stale}) {
        auto& component = pkg.exports.emplace_back();
        component.object_name = pkg.names[field];
        component.class_index = -11;
        component.outer_index = 9;
        component.raw_tail = {0};
        Bytes value;
        words(value, {field, 0});
        tag(component.raw_tail, Internal, NameType, None, value);
        words(component.raw_tail, {None, 0});
    }
    index.put("/Game/Test", pkg);
    const auto& fields = index.find("/Game/Test")->variables.at("/Game/Test.Generated_C");
    require(fields.contains("Active") && !fields.contains("Stale"), "only active construction nodes declare fields");
}

void projection() {
    auto pkg = fixture();
    pkg.imports[0].object_name = "/Script/NiagaraEditor";
    pkg.imports[1].object_name = "Container";
    pkg.imports[2].object_name = "NiagaraGraph";
    pkg.exports[1].raw_tail = refs(Nodes, {4, 3, 6});
    pkg.exports[2].raw_tail = node(3, 4, 1, Exec, 0, 6);
    pkg.exports[5].object_name = "Branch";
    pkg.exports[5].outer_index = 2;
    pkg.exports[5].class_index = -5;
    pkg.exports[5].raw_tail = node(6, 3, 0);
    auto& unrelated = pkg.exports.emplace_back();
    unrelated.object_name = "Unrelated";
    unrelated.class_index = -2;
    SerializationContext complete;
    auto print = [&](SerializationContext& context) {
        const auto model = export_package_to_model(pkg, {}, true, nullptr, &context);
        require(!model.root_entries.empty(), "graph projection failed");
        return vsl::text::print_model(model);
    };
    const auto all = print(complete);
    require(complete.diagnostics.empty(), "unexpected diagnostics on empty graph or unrelated export");
    require(all.find("Source.Outputs.execute -> [Target.Inputs.execute, Branch.Inputs.execute]") != std::string::npos, "lost fan-out");
    pkg.exports[5].raw_tail.pop_back();
    pkg.exports[1].raw_tail = refs(Nodes, {4, 3, 6, 99});
    SerializationContext partial;
    partial.keep_exports = false;
    const auto remaining = print(partial);
    require(partial.exports.empty(), "diagnostic-only projection copied export bytes");
    require(remaining.find("Source.Outputs.execute -> Target.Inputs.execute") != std::string::npos &&
            remaining.find("Branch.Inputs.execute") == std::string::npos, "incorrect partial connections");
    for (auto expected : {"invalid Nodes reference 99", "Branch: cannot decode pins", "Source.execute: unresolved pin",
                          "BP_Example.Actions.Branch: pins unavailable"})
        require(std::ranges::any_of(partial.diagnostics, [&](const auto& s) { return s.find(expected) != std::string::npos; }), expected);

    pkg = fixture();
    pkg.imports[0].object_name = "/Script/Engine";
    pkg.exports[0].raw_tail = refs(Pages, {2, 5, 99});
    pkg.exports[5].raw_tail = refs(Nodes, {});
    require(print(partial).find("Source.Outputs.execute -> Target.Inputs.execute") != std::string::npos, "lost blueprint link");
    require(partial.diagnostics.size() == 1 && partial.diagnostics.front().find("invalid UbergraphPages reference 99") != std::string::npos,
            "missing blueprint page diagnostic or stale pin errors");
    pkg.exports[0].raw_tail = refs(Pages, {2, 5});
    print(partial);
    require(partial.diagnostics.empty(), "previous package diagnostics leaked into a clean export");
}

void graph_links() {
    auto pkg = fixture();
    std::vector<std::string> errors;
    auto read = [&] {
        errors.clear();
        return read_editor_graph(pkg, 2, errors);
    };
    pkg.exports[2].raw_tail = node(3, 4, 1, MacroExec);
    const auto macro = read();
    require(errors.empty() && macro.links.size() == 1 && macro.links.front().is_exec &&
            macro.nodes[1].pins.front().type.category == "Exec", "case-sensitive execution category");
    pkg.names[MacroExec] = "Exec_1";
    require(read().links.empty() && errors.size() == 1, "execution category prefix accepted");

    pkg.imports[0].object_name = "/Script/AnimGraph";
    pkg.imports[1].object_name = "Container";
    pkg.imports[2].object_name = "AnimationStateMachineGraph";
    pkg.imports[3].object_name = "AnimStateEntryNode";
    pkg.imports[4].object_name = "AnimStateNode";
    pkg.exports[2].raw_tail = node(3, 4, 1, Exec, 0, 0, Entry);
    pkg.exports[3].raw_tail = node(4, 3, 0, Transition, 0, 0, In);
    pkg.exports[5].raw_tail = refs(Nodes, {});
    SerializationContext context;
    const auto text = vsl::text::print_model(export_package_to_model(pkg, {}, true, nullptr, &context));
    require(context.diagnostics.empty() && text.find("Source.Outputs.Entry -> Target.Inputs.In") != text.npos,
            "missing initial animation state");
    pkg.imports[2].object_name = "EdGraph";
    require(read().links.empty() && errors.size() == 1, "state input accepted outside state machine");
    pkg.imports[2].object_name = "AnimationStateMachineGraph";
    pkg.imports[4].object_name = "OtherNode";
    require(read().links.empty() && errors.size() == 1, "unknown state input accepted");

    pkg.imports[0].object_name = "/Script/NiagaraEditor";
    pkg.imports[2].object_name = "NiagaraGraph";
    pkg.exports[2].raw_tail = node(3, 4, 1, Data, 0, 4);
    pkg.exports[3].raw_tail = node(4, 3, 0, Data, 0, 3);
    const auto repeated = vsl::text::print_model(export_package_to_model(pkg, {}, true, nullptr, &context));
    require(context.diagnostics.size() == 1 && context.diagnostics.front().find("duplicate connection") != text.npos &&
            repeated.find("Source.Outputs.execute -> [Target.Inputs.execute, Target.Inputs.execute]") != text.npos,
            "lost reciprocal repeated pins");
    pkg.exports[3].raw_tail = node(4, 3, 0, Data);
    require(read().links.size() == 1 && errors.size() == 2 && errors.back().find("one-sided") != text.npos,
            "unmatched repeated pin created an extra connection");
}

void test() {
    declarations();
    projection();
    graph_links();
    auto pkg = fixture();
    std::vector<std::string> errors;
    auto pages = extract_blueprint_graphs(pkg, errors);
    if (!errors.empty()) throw std::runtime_error(errors.front());
    require(pages.size() == 2 && pages[1].nodes.empty(), "page selection");
    const auto& graph = pages[0];
    require(graph.nodes.size() == 2 && graph.nodes[0].class_path == "/Script/Example.CustomNode", "unknown class");
    const auto& call = graph.nodes[1];
    require(call.function_name == "Invoke" && call.properties.size() == 2 && call.x == -48, "tagged properties");
    require(graph.links.size() == 1 && graph.links[0].from_node == 1 && graph.links[0].to_node == 0 &&
            graph.links[0].is_exec, "exec link");
    pkg.exports[2].raw_tail = node(3, 4, 1, Data);
    pkg.exports[3].raw_tail = node(4, 3, 0, Data);
    auto data = extract_blueprint_graphs(pkg, errors);
    require(errors.empty() && data[0].links.size() == 1 && !data[0].links[0].is_exec, "data link");
    for (auto broken : {node(4, 0, 0, Data), node(4, 3, 1, Data), node(4, 3, 0), node(4, 5, 0), Bytes{0}}) {
        pkg.exports[3].raw_tail = broken;
        auto partial = extract_blueprint_graphs(pkg, errors);
        require(!errors.empty() && partial[0].links.empty() && partial[0].nodes.size() == 2, "bad pin");
    }
    pkg = fixture();
    pkg.exports[1].raw_tail = refs(Nodes, {4, 3, 3, -1, 0, 99, 5});
    auto partial = extract_blueprint_graphs(pkg, errors);
    require(errors.size() == 5 && partial[0].nodes.size() == 2 && partial[0].links.size() == 1, "bad node references");
    pkg.exports[1].script_end_offset = 9999;
    partial = extract_blueprint_graphs(pkg, errors);
    require(errors.size() == 1 && partial.size() == 2 && partial[0].nodes.empty(), "bad script offsets");
}
} // namespace

int main() {
    try {
        test();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
