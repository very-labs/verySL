#include "vsl/ext/ue_asset/blueprint_analysis.hpp"
#include <cstddef>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace vsl::ext::ue_asset;
namespace {
void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
void reaching() {
    BlueprintGraph g;
    for (auto type : {"FunctionEntry", "IfThenElse", "VariableSet", "VariableSet", "VariableGet", "Knot",
                      "CallFunction", "VariableSet", "VariableSet", "CallFunction", "VariableSet", "CallFunction"}) {
        auto& n = g.nodes.emplace_back();
        n.export_index = static_cast<i32>(g.nodes.size());
        n.class_path = std::string("/Script/BlueprintGraph.K2Node_") + type;
        n.variable_self = true;
        n.variable_name = "Count";
        n.variable_binding = {"Blueprint", "/Game/A.A_C", "Count"};
        n.pins.emplace_back().name = "Count";
        n.pins.emplace_back().name = "then";
        n.pins.back().direction = 1;
        n.pins.emplace_back().name = "else";
        n.pins.back().direction = 1;
    }
    g.nodes[7].variable_binding.owner = "/Game/B.B_C";
    g.nodes[8].pins.emplace_back().name = "self";
    g.nodes[11].pins[1].type.category = "exec";
    g.links = {{0,1,1,0,true}, {1,1,2,0,true}, {2,1,3,0,true}, {3,1,6,0,true}, {1,2,6,0,true},
               {4,1,5,0,false}, {5,1,6,0,false}, {5,1,9,0,false}, {6,1,7,0,true}, {7,1,8,0,true},
               {8,1,9,0,true}, {10,1,6,0,true}, {4,1,11,0,false}, {0,1,8,3,false}, {0,1,3,0,false}};
    BlueprintAnalysis index;
    index.add("/Game/A", g);
    auto rows = index.reaching("/Game/A", 5);
    check(rows.size() == 6, "two consumers, disconnected node and possible alias");
    for (const auto& r : rows) {
        if (r.source == 4) check(r.input == "Count" && r.values.size() == 1 && r.values[0].from == 1 &&
                                 r.path[1].output == "then", "latest write and assignment source");
        else if (r.source == 1) check(r.kind == "entry" && r.path[1].output == "else", "unassigned branch");
        else if (r.source == 9) check(r.kind == "possible-alias" && r.consumer == 10, "alias preserves older writes");
        else check(!r.source && r.consumer == 12 && r.kind == "unreachable", "exclude dead and shadowed writes");
    }
    g.links = {{0,1,3,0,true}, {4,1,3,0,false}, {3,1,3,0,true}};
    BlueprintAnalysis loop;
    loop.add("/Game/A", g);
    rows = loop.reaching("/Game/A", 5);
    check(rows.size() == 2 && rows[0].source == 4 && rows[0].path.size() == 2 && rows[1].kind == "entry",
          "assignment reads previous iteration or incoming value");
    g.nodes[4].variable_self = false;
    BlueprintAnalysis external;
    external.add("/Game/A", g);
    try { external.reaching("/Game/A", 5); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("external receiver accepted");
}
void influence() {
    auto add = [](BlueprintGraph& g, const char* type, const char* name) {
        auto& n = g.nodes.emplace_back();
        n.export_index = static_cast<i32>(g.nodes.size());
        n.class_path = std::string("/Script/BlueprintGraph.K2Node_") + type;
        n.variable_name = n.function_name = name;
        n.variable_binding = n.function_binding = {"Blueprint", "/Game/A.A_C", name};
        n.variable_self = n.function_self = true;
        for (auto pin : {"Value", "then", "else", "Value", "Condition"}) n.pins.emplace_back().name = pin;
        for (auto i : {1, 2, 3}) n.pins[i].direction = 1;
    };
    BlueprintGraph g, body;
    add(g, "Event", "Begin");
    add(g, "VariableSet", "Flag");
    add(g, "VariableGet", "Flag");
    add(g, "IfThenElse", "Branch");
    add(g, "CallFunction", "Apply");
    add(g, "VariableSet", "Count");
    add(g, "CallFunction", "Join");
    add(g, "VariableGet", "Count");
    add(g, "CallFunction", "Display");
    add(g, "CallFunction", "OldValue");
    add(g, "Knot", "OldPath");
    g.links = {{0,1,9,0,true}, {9,1,1,0,true}, {1,1,3,0,true}, {2,3,3,4,false}, {3,1,4,0,true},
               {3,2,5,0,true}, {4,1,6,0,true}, {5,1,6,0,true}, {6,1,8,0,true}, {7,3,8,0,false},
               {2,3,10,0,false}, {10,3,9,0,false}};
    body.is_function = true;
    body.generated_class = "/Game/A.A_C";
    body.name = "Apply";
    add(body, "FunctionEntry", "Apply");
    add(body, "VariableSet", "Count");
    add(body, "FunctionResult", "Return");
    body.links = {{0,1,1,0,true}, {1,1,2,0,true}, {0,3,1,0,false}, {0,3,2,0,false}};
    auto query = [&] {
        BlueprintAnalysis a;
        a.add("/Game/A", g);
        a.add("/Game/B", body);
        return a.influence({"/Game/A", 2});
    };
    auto rows = query();
    bool yes = false, no = false, invoked = false, display = false;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        check(r.parent <= i && (r.parent || r.kind == "start"), "causal parent order");
        check(r.name != "Join" && r.name != "OldPath" && r.name != "OldValue", "exclude join and pre-write use");
        if (r.kind == "control" && r.output == "then" && r.site.node == 5) yes = true;
        if (r.kind == "control" && r.output == "else" && r.site.node == 6) no = true;
        if (r.kind == "invoke" && r.name == "Count" && r.calls.at(0).node == 5) invoked = true;
        if (r.name == "Display" && rows.at(r.parent - 1).kind == "member") display = true;
    }
    check(yes && no && invoked && display, "branch controls call and write, then reaches later consumer");
    g.links = {{0,1,1,0,true}, {1,1,4,0,true}, {2,3,4,0,false}, {4,1,8,0,true}, {4,3,8,0,false}};
    rows = query();
    bool argument = false, returned = false;
    for (const auto& r : rows) {
        if (r.kind == "argument" && r.name == "Count") argument = true;
        if (r.kind == "return" && r.name == "Display" && r.calls.empty()) returned = true;
    }
    check(argument && returned, "argument and return follow matching call frame");
    body.nodes[0].pins.push_back(body.nodes[0].pins[3]);
    for (const auto& r : query()) check(r.kind != "argument", "ambiguous argument stays local");
    g.links = {{0,1,1,0,true}, {1,1,3,0,true}, {2,3,3,4,false}, {3,1,5,0,true},
               {5,1,3,0,true}, {3,2,6,0,true}};
    rows = query();
    check(rows.size() == 4 && rows.back().site.node == 6 && rows.back().kind == "control", "loop excludes common exit");
}
void effects() {
    auto add = [](BlueprintGraph& graph, const char* type) {
        auto& n = graph.nodes.emplace_back();
        n.export_index = static_cast<i32>(graph.nodes.size());
        n.class_path = std::string("/Script/BlueprintGraph.K2Node_") + type;
        n.variable_binding = {"Blueprint", "/Game/Base.Base_C", "Count"};
        n.function_binding = {"Blueprint", "/Game/Base.Base_C", "Update"};
        n.variable_self = n.function_self = true;
        n.pins.emplace_back().name = "Count";
        n.pins.emplace_back().name = "then";
        n.pins.back().direction = 1;
        n.pins.emplace_back().name = "self";
    };
    BlueprintGraph caller, body;
    for (auto type : {"Event", "VariableSet", "CallFunction", "CallFunction", "VariableGet", "Knot", "IfThenElse"})
        add(caller, type);
    caller.links = {{0,1,1,0,true}, {1,1,2,0,true}, {2,1,3,0,true}, {3,1,6,0,true}, {4,1,5,0,false}, {5,1,6,0,false}};
    body.generated_class = "/Game/Base.Base_C";
    body.is_function = true;
    body.name = "Update";
    for (auto type : {"FunctionEntry", "VariableSet", "VariableGet", "IfThenElse", "FunctionResult"}) add(body, type);
    body.links = {{0,1,3,0,true}, {2,1,3,0,false}, {3,1,1,0,true}, {1,1,4,0,true}};
    auto build = [&] {
        BlueprintAnalysis a;
        a.add("/Game/Actor", caller);
        a.add("/Game/Base", body);
        return a;
    };
    BlueprintSite entry{"/Game/Actor", 1}, outer{"/Game/Actor", 2}, inner{"/Game/Base", 2};
    auto a = build();
    auto rows = a.impact(outer);
    check(rows.size() == 1 && rows[0].site.node == 3 && rows[0].calls.at(0).node == 3, "caller reaches first call only");
    rows = a.impact(inner, entry);
    check(rows.size() == 2 && rows[0].site.node == 5 && rows[0].consumer == 7 && rows[0].data.size() == 2 &&
          rows[0].source_calls.at(0).node == 4 && rows[1].calls.at(0).node == 4 && rows[1].source_calls.at(0).node == 3,
          "second call reads first write and replaces it before returning");
    body.nodes[3].pins.emplace_back().name = "else";
    body.nodes[3].pins.back().type.category = "exec";
    body.nodes[3].pins.back().direction = 1;
    check(build().impact(outer).size() == 3, "open branch preserves incoming value");
    body.links.push_back({3,3,4,0,true});
    check(build().impact(outer).size() == 3, "conditional return merges definitions");
    caller.links.push_back({0,1,2,2,false});
    caller.links.push_back({0,1,3,2,false});
    check(build().impact(inner, entry).empty(), "foreign receiver stays opaque");
    add(body, "CallFunction");
    body.links.push_back({1,1,5,0,true});
    bool recursive = false;
    for (const auto& r : build().effects({"/Game/Base", 1})) if (r.kind == "recursive-call") recursive = true;
    check(recursive, "recursive calls have explicit boundaries");
}
void interprocedural() {
    BlueprintGraph a;
    a.generated_class = "/Game/A.A_C";
    a.name = "Run";
    a.is_function = true;
    auto add = [](BlueprintGraph& g, i32 id, const char* type) -> BlueprintNode& {
        auto& n = g.nodes.emplace_back();
        n.export_index = id;
        n.class_path = std::string("/Script/BlueprintGraph.K2Node_") + type;
        n.pins.emplace_back().name = "Arg";
        n.pins.emplace_back().name = "Value";
        n.pins.back().direction = 1;
        return n;
    };
    BlueprintGraph b;
    b.generated_class = "/Plugin/B.B_C";
    b.name = "Run";
    b.is_function = true;
    add(b, 1, "FunctionEntry").pins[1].name = "Arg";
    add(b, 2, "FunctionResult").pins[0].name = "Value";
    add(b, 3, "CallFunction").function_binding = {"Blueprint", a.generated_class, "Run"};
    b.links = {{0,1,1,0,false}};
    add(a, 1, "VariableGet");
    add(a, 2, "CallFunction").function_binding = {"Blueprint", b.generated_class, "Run"};
    add(a, 3, "CallFunction").function_binding = {"Blueprint", b.generated_class, "Run"};
    add(a, 4, "VariableSet");
    add(a, 5, "CallFunction").function_binding = {"External", b.generated_class, "Run"};
    a.links = {{0,1,1,0,false}, {1,1,2,0,false}, {2,1,3,0,false}};
    BlueprintAnalysis index;
    index.add("/Game/A", a);
    index.add("/Plugin/B", b);
    auto calls = index.chain(a.generated_class, "Run");
    check(calls.size() == 4 && calls.back().depth == 2 && calls.back().caller == b.generated_class,
          "same name, repeated calls, cycle and unresolved leaf");
    auto reverse = index.chain(b.generated_class, "Run", true);
    check(reverse.size() == 3 && reverse.back().depth == 2, "reverse cycle excludes external");
    auto rows = index.origins("/Game/A", 4, "Arg");
    check(rows.size() == 10 && rows[1].kind == "return" && rows[2].package == "/Plugin/B" &&
          rows[3].kind == "parameter" && rows[4].node == 3 && rows[8].node == 2 &&
          rows.back().node == 1 && rows.back().kind == "variable", "two calls return to distinct sites");
    a.links.back().from_node = 4;
    BlueprintAnalysis opaque;
    opaque.add("/Game/A", a);
    opaque.add("/Plugin/B", b);
    check(opaque.origins("/Game/A", 4, "Arg").back().kind == "opaque-call", "no guessed external sources");
    b.nodes[2].function_binding.owner = b.generated_class;
    b.links[0].from_node = 2;
    BlueprintAnalysis recursive;
    recursive.add("/Plugin/B", b);
    check(recursive.origins("/Plugin/B", 2, "Value").back().kind == "recursive-call", "recursion boundary");
}
}
int main() try {
    influence();
    effects();
    reaching();
    interprocedural();
    BlueprintGraph graph;
    graph.name = "Run";
    graph.export_index = 3;
    for (auto type : {"FunctionEntry", "CallFunction", "VariableGet", "VariableSet", "CallFunction"}) {
        auto& node = graph.nodes.emplace_back();
        node.export_index = 10 * static_cast<i32>(graph.nodes.size());
        node.class_path = std::string("/Script/BlueprintGraph.K2Node_") + type;
        node.function_binding = {"Blueprint", "/Other/B.B_C", "Run"};
        node.variable_binding = {"Native", "/Script/Test.Base", "Count"};
        node.pins.emplace_back().name = "In";
        node.pins.emplace_back().name = "Out";
    }
    graph.nodes.back().function_binding.status = "External";
    graph.nodes[0].pins.emplace_back().name = "Else";
    graph.links = {{0,1,1,0,true}, {1,1,3,0,true}, {3,1,0,0,true}, {2,1,3,0,false}, {0,1,3,0,true}, {0,2,3,0,true}};
    BlueprintAnalysis analysis;
    analysis.add("/Game/A", graph);
    graph.nodes[1].function_binding.owner = "/Game/B.B_C";
    graph.nodes[2].variable_binding.status = "Local";
    analysis.add("/Game/B", graph);
    auto callers = analysis.references(BlueprintUseKind::Call, "/Other/B.B_C", "Run");
    check(analysis.uses().size() == 8 && callers.size() == 1 && callers[0].node_index == 20 &&
          callers[0].package == "/Game/A", "cross-package calls exclude entries and unresolved references");
    check(analysis.references(BlueprintUseKind::Read, "/Script/Test.Base", "Count").size() == 1 &&
          analysis.references(BlueprintUseKind::Write, "/Script/Test.Base", "Count").size() == 2, "reads and writes");
    auto edges = analysis.trace("/Game/A", 10, true);
    check(edges.size() == 5 && edges[2].output == "Else", "cycle and parallel branches");
    auto back = analysis.trace("/Game/A", 10, true, true, 20);
    check(back.size() == 2 && back.front().from == 40 && back.back().from == 20, "reverse traversal order");
    check(analysis.trace("/Game/A", 10, true, false, 40).size() == 1, "shortest path");
    auto path = analysis.trace("/Game/A", 40, false, true, 30);
    check(path.size() == 1 && path[0].from == 30 && path[0].to == 40 && path[0].output == "Out", "reverse data");
    check(analysis.trace("/Game/A", 30, true).empty(), "separate execution wires");
    BlueprintGraph knot;
    knot.name = "Knot";
    knot.export_index = 4;
    for (auto type : {"VariableGet", "Knot", "CallFunction"}) {
        auto& n = knot.nodes.emplace_back();
        n.export_index = 100 + static_cast<i32>(knot.nodes.size());
        n.class_path = std::string("/Script/BlueprintGraph.K2Node_") + type;
        n.pins.emplace_back().name = "In";
        auto& out = n.pins.emplace_back();
        out.name = "Out";
        out.direction = 1;
    }
    knot.nodes[2].pins.emplace_back().name = "Missing";
    knot.links = {{0, 1, 1, 0, false}, {1, 1, 2, 0, false}};
    BlueprintAnalysis ka;
    ka.add("/Game/K", knot);
    auto traced = ka.origins("/Game/K", 103, "In");
    check(traced.size() == 4 && traced[1].kind == "reroute" &&
          traced.back().node == 101 && traced.back().kind == "variable", "knot reroute origin");
    auto missing = ka.origins("/Game/K", 103, "Missing");
    check(missing.size() == 1 && missing.front().kind == "unconnected", "unconnected pin origin");
    bool rejected_missing = false;
    try { ka.origins("/Game/K", 103, "NoSuchPin"); } catch (const std::invalid_argument&) { rejected_missing = true; }
    check(rejected_missing, "unknown start input rejected");
    BlueprintGraph cyc;
    cyc.name = "Cycle";
    cyc.export_index = 5;
    auto& cn = cyc.nodes.emplace_back();
    cn.export_index = 201;
    cn.class_path = "/Script/BlueprintGraph.K2Node_Knot";
    cn.pins.emplace_back().name = "In";
    auto& cout = cn.pins.emplace_back();
    cout.name = "Out";
    cout.direction = 1;
    cyc.links = {{0, 1, 0, 0, false}};
    BlueprintAnalysis ca;
    ca.add("/Game/C", cyc);
    auto looped = ca.origins("/Game/C", 201, "In");
    check(looped.size() == 3 && looped.back().kind == "cycle", "cycle pin origin");
    try {
        analysis.trace("/Game/A", 30, true, false, 40);
    } catch (const std::runtime_error&) { return 0; }
    throw std::runtime_error("unreachable destination accepted");
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
