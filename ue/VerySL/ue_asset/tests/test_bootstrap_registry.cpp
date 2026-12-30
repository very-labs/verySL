#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/export_text.hpp"
#include "vsl/ext/ue_asset/graph_node_registry.hpp"
#include "vsl/text/parser.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>

using namespace vsl::ext::ue_asset;
namespace fs = std::filesystem;

namespace {
void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

const std::string base = R"(
package /ue/reflection
Snapshot : /ue/bootstrap/reflection/UEReflection {
    Version = 3
    Types = [
        { Path = "/Script/Test.Base", Kind = "Class", Fields = [
            { Name = "Score", Kind = "IntProperty", ArrayDim = 2 }
            { Name = "Parts", Kind = "ArrayProperty", Element = { Name = "Parts", Kind = "StructProperty", Target = "/Script/Test.Part" } }
        ], DeprecatedFields = [
            { Name = "FormerPart", Kind = "ObjectProperty", Flags = "0x0000000020000000", Target = "/Script/Test.Part" }
        ], Functions = [
            { Name = "Run", WorldContext = "World", Parameters = [
                { Name = "World", Kind = "ObjectProperty", Direction = "In", Default = "" }
                { Name = "ReturnValue", Kind = "BoolProperty", Direction = "Return" }
            ] }
        ] }
        { Path = "/Script/Test.Child", Kind = "Class", Super = "/Script/Test.Base", Interfaces = ["ITest"] }
        { Path = "/Script/Test.Part", Kind = "Struct", Fields = [
            { Name = "Flags", Kind = "ArrayProperty", Element = { Name = "Flags", Kind = "BoolProperty" } }
        ] }
        { Path = "/Script/Other.Part", Kind = "Struct" }
        { Path = "/Script/Test.Mode", Kind = "Enum", Values = [{ Name = "A", Value = "-1", Hidden = true }] }
    ]
    Defaults = [
        { Object = "/Script/Test.Default__Child", Class = "/Script/Test.Child", Values = [
            { Name = "Score", Index = 0, Value = "1" }
            { Name = "Score", Index = 1, Config = true, Value = "2" }
        ] }
        { Object = "/Script/Test.Default__Child:Root", Class = "/Script/Test.Base", Values = [{ Name = "Token", Unstable = true }] }
    ]
    StructDefaults = [{ Struct = "/Script/Test.Part", Values = [{ Name = "Flag", Value = "" }] }]
    Redirects = [
        { Kind = "Class", Old = "Legacy", New = "/Script/Prev.Child" }
        { Kind = "Package", Old = "/Script/Prev", New = "/Script/Test" }
        { Kind = "Struct", Old = "OldPart", New = "/Script/Test.Part" }
        { Kind = "Property", Old = "/Script/Test.Base:Amount", New = "Score" }
        { Kind = "Function", Old = "Base.Do", New = "Base.Run" }
        { Kind = "Function", Old = "/Script/Removed.Actor:OldRun", New = "/Script/Test.Base:Run" }
        { Kind = "Object", Old = "OldRoot", New = "/Script/Test.Default__Child:Root" }
        { Kind = "Enum", Old = "OldMode", New = "/Script/Test.Mode" }
        { Kind = "EnumValue", Old = "Mode::Old", New = "Mode::A" }
    ]
})";

struct Fixtures {
    fs::path path = fs::temp_directory_path() / ("vsl-bootstrap-" + std::to_string(std::random_device{}()));
    Fixtures() { require(fs::create_directory(path), "create temporary directory"); }
    ~Fixtures() { std::error_code ec; fs::remove_all(path, ec); }
    std::string write(const char* file, const std::string& contents) const {
        auto out = path / file;
        std::ofstream f(out);
        require(bool(f << contents), "write bootstrap fixture");
        return out.string();
    }
};

void domains() {
    Fixtures fixtures;
    auto types = fixtures.write("types.vsl", R"(S : UEReflection {
        Engine = "Test"
        Types = [
            { Path = "/Script/Test.A", Kind = "Class", Super = "/Script/BlueprintGraph.K2Node", Flags = "0x01" }
            { Path = "/Script/Test.B", Kind = "Class", Super = "/Script/Test.A" }
            { Path = "/Script/Test.C", Kind = "Class", Super = "/Script/Test.B" }
            { Path = "/Script/BlueprintGraph.K2Node", Kind = "Class", Super = "/Script/Test.Root" }
            { Path = "/Script/Test.Root", Kind = "Class" }
        ]
        MaterialPins = [{ Class = "/Script/Test.B", Inputs = [{ Name = "", Field = "Input" }], Outputs = [{ Name = "RGB", Mask = 7 }] }]
        MaterialAttributes = [{ Guid = "ABCD1234ABCD1234ABCD1234ABCD1234", Name = "Color", Property = "MP_Color",
            ValueType = 4294967296, Frequency = 3, Default = [-1, 0.25, 0, 1] }]
        PanelSlots = [{ Panel = "/Script/Test.B", Slot = "Slot1" }]
        CustomVersions = [{ Guid = "ABCD1234ABCD1234ABCD1234ABCD1234", Name = "Fixture", Version = -1 }]
        Extensions = [{ Module = "Test", Domain = "Example", Version = 1, Key = "Sample", Values = [{ Name = "Text", Value = "" }] }]
    })");
    auto actions = fixtures.write("actions.vsl", R"(S : UEReflection {
        K2Nodes = [{ Class = "/Script/Test.B", Module = "Test", Status = "Probed", Super = "/Script/Test.A" }]
        K2Actions = [{ Class = "/Script/Test.B", Action = "Default", Graph = "EventGraph", Static = true, Pins = [
            { Name = "Go", Direction = "Out", Category = "exec" }
            { Name = "Count", Direction = "In", Category = "int", Default = "42", Hidden = true, Reference = true, Const = true }
        ] }]
    })");
    auto project = fixtures.write("project.vsl", R"(S : UEReflection { PanelSlots = [{ Panel = "/Script/Test.B", Slot = "Slot2" }] })");
    auto layout = fixtures.write("layout.vsl", R"(S : UEReflection { Engine = "Test", NativeLayouts = [] })");
    BootstrapRegistry registry;
    std::string error;
    std::vector<size_t> visits;
    require(registry.load_files({{types, layout}, {actions}, {project}}, error, [&](const auto&, size_t layer, auto&) {
        visits.push_back(layer);
        return true;
    }), error);
    require(visits == std::vector<size_t>{0, 0, 1, 2}, "one visit per shard");
    auto pins = registry.material_pins("B");
    require(pins && pins->inputs.at(0).name.empty() && pins->inputs[0].field == "Input" && pins->outputs.at(0).mask == 7, "material");
    auto attr = registry.material_attribute("abcd1234abcd1234abcd1234abcd1234");
    require(attr && attr->value_type == 4294967296ULL && attr->default_value[0] == -1 && attr->default_value[1] == 0.25, "attribute");
    auto slot = registry.panel_slot("B");
    require(slot && *slot == "Slot2", "panel override");
    auto version = registry.custom_version(attr->guid);
    require(version && version->version == -1, "signed version");
    auto ext = registry.extension("Test", "Example", "Sample");
    require(ext && ext->values.at("Text").empty() && registry.extensions().size() == 1, "extension");
    auto nodes = registry.k2_nodes();
    require(nodes.size() == 3 && nodes[0]->is_abstract && nodes[1]->status == "Probed" && nodes[2]->status == "Unprobed", "K2 discovery");
    require(registry.k2_actions().size() == 1 && !registry.k2_action("B", "Other"), "action identity");

    GraphNodeRegistry rules;
    require(rules.load_text(R"(B : UEGraphNodeSchema { Class = /Script/Test.B, ExecPattern = .Branch })", error), error);
    BlueprintNode n;
    n.class_path = "/Script/Test.B";
    n.export_index = 17;
    auto result = rules.resolve(n, &registry);
    require(result.inferred && result.pins.size() == 2 && result.pins[0].direction == 1 && result.pins[0].owner == 17 &&
            result.pins[1].default_value == "42" && result.pins[1].type.is_const && result.pins[1].type.is_reference &&
            result.pins[0].pin_id.empty() && result.pins[0].linked_to.empty(), "template preview without identity or links");
    n.pins.emplace_back().name = "Real";
    require(rules.resolve(n, &registry).pins.at(0).name == "Real", "instance first");
    n.pins.clear();
    n.class_path = "/Script/Test.C";
    require(rules.resolve(n, &registry).pins.empty(), "no inherited templates");
    auto conflict = fixtures.write("bad.vsl", R"(S : UEReflection { Engine = "Other", PanelSlots = [] })");
    require(!registry.load_files({{types}, {}, {conflict}}, error) && error.find("Engine") != std::string::npos, "engine conflict");
    require(!registry.load_files({{types}, {}, {}}, error, [](const auto&, size_t, auto& msg) {
        msg = "visitor failed";
        return false;
    }) && error.find("types.vsl") != std::string::npos && registry.panel_slot("B") == slot, "visitor rollback");
    auto disabled = fixtures.write("disabled.vsl", R"(S : UEReflection { K2Nodes = [{ Class = "/Script/Test.B", Status = "Disabled" }] })");
    require(registry.load_files({{types, actions}, {}, {disabled}}, error), error);
    n.class_path = "/Script/Test.B";
    require(rules.resolve(n, &registry).pins.empty(), "disabled template");
    auto initial = fixtures.write("initial.vsl", R"(S : UEReflection {
        K2Actions = [{ Class = "/Script/Test.B", Action = "Default", Graph = "EventGraph", Static = false,
            Pins = [{ Name = "First", Direction = "Out", Category = "exec" }] }]
    })");
    require(registry.load_files({{types, actions}, {}, {initial}}, error), error);
    require(registry.k2_action("B") && !registry.k2_action("B")->is_static &&
            rules.resolve(n, &registry).pins.empty(), "initial shape cannot supply instance pins");
}

void exercise() {
    BootstrapRegistry registry;
    std::string error;
    auto parsed = vsl::text::parse_text(base);
    require(!parsed.diags.has_errors(), "parse fixture");
    require(registry.load_snapshot(parsed.model, error), error);
    require(registry.type_count() == 5 && registry.is_a("Legacy", "Base") && !registry.is_a("Base", "Child"), "inheritance");
    const auto inventory = registry.types();
    require(inventory.size() == registry.type_count() && inventory.front()->path == "/Script/Other.Part" &&
            inventory.back()->path == "/Script/Test.Part", "stable enumeration includes both qualified names");
    require(registry.super_of("Child") == "/Script/Test.Base" && !registry.find_type("Part"), "unambiguous short names");
    auto fn = registry.find_function("Child", "Do");
    require(fn && fn->parameters.size() == 2 && fn->parameters[0].default_value == "" &&
            fn->parameters[1].direction == "Return" && fn->metadata.at("WorldContext") == "World", "function signature");
    require(registry.find_function("/Script/Removed.Actor", "OldRun") == fn, "moved function");
    auto parts = registry.find_property("Child", "Parts");
    require(parts && parts->element && parts->element->target == "/Script/Test.Part", "nested property");
    const auto* former = registry.find_serialized_property("Child", "FormerPart");
    require(former && former->target == "/Script/Test.Part" && !registry.find_property("Base", "FormerPart") &&
            registry.find_serialized_property("Child", "Parts") == parts, "deprecated properties are for existing tags only");
    const auto schema = export_text_property_type(*parts, registry);
    const auto array = ExportTextShape::Collection;
    std::string text;
    require(decode_export_text("((Flags=))", array, text, &schema) && text == "[{Flags = []}]", "reflected nested empty array");
    auto edit = vsl::text::parse_text("package /test\nResult = [{Flags = [true]}, {Flags = [false]}]\n");
    require(!edit.diags.has_errors(), "parse reflected edit");
    const auto value = edit.model.value_of_entry(edit.model.root_entries.front());
    require(rewrite_export_text("((Flags=))", array, edit.model, value, text, &schema) &&
            text == "((Flags=(True)),(Flags=(False)))", "reflected nested write");
    require(decode_export_text(text, array, text, &schema), "reflected nested read back");
    auto checked = vsl::text::parse_text("package /test\nResult = " + text + '\n');
    require(!checked.diags.has_errors() && checked.model.structural_equals(edit.model), "reflected nested round trip");
    auto score = registry.cdo_default("Legacy", "Amount", 1);
    require(score && score->config && score->value == "2" && !registry.cdo_default("Legacy", "Score", 2), "indexed default");
    auto token = registry.cdo_default("Child", "Token", 0, "Root");
    require(token && token->unstable && token == registry.object_default("OldRoot", "Token"), "subobject stability");
    auto flag = registry.struct_default("OldPart", "Flag");
    require(flag && !flag->unstable && flag->value.empty(), "empty default");
    auto mode = registry.find_type("OldMode");
    require(mode && mode->values.at(0).hidden && registry.resolve("EnumValue", "Mode::Old") == "Mode::A", "enum");

    Fixtures fixtures;
    auto engine = fixtures.write("engine.vsl", base);
    auto fork = fixtures.write("fork.vsl", R"(S : UEReflection {
        Defaults = [{ Object = "/Script/Test.Default__Child", Class = "/Script/Test.Child", Values = [{ Name = "Score", Value = "3" }] }]
        Types = [{ Path = "/Script/Test.Child", Kind = "Class", Super = "/Script/Test.Base", Category = "Fork" }]
    })");
    auto project = fixtures.write("project.vsl", R"(S : UEReflection {
        Defaults = [{ Object = "/Script/Test.Default__Child", Class = "/Script/Test.Child", Values = [{ Name = "Score", Value = "4" }] }]
        Redirects = [{ Kind = "EnumValue", Old = "Mode::Old", New = "Mode::B" }]
    })");
    require(registry.load_files({{engine}, {fork}, {project}}, error), error);
    auto child = registry.find_type("Child");
    require(child && child->metadata.at("Category") == "Fork" && registry.resolve("EnumValue", "Mode::Old") == "Mode::B", "overlay");
    auto first = registry.cdo_default("Child", "Score");
    auto second = registry.cdo_default("Child", "Score", 1);
    require(first && first->value == "4" && second && second->value == "2", "element override");
    require(!registry.load_files({{engine}, {fork}, {project, project}}, error) && !error.empty(), "duplicate layer");
    for (auto bad : {"invalid = [", "S : Other { Types = [] }", "S : UEReflection { Types = 0 }",
                     R"(S : UEReflection { Types = [{ Path = "A", Kind = "Class", Flags = "0x00000000000000080" }] })",
                     R"(S : UEReflection { Types = [{ Path = "A", Kind = "Class", Flags = "80" }] })",
                     R"(S : UEReflection { Types = [{ Path = "A", Kind = "Class", Fields = [
                         { Name = "Ref", Kind = "ObjectProperty", Flags = "0x1000!" }] }] })",
                     R"(S : UEReflection { Types = [{ Path = "A", Kind = "Class", Functions = [
                         { Name = "Run", Flags = "0x" }] }] })",
                     R"(S : UEReflection { Types = [{ Path = "/Script/Engine.Example_C", Kind = "Class", Functions = [
                         { Name = "Changed__DelegateSignature", MemberGuid = "11112222333344445555666677778888" }] }] })",
                     R"(S : UEReflection { Types = [{ Path = "/Game/Example.Example_C", Kind = "Class", Functions = [
                         { Name = "Changed__DelegateSignature", MemberGuid = "00000000000000000000000000000000" }] }] })",
                     R"(S : UEReflection { Types = [{ Path = "/Game/Example.Example_C", Kind = "Class", Functions = [
                         { Name = "Changed__DelegateSignature", MemberGuid = "11112222333344445555666677778888" }
                         { Name = "Updated__DelegateSignature", MemberGuid = "11112222333344445555666677778888" }] }] })",
                     R"(S : UEReflection { Types = [{ Path = "A", Kind = "Class", Super = "A" }] })",
                     R"(S : UEReflection { Redirects = [{ Kind = "Class", Old = "A", New = "B" } { Kind = "Class", Old = "B", New = "A" }] })",
                     R"(S : UEReflection { StructDefaults = [{ Struct = "X", Values = [{ Name = "A", Index = -1, Value = "" }] }] })",
                     R"(S : UEReflection { StructDefaults = [{ Struct = "X", Values = [{ Name = "A", Value = "", Unstable = true }] }] })"}) {
        require(!registry.load_text(bad, error) && !error.empty(), bad);
        require(registry.find_type("Child") == child, "failed reload must not replace index");
    }
}
} // namespace

int main(int argc, char** argv) try {
    exercise();
    domains();
    if (argc > 1) {
        BootstrapRegistry registry;
        std::string error;
        require(registry.load_files({{argv[1]}, {}, {}}, error), error);
        auto priority = registry.cdo_default("/Script/Engine.Pawn", "NetPriority");
        auto speed = registry.cdo_default("/Script/Engine.Character", "MaxWalkSpeed", 0, "CharMoveComp");
        auto mode = registry.struct_default("/Script/Engine.RichCurveKey", "InterpMode");
        require(priority && priority->value == "3" && speed && speed->value == "600" && mode && mode->value == "RCIM_Linear", "UE defaults");
        require(registry.find_function("/Script/Engine.Character", "ReceiveBeginPlay") &&
                registry.find_property("/Script/Engine.Pawn", "NetPriority"), "UE inherited members");
        if (registry.resolve("EnumValue", "/Script/CoreUObject.EAxis::AXIS_X") == "/Script/CoreUObject.EAxis::X") {
            auto fn = registry.find_function("/Script/Engine.Actor", "AddActorLocalOffset");
            require(fn && fn->name == "K2_AddActorLocalOffset", "UE function redirect");
            require(registry.super_of("/Script/CoreUObject.MulticastInlineDelegateProperty") ==
                    "/Script/CoreUObject.MulticastDelegateProperty", "UE redirect shadows a live superclass");
        }
        std::cout << "Verified " << registry.type_count() << " reflected types\n";
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
