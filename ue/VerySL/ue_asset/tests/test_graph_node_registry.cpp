#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/graph_node_registry.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

using namespace vsl::ext::ue_asset;

static void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

int main(int argc, char** argv) try {
    check(argc == 2, "expected blueprint profile directory");
    std::string error;
    GraphNodeRegistry rules;
    check(rules.load_directory(argv[1], error), error);
    const auto count = rules.size();
    check(count >= 106, "missing built-in rules");
    {
        BlueprintNode node;
        node.class_path = "/Script/BlueprintGraph.K2Node_MacroInstance";
        node.macro_graph = "ForEachLoop";
        node.macro_blueprint = "/Game/Other.StandardMacros";
        check(rules.resolve(node).pins.empty(), "wrong macro package");
        node.macro_blueprint = "/Engine/EditorBlueprintResources/StandardMacros.StandardMacros";
        check(rules.resolve(node).pins.size() == 6, "standard loop");
    }
    {
        BlueprintNode node;
        node.class_path = "/Script/BlueprintGraph.K2Node_MapForEach";
        auto loop = rules.resolve(node);
        check(loop.pins.size() == 7 && loop.pins[1].type.container == 3 && loop.pins[1].type.is_reference &&
              loop.pins[1].type.is_const && loop.pins[1].type.value_type.category == "wildcard", "map signature");
        node.class_path = "/Script/BlueprintGraph.K2Node_SwitchEnum";
        check(rules.resolve(node).title == "Switch on (bad enum)", "enum fallback");
        node.display_values["Enum"] = "EMode";
        check(rules.resolve(node).title == "Switch on EMode", "enum title");
        node.class_path = "/Script/BlueprintGraph.K2Node_ClearDelegate";
        node.display_fields["DelegateReference"]["MemberName"] = "OnDone";
        check(rules.resolve(node).title == "Unbind all Events from OnDone", "nested reference");
        node.class_path = "/Script/BlueprintGraph.K2Node_ComponentBoundEvent";
        node.display_values["DelegatePropertyName"] = "OnDone";
        node.display_values["ComponentPropertyName"] = "Button";
        check(rules.resolve(node).title == "OnDone (Button)", "component title");
        node.class_path = "/Script/GMPEditor.K2Node_ListenMessage";
        check(rules.resolve(node).title == "ListenMessage", "optional pin title");
        auto& pin = node.pins.emplace_back();
        pin.name = "EventName";
        pin.default_value = "Start";
        check(rules.resolve(node).title == "ListenMessage('Start')", "pin title");
        check(rules.find("/Script/GameplayTagsEditor.GameplayTagsK2Node_SwitchGameplayTag") &&
              !rules.find("/Script/BlueprintGraph.K2Node_SwitchGameplayTag"), "gameplay tag class identity");
    }
    BlueprintNode n;
    n.export_index = 8;
    n.class_path = "/Script/BlueprintGraph.K2Node_IfThenElse";
    auto r = rules.resolve(n);
    check(r.known && r.inferred && r.pattern == "Branch" && r.pin_source == GraphPinSource::Profile && r.pins.size() == 4 &&
          r.pins[1].default_value == "true" && r.pins[2].direction == 1 && r.pins[2].owner == 8, "branch");
    n.pins_loaded = true;
    r = rules.resolve(n);
    check(r.pins.empty() && !r.inferred && r.pin_source == GraphPinSource::Instance, "empty saved pins");
    n.pins_loaded = false;
    n.pins.emplace_back().name = "Saved";
    n.pins[0].linked_to.push_back({3, "link"});
    r = rules.resolve(n);
    check(!r.inferred && r.pins.size() == 1 && r.pins[0].name == "Saved", "saved pins take precedence");
    n.class_path = "/Script/Other.K2Node_IfThenElse";
    r = rules.resolve(n);
    check(!r.known && !r.inferred && r.pins.size() == 1 && r.pins[0].linked_to.at(0).owner == 3, "unknown class");
    n.pins.clear();

    n.class_path = "/Script/BlueprintGraph.K2Node_ExecutionSequence";
    r = rules.resolve(n);
    check(r.known && !r.inferred && r.pins.empty() && r.diagnostic.find("output_count") != std::string::npos,
          "sequence requires explicit count");
    GraphNodeContext context;
    context.output_count = 4;
    r = rules.resolve(n, nullptr, context);
    check(r.pin_source == GraphPinSource::Profile && r.handler.empty() &&
          r.rule_source == "flow.vsl#Sequence" && r.pins.size() == 5 && r.pins.front().name == "execute" &&
          r.pins.back().name == "then_3" && r.pins.back().direction && r.pins.back().owner == 8 &&
          r.pins.back().pin_id.empty() && r.pins.back().linked_to.empty(), "sequence expansion");
    context.output_count = std::numeric_limits<std::size_t>::max();
    check(rules.resolve(n, nullptr, context).pins.empty(), "bounded expansion");
    n.class_path = "/Script/BlueprintGraph.K2Node_MultiGate";
    context.output_count = 32;
    r = rules.resolve(n, nullptr, context);
    check(r.pins.size() == 37 && r.pins[1].name == "Out 0" && r.pins[32].name == "Out 31" &&
          r.pins[33].name == "Reset" && !r.pins[33].direction && r.pins[34].name == "IsRandom" &&
          r.pins[35].name == "Loop" && r.pins[36].name == "StartIndex" && r.pins[36].default_value == "-1", "gate");
    context.output_count = 33;
    check(rules.resolve(n, nullptr, context).pins.empty(), "gate maximum");
    n.pins.emplace_back().pin_id = "actual";
    r = rules.resolve(n, nullptr, context);
    check(r.pin_source == GraphPinSource::Instance && r.diagnostic.empty() && !r.inferred &&
          r.pins.size() == 1 && r.pins[0].pin_id == "actual", "saved pins override invalid context");
    n.pins.clear();
    n.class_path = "/Script/BlueprintGraph.K2Node_DoOnceMultiInput";
    check(rules.resolve(n, nullptr, context).pins.empty(), "output count cannot supply input count");
    context.input_count = 2;
    r = rules.resolve(n, nullptr, context);
    check(r.pins.size() == 6 && r.pins[0].name == "A In" && r.pins[3].name == "Reset Out" &&
          r.pins[4].name == "B In" && r.pins[5].name == "B Out", "paired pins in allocation order");
    context.input_count = 26;
    check(rules.resolve(n, nullptr, context).pins.empty(), "checked alphabet range");

    BootstrapRegistry index;
    check(index.load_text(R"(Snapshot : UEReflection {
      Types = [{ Path = "/Script/Test.Example", Kind = "Class",
        Fields = [{ Name = "Amount", Kind = "IntProperty" }],
        Functions = [
          { Name = "EnumCall", ExpandEnumAsExecs = "Result" }
          { Name = "Run", Flags = "0x0", Parameters = [
            { Name = "Scale", Kind = "FloatProperty", Direction = "In", Default = "1.25" }
            { Name = "Ids", Kind = "ArrayProperty", Direction = "Ref", Element = { Name = "Id", Kind = "IntProperty" } }
            { Name = "Result", Kind = "StrProperty", Direction = "Out" }
          ] }
          { Name = "Query", Flags = "0x10000000", DisplayName = "Check", Parameters = [
            { Name = "ReturnValue", Kind = "BoolProperty", Direction = "Return" }
          ] }
        ] }]
    })", error), error);
    n.class_path = "/Script/BlueprintGraph.K2Node_CallFunction";
    n.function_owner = "/Script/Test.Example";
    n.function_name = "Run";
    check(!rules.resolve(n).inferred, "unresolved function");
    r = rules.resolve(n, &index);
    check(r.inferred && r.pins.size() == 6 && r.pins[0].name == "execute" && r.pins[2].name == "self" &&
          r.pins[3].type.subcategory == "float" && r.pins[3].default_value == "1.25" &&
          r.pins[4].type.is_reference && r.pins[4].type.container == 1 && !r.pins[4].direction &&
          r.pins[5].direction && r.pins[5].type.category == "string", "function signature");
    n.class_path = "/Script/BlueprintGraph.K2Node_Event";
    r = rules.resolve(n, &index);
    check(r.pattern == "Event" && r.pins.size() == 4 && r.pins[2].direction && r.pins[3].name == "Ids", "event");
    n.class_path = "/Script/BlueprintGraph.K2Node_CallFunction";
    n.function_name = "EnumCall";
    r = rules.resolve(n, &index);
    check(r.pins.empty() && r.diagnostic.find("ExpandEnumAsExecs") != std::string::npos, "VSL exclusion");
    n.function_name = "Query";
    r = rules.resolve(n, &index);
    check(r.pattern == "Pure" && r.title == "Check" && r.pins.size() == 2 && r.pins[1].direction, "pure call");
    n.class_path = "/Script/BlueprintGraph.K2Node_VariableSet";
    n.variable_owner = n.function_owner;
    n.variable_name = "Amount";
    r = rules.resolve(n, &index);
    check(r.pins.size() == 5 && r.pins[2].type.category == "int" && r.pins[3].name == "Output_Get", "setter");

    const auto profile = R"(Custom : UEGraphNodeSchema { Class = /Script/Test.Node, ExecPattern = .Pure, Handler = test })";
    check(!rules.load_text(profile, error), "unregistered handler");
    check(rules.register_handler("test", [](const BlueprintNode&, const BootstrapRegistry*, ResolvedGraphNode& out) {
        out.pins.emplace_back().name = "External";
    }), "register");
    check(!rules.load_text(std::string(profile) + "\n" + profile, error) && rules.size() == count, "atomic load");
    check(!rules.load_text(R"(Bad : UEGraphNodeSchema { Class = /Script/Test.Bad, ExecPattern = .Pure, Pins = [
        { Name = "X", Direction = .Bad, Type = bool }] })", error), "invalid direction");
    check(rules.load_text(profile, error), error);
    n.class_path = "/Script/Test.Node";
    check(rules.resolve(n).pins.at(0).name == "External", "external handler");
    const GraphNodeProfile profiles[] = {
        {"engine", R"(First : UEGraphNodeSchema { Class = /Script/Test.First, ExecPattern = .Pure })"},
        {"project", R"(Second : UEGraphNodeSchema { Class = /Script/Test.First, ExecPattern = .Pure })"}
    };
    check(!rules.load_profiles(profiles, error) && !rules.find("/Script/Test.First") &&
          error.find("engine#First") != std::string::npos && error.find("project#Second") != std::string::npos,
          "cross-profile conflict and rollback");
    auto handler = [](const BlueprintNode&, const BootstrapRegistry*, const GraphNodeContext& ctx, ResolvedGraphNode& out) {
        if (ctx.input_count) out.pins.emplace_back().name = "Preview";
    };
    check(rules.register_expander("custom", handler, error), error);
    check(!rules.register_expander("custom", handler, error) && error.find("custom") != std::string::npos,
          "duplicate handler diagnostics");
    const GraphNodeProfile combined[] = {profiles[0], {"extra", R"(More : UEGraphNodeSchema {
        Class = /Script/Test.More, ExecPattern = .Pure, Handler = custom })"}};
    check(rules.load_profiles(combined, error), error);
    n.class_path = "/Script/Test.More";
    r = rules.resolve(n, nullptr, context);
    check(rules.find("/Script/Test.First") && r.rule_source == "extra#More" && r.pins.at(0).name == "Preview",
          "composed profiles and context handler");
    GraphNodeRegistry custom;
    const auto repeat = R"(Group : UEGraphNodeSchema {
        Class = /Script/Test.Group, ExecPattern = .Pure, Pins = [
            { Repeat = .InputCount, Min = 1, Max = 3, Pins = [
                { Name = { Prefix = "Item", Value = Index }, Direction = .In, Type = int, Default = 7 }
            ] }
            { Name = "Item3", Direction = .In, Type = int }
        ] })";
    for (const auto& bad : {"4", "4097", "0", "-1", "\"3\""}) {
        std::string text = repeat;
        text.replace(text.find("Max = 3") + 6, 1, bad);
        check(!custom.load_text(text, error) && !custom.size(), "invalid range or generated collision");
    }
    for (const auto& bad : {"Unknown", "\"Index\"", "Row.Name", "Index, Value = Letter"}) {
        std::string text = repeat;
        text.replace(text.find("Index"), 5, bad);
        check(!custom.load_text(text, error), "invalid repeat expression");
    }
    for (const auto& bad : {R"(Class = "/Script/Test.X", ExecPattern = .Pure)",
                            R"(Class = Test.X, ExecPattern = .Pure)",
                            R"(Class = /Script/Test.X, ExecPattern = "Pure")",
                            R"(Class = /Script/Test.X, ExecPattern = .Pure, Pins = [{ Name = "A", Direction = .In, Type = "bool" }])"}) {
        check(!custom.load_text(std::string("Bad : UEGraphNodeSchema { ") + bad + " }", error), "invalid reference kind");
    }
    check(custom.load_text(repeat, error), error);
    n.class_path = "/Script/Test.Group";
    context.input_count = 2;
    r = custom.resolve(n, nullptr, context);
    check(r.pins.size() == 3 && r.pins[1].name == "Item1" && r.pins[1].default_value == "7" &&
          r.pins[2].name == "Item3" && r.handler.empty(), "profile-only extension");
    auto source = [](const BlueprintNode&, const BootstrapRegistry*, const GraphNodeContext&) {
        GraphSourceData data;
        data.rows.emplace_back().name = "Choice";
        return data;
    };
    check(custom.register_source("Choices", source, error), error);
    check(!custom.register_source("Choices", source, error), "duplicate provider");
    const GraphNodeProfile dynamic[] = {
        {"nodes", R"(Choice : UEGraphNodeSchema { Class = /Script/Example.MaterialChoice, ExecPattern = .Pure, Expand = Options })"},
        {"plans", R"(Options : UEGraphExpansion { Source = Choices, Pins = [
            { ForEach = .Rows, Name = { Prefix = "Is", Value = Row.Name }, Direction = .Out, Type = bool }
        ] })"}
    };
    check(!custom.load_text(dynamic[0].text, error) && !custom.find("/Script/Example.MaterialChoice"), "missing expansion rollback");
    check(!custom.load_text(R"(Bad : UEGraphExpansion { Source = Choices, Pins = [
        { Name = Row.Name, Direction = .In, Type = int }] })", error), "unbound row");
    for (const auto& bad : {R"(When = "!Pure")", R"(When = { Not = "Pure" })", R"(ForEach = "Rows")"}) {
        check(!custom.load_text(std::string("Bad : UEGraphExpansion { Source = Choices, Pins = [{ ") + bad +
              R"(, Name = "X", Direction = .In, Type = int }] })", error), "string rule rejected");
    }
    check(custom.load_text(R"(Literal : UEGraphNodeSchema { Class = /Script/Test.Literal, ExecPattern = .Pure, Expand = Text }
        Text : UEGraphExpansion { Source = Choices, Pins = [
            { ForEach = .Rows, Name = "${.item.name}", Direction = .In, Type = text, Default = "$Default" }] })", error), error);
    n.class_path = "/Script/Test.Literal";
    r = custom.resolve(n);
    check(r.pins.size() == 1 && r.pins[0].name == "${.item.name}" && r.pins[0].default_value == "$Default", "literal text");
    check(custom.load_profiles(dynamic, error), error);
    n.class_path = "/Script/Example.MaterialChoice";
    r = custom.resolve(n);
    check(r.expansion_source == "plans#Options" && r.data_source == "Choices" && r.pins.size() == 1 &&
          r.pins[0].name == "IsChoice" && r.pins[0].direction && r.pins[0].type.category == "bool", "source binding");
    n.class_path = "/Script/BlueprintGraph.K2Node_FormatText";
    context.arguments.emplace();
    check(rules.resolve(n, nullptr, context).pins.size() == 2, "known empty argument list");
    context.arguments->push_back("Format");
    r = rules.resolve(n, nullptr, context);
    check(!r.diagnostic.empty() && r.pins.empty(), "dynamic name collision rolls back fixed pins");
    n.pins.emplace_back().pin_id = "saved";
    r = rules.resolve(n);
    check(r.diagnostic.empty() && r.pins.size() == 1 && r.pins[0].pin_id == "saved", "instance before plan");
    const GraphNodeProfile family[] = {
        {"leaf", R"(Leaf : UEGraphNodeSchema {
            Class = /Script/Test.Leaf, Base = /Script/Test.Child, ExecPattern = .Branch
            OverridePins = [{ Name = "Value", Direction = .In, Default = 42 }]
        })"},
        {"child", R"(Child : UEGraphNodeSchema {
            Class = /Script/Test.Child, Base = /Script/Test.Root, Title = "Special"
            OverridePins = [{ Name = "Value", Direction = .In, Type = int }]
        })"},
        {"root", R"(Root : UEGraphNodeSchema {
            Class = /Script/Test.Root, ExecPattern = .Pure, Pins = [
                { Name = "Value", Direction = .In, Type = bool, Default = true }
                { Name = "Value", Direction = .Out, Type = bool }
            ]
        })"}
    };
    check(custom.load_profiles(family, error), error);
    BlueprintNode leaf;
    leaf.class_path = "/Script/Test.Leaf";
    r = custom.resolve(leaf);
    check(r.title == "Special" && r.pattern == "Branch" && r.pins.size() == 2 &&
          r.pins[0].type.category == "int" && r.pins[0].default_value == "42" &&
          r.pins[1].type.category == "bool" && r.rule_source == "leaf#Leaf", "multi-level pin override");
    check(custom.find("/Script/Test.Root")->pins[0].default_value == "true" &&
          custom.find("/Script/Test.Child")->pins[0].default_value.empty(), "isolated inherited defaults");
    check(custom.load_text(R"(Derived : UEGraphNodeSchema {
        Class = /Script/Test.Derived, Base = /Script/Example.MaterialChoice
        OverridePins = [{ Name = "IsChoice", Direction = .Out, Type = int }]
    })", error), error);
    leaf.class_path = "/Script/Test.Derived";
    r = custom.resolve(leaf);
    check(r.expansion_source == "plans#Options" && r.pins.at(0).type.category == "int", "override expanded pin");
    leaf.pins.emplace_back().type.category = "text";
    check(custom.resolve(leaf).pins.at(0).type.category == "text", "instance bypasses pin overrides");
    const auto before = custom.size();
    for (const auto* bad : {R"(Base = /Script/Test.Missing)", R"(Base = "/Script/Test.Root")",
             R"(Base = /Script/Test.Root, OverridePins = [{ Name = "Typo", Direction = .In, Type = int }])",
             R"(Base = /Script/Test.Root, OverridePins = [{ Name = "Value", Direction = .In, Default = "true" }])",
             R"(Base = /Script/Test.Other } Other : UEGraphNodeSchema { Class = /Script/Test.Other, Base = /Script/Test.Bad)"}) {
        check(!custom.load_text(std::string("Bad : UEGraphNodeSchema { Class = /Script/Test.Bad, ") + bad + " }", error)
              && custom.size() == before, "invalid inheritance rolls back");
    }
    std::cout << count << " built-in graph node rules passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
