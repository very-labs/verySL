#include "../src/package/asset_view.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <exception>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;
using vsl::ext::ue_asset::detail::asset::member;
using vsl::ext::ue_asset::detail::asset::string_at;

namespace {
void check(bool ok, const std::string& what) {
    if (!ok) throw std::runtime_error(what);
}

Model parse(std::string_view input) {
    auto doc = text::parse_text(input);
    if (doc.diags.has_errors()) throw std::runtime_error(doc.diags.items.front().message);
    return wire::decode(wire::encode(doc.model, true));
}

ResolvedAsset resolve(const Model& m, const std::vector<const Model*>& docs = {}) {
    const auto before = text::print_model(m);
    ResolvedAsset result;
    std::string error;
    check(resolve_asset(m, docs, result, error), error);
    check(text::print_model(m) == before, "changed editable source");
    const auto text = text::print_model(result.model);
    check(parse(text).structural_equals(result.model), "resolved round trip: " + text);
    return result;
}

std::span<const u32> items(const Model& m, u32 entry) {
    return m.container_entries(m.body_container_of(entry));
}

std::string ref(const Model& m, u32 id) {
    auto v = m.value_of_entry(id);
    check(v && m.values[v].kind == ValueKind::Ref, "expected a reference");
    return m.format_ref(static_cast<u32>(m.values[v].payload));
}

void defaults() {
    const auto base = parse(R"(package /Game/Styles/Base
#[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
Base_C : /Script/Engine.Actor { ClassDefaultObject = RealDefaults }
RealDefaults : Base_C { Font = { Face = `Font Asset`, Size = 8.25 }, Color = "Gray", Active = true }
`Font Asset` : /Script/Engine.Font {}
)");
    const auto child = parse(R"(package /Game/Styles/Child
#[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
Child_C : /Game/Styles/Base.Base_C { ClassDefaultObject = Custom }
Custom : Child_C { Color = "Red" }
)");
    const auto m = parse(R"(#[UEAssetSource{ SourceBlake3 = "source" }]
package /Game/UI
`Font Asset` : /Script/Engine.Font {}
Room {
    Custom : /Script/Other.Other { Color = "Wrong" }
    A : /Game/Styles/Child.Child_C { Active = false }
    B : A { Color = "Blue" }
}
)");
    const auto missing = resolve(child);
    check(!missing.diagnostics.empty() && !member(missing.model, member(missing.model, 0, "Custom"), "Font"), "missing base");
    const auto partial = resolve(m, {&child});
    check(partial.diagnostics.size() == 1 && partial.diagnostics.front().ends_with("/Game/Styles/Base.Base_C"),
          "missing grandparent was not reported exactly once");
    const auto metadata = resolve(parse(R"(#[Display{ Title = "Example" }]
#[UEAssetSource{ SourceBlake3 = "source" }]
package /Game/Label
A : /Game/Absent.C {}
B : /Game/Absent.C {}
)"));
    check(metadata.model.package_mounts_cnt == 1 && metadata.diagnostics.size() == 1 &&
          text::print_model(metadata.model).find("Display") != std::string::npos, "lost package metadata or repeated warning");
    const auto r = resolve(m, {&child, &base});
    const auto& out = r.model;
    const auto room = member(out, 0, "Room"), a = member(out, room, "A"), b = member(out, room, "B");
    check(!out.package_mounts_cnt && r.diagnostics.empty() && string_at(out, a, "Color") == "Red" &&
          string_at(out, b, "Color") == "Blue" && ref(out, member(out, b, "Active")) == "false", "cross package overrides");
    check(ref(out, member(out, member(out, b, "Font"), "Face")) == "/Game/Styles/Base.`Font Asset`", "captured external reference");
    check(r.inherited_from.at("/Game/UI.Room.B.Font") == "/Game/Styles/Base.RealDefaults.Font" &&
          r.inherited_from.at("/Game/UI.Room.A.Color") == "/Game/Styles/Child.Custom.Color" &&
          !r.inherited_from.contains("/Game/UI.Room.B.Color"), "wrong winning source");
    const auto templated = parse(R"(package /Game/Variant
#[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
C : /Game/Styles/Base.Base_C { ClassDefaultObject = Defaults }
Defaults : C { Template = /Game/Styles/Child.Custom }
Object : C { }
)");
    const auto t = resolve(templated, {&base, &child});
    check(string_at(t.model, member(t.model, 0, "Object"), "Color") == "Red" &&
          !member(t.model, member(t.model, 0, "Object"), "Template"), "template precedence");
    const auto definitions = parse(R"(package /Game/Blueprint
BP : /Script/Engine.Blueprint {
    NewVariables { Style : /Game/Styles/Base.Base_C { FriendlyName = "Style" } }
    Run : /Script/CoreUObject.Function { Arg : /Game/Styles/Base.Base_C { Role = .Parameter } }
}
)");
    const auto declarations = resolve(definitions, {&base});
    check(declarations.model.structural_equals(definitions) && declarations.inherited_from.empty() &&
          resolve(definitions).diagnostics.empty(), "instantiated a function parameter or a blueprint variable description");
}

void prototypes() {
    auto m = parse(R"(package /Game/Test
Thing : /Script/Example.Item {}
P : /Script/Example.Item { Target = Thing, List = [1, 2], Value = 42, Child : /Script/Other.T { X = 5 } }
Room { Thing : /Script/Example.Item {}, Copy : P { List = [3] } }
#[Display{ Class = "Highlight" }, { Class = /Script/Example.Variant }]
Variant : P { Class = Thing, MetaClass = "Label" }
Other : Variant {}
Slot : /Script/UMG.CanvasPanelSlot { Parent = P }
Func : /Script/CoreUObject.Function { SuperStruct = P }
)");
    auto r = resolve(m);
    const auto& out = r.model;
    auto id = member(out, member(out, 0, "Room"), "Copy");
    check(ref(out, member(out, id, "Target")) == "./Thing" && items(out, member(out, id, "List")).size() == 1 &&
          !member(out, id, "Child") && !member(out, member(out, 0, "Slot"), "Value") &&
          !member(out, member(out, 0, "Func"), "Value"), "copied ownership, overrides or references as parents");
    const auto other = member(out, 0, "Other");
    check(!out.entries[other].mounts_cnt && ref(out, member(out, other, "Class")) == "./Thing" &&
          string_at(out, other, "MetaClass") == "Label" && r.inherited_from.at("/Game/Test.Other.Class") == "/Game/Test.Variant.Class",
          "object metadata displaced ordinary properties or was inherited as a value: " + text::print_model(out));
}

void blackboards() {
    const auto parent = parse(R"(package /Game/Shared
Shared : /Script/AIModule.BlackboardData {
    Keys = [{EntryName = "Target", KeyType = Shared.Focus}, {EntryName = "Speed", KeyType = Shared.Speed}]
    Focus : /Script/AIModule.BlackboardKeyType_Object {}
    Speed : /Script/AIModule.BlackboardKeyType_Float {}
}
)");
    const auto m = parse(R"(package /Game/Enemy
using /Game/Shared
using /Script/AIModule
#[{ Class = BlackboardData }]
Enemy : Shared {
    Keys = [{EntryName = "SPEED", KeyType = Enemy.Run}, {EntryName = "Path"}]
    Run : /Script/AIModule.BlackboardKeyType_Float {}
}
)");
    auto r = resolve(m, {&parent});
    const auto& out = r.model;
    auto keys = items(out, member(out, member(out, 0, "Enemy"), "Keys"));
    check(keys.size() == 3 && ref(out, member(out, keys[0], "KeyType")) == "Shared.Focus" &&
          string_at(out, keys[1], "EntryName") == "SPEED" && string_at(out, keys[2], "EntryName") == "Path" &&
          r.diagnostics.empty(), "keys did not merge by name and type: " + text::print_model(out));
    auto mismatch = parse(R"(package /Game/Bad
#[{ Class = /Script/AIModule.BlackboardData }]
Bad : /Game/Shared.Shared { Keys = [{EntryName = "Speed", KeyType = Bad.Text}],
    Text : /Script/AIModule.BlackboardKeyType_String {} }
)");
    const auto bad = resolve(mismatch, {&parent});
    check(!bad.diagnostics.empty() && bad.model.structural_equals(mismatch), "incompatible key types merged");
}

void materials() {
    const auto m = parse(R"(package /Game/Materials
Paint : /Script/Engine.MaterialInstanceConstant {
    Gloss : float = 0.5
    ScalarParameterValues = [
        {ParameterInfo = {Name = "Mask", Association = "LayerParameter", Index = 0}, ParameterValue = 0.2, ExpressionGUID = "a"}
        {ParameterInfo = {Name = "Mask", Association = "LayerParameter", Index = 1}, ParameterValue = 0.3, ExpressionGUID = "b"}
    ]
}
Blue : Paint {
    ScalarParameterValues = [
        {ParameterInfo = {Name = "Mask", Association = "LayerParameter", Index = 0}, ParameterValue = 0.7, ExpressionGUID = "c"}
        {ParameterInfo = {Name = "Mask", Association = "BlendParameter", Index = 0}, ParameterValue = 0.8, ExpressionGUID = "d"}
    ]
}
Copy : Blue { Gloss : float = 0.9 }
)");
    const auto r = resolve(m);
    const auto& out = r.model;
    for (auto name : {"Blue", "Copy"}) {
        auto obj = member(out, 0, name);
        auto rows = items(out, member(out, obj, "ScalarParameterValues"));
        check(member(out, obj, "Gloss") && rows.size() == 3 && string_at(out, rows[0], "ExpressionGUID") == "c" &&
              string_at(out, rows[1], "ExpressionGUID") == "b" && string_at(out, rows[2], "ExpressionGUID") == "d",
               "material layer identity: " + text::print_model(out));
    }
    const auto mixed = parse(R"(package /Game/Mixed
P : /Script/Engine.MaterialInstanceConstant {
    `Other Value` : float = 0.75
    ScalarParameterValues = [
        {ParameterInfo = {Name = "Gloss", Association = "GlobalParameter", Index = -1}, ParameterValue = 0.2}
        {ParameterInfo = {Name = "Gloss", Association = "LayerParameter", Index = 0}, ParameterValue = 0.3, ExpressionGUID = "a"}
    ]
}
Q : P {
    gloss : float = 0.5
    ScalarParameterValues = [
        {ParameterInfo = {Name = "Other Value", Association = "GlobalParameter", Index = -1}, ParameterValue = 0.6, ExpressionGUID = "b"}
    ]
}
R : Q {}
)");
    const auto merged = resolve(mixed);
    const auto& model = merged.model;
    for (auto name : {"Q", "R"}) {
        const auto obj = member(model, 0, name);
        const auto rows = items(model, member(model, obj, "ScalarParameterValues"));
        check(merged.diagnostics.empty() && member(model, obj, "gloss") && !member(model, obj, "`Other Value`") && rows.size() == 2 &&
              string_at(model, rows[0], "ExpressionGUID") == "b" && string_at(model, rows[1], "ExpressionGUID") == "a",
              "global shorthand and saved rows must share a key: " + text::print_model(model));
    }
    check(merged.inherited_from.at("/Game/Mixed.R.gloss") == "/Game/Mixed.Q.gloss" &&
          merged.inherited_from.at("/Game/Mixed.R.ScalarParameterValues.#1") == "/Game/Mixed.P.ScalarParameterValues.#1",
          "merged material sources");
    const auto clash = parse(R"(Parent : /Script/Engine.MaterialInstanceConstant { Scale : float = 0.5 }
Child : Parent { Scale : /Script/CoreUObject.LinearColor = { R = 0.25 } })");
    const auto conflict = resolve(clash);
    check(!conflict.diagnostics.empty() && conflict.model.structural_equals(clash), "different parameter kinds collided silently");
}

void material_defaults() {
    const auto base = parse(R"(package /Game/M
M : /Script/Engine.Material {
    EditorOnlyData = M.Data
    Data : /Script/Engine.MaterialEditorOnlyData { ExpressionCollection = { Expressions = [M.S, M.V, M.Bad] } }
    S : /Script/Engine.MaterialExpressionScalarParameter { ParameterName = "Edge Size", DefaultValue = 0.75, Material = M }
    V : /Script/Engine.MaterialExpressionVectorParameter { ParameterName = "Tint", DefaultValue = { R = 0.5, G = 0.0, B = 0.0, A = 1.0 } }
    Bad : /Script/Engine.MaterialExpressionScalarParameter { ParameterName = "Wrong", DefaultValue = 0.3, Material = M.Data }
    Unused : /Script/Engine.MaterialExpressionScalarParameter { ParameterName = "Unused", DefaultValue = 0.1 }
}
F : /Script/Engine.MaterialFunction {
    FunctionExpressions = [F.S]
    S : /Script/Engine.MaterialExpressionScalarParameter { ParameterName = "Amount", DefaultValue = 0.5, Function = F }
}
)");
    const auto child = parse(R"(package /Game/Instance
using /Game/M
using /Script/Engine
#[{ Class = MaterialInstanceConstant }]
A : M {}
B : A { `Edge Size` : float = 0.125 }
#[{ Class = MaterialFunctionInstance }]
C : /Game/M.F {}
)");
    const auto missing = resolve(child);
    check(missing.diagnostics.size() == 2 && !member(missing.model, member(missing.model, 0, "A"), "Tint"),
          "missing material parents must not change the instance class or fabricate defaults");
    const auto r = resolve(child, {&base});
    auto text = text::print_model(r.model);
    check(r.diagnostics.empty() && text.find("`Edge Size` : float = 0.75") != text.npos &&
          text.find("`Edge Size` : float = 0.125") != text.npos && text.find("Tint : LinearColor") != text.npos &&
          text.find("Amount : float = 0.5") != text.npos && text.find("Wrong") == text.npos && text.find("Unused") == text.npos,
          "material expression membership or saved defaults: " + text);
    check(r.inherited_from.at("/Game/Instance.A.`Edge Size`") == "/Game/M.M.S.DefaultValue" &&
          !r.inherited_from.contains("/Game/Instance.B.`Edge Size`") &&
          r.inherited_from.at("/Game/Instance.C.Amount") == "/Game/M.F.S.DefaultValue", "expression source");
    const auto qualified = parse(R"(package /Game/Instance
#[{ Class = /Script/Engine.MaterialInstanceConstant }]
A : /Game/M.M {}
B : A { `Edge Size` : float = 0.125 }
#[{ Class = /Script/Engine.MaterialFunctionInstance }]
C : /Game/M.F {}
)");
    check(resolve(qualified, {&base}).inherited_from == r.inherited_from &&
          text.find("#[{ Class = MaterialInstanceConstant }]\nA : M") != text.npos &&
          text.find("class =") == text.npos, "class metadata changed material sources: " + text);
}

void rejected() {
    const auto m = parse("package /Game/A\n#[{ Class = /Script/Example.T }] A : /Game/B.B {}\n");
    const auto other = parse("package /Game/B\n#[{ Class = /Script/Example.T }] B : /Game/A.A {}\n");
    ResolvedAsset r;
    r.model = m;
    r.diagnostics.emplace_back("sentinel");
    for (auto docs : std::vector<std::vector<const Model*>>{{&other}, {&m}, {nullptr}, {&other, &other}}) {
        std::string error;
        check(!resolve_asset(m, docs, r, error) && !error.empty() && r.model.structural_equals(m) &&
              r.diagnostics.front() == "sentinel", "invalid dependency was not rejected atomically");
    }
    for (auto doc : {"C : Type { ClassDefaultObject = D }\nRoom { D : C {}, A : C {} }",
                     "C : Type { ClassDefaultObject = D }\nD : /Script/Other.T {}",
                     "#[{ Class = 1 }] D : P {}", "#[{ MetaClass = false }] C : P {}",
                     "#[{ Class = C, MetaClass = T }] D : P {}", "#[{ Class = C }, { Class = T }] D : P {}",
                     "D : P { class = /Script/Example.T }", "C : P { metaclass = /Script/Engine.BlueprintGeneratedClass }",
                     "#[{ Class = C }] D : P { class = C }", "#[{ MetaClass = T }] D : P { class = C }",
                     "C : Type {}\n#[{ Class = /Script/Example.T }] D : C {}",
                     "#[{ Class = T }] A : B {}\n#[{ Class = T }] B : A {}",
                     "C : Type {}\nD : C { class = /Script/Example.T }"}) {
        std::string error;
        check(!resolve_asset(parse(doc), {}, r, error) && !error.empty() && r.model.structural_equals(m),
              "accepted a missing or incompatible object: " + std::string(doc));
    }
    auto duplicate = parse("C : Type { ClassDefaultObject = D }\nD : C {}\nOther : C {}");
    duplicate.entries[duplicate.root_entries[2]].head = duplicate.entries[duplicate.root_entries[1]].head;
    std::string error;
    check(!resolve_asset(duplicate, {}, r, error) && r.model.structural_equals(m), "accepted duplicate default objects");
}
}

int main() try {
    defaults();
    prototypes();
    blackboards();
    materials();
    material_defaults();
    rejected();
} catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 1;
}
