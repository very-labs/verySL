#include "../src/package/asset_imports.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;
using vsl::ext::ue_asset::detail::asset::Imports;

namespace {
void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

Model parse(std::string_view source) {
    auto parsed = text::parse_text(source);
    if (parsed.diags.has_errors()) throw std::runtime_error(parsed.diags.items.front().message + ": " + std::string(source));
    return std::move(parsed.model);
}

Model reread(const Model& model) {
    std::string error;
    check(validate(model, &error), error);
    auto copy = parse(text::print_model(model));
    check(model.structural_equals(copy), "text round trip");
    auto binary = wire::decode(wire::encode(copy, true));
    check(model.structural_equals(binary), "binary round trip");
    return binary;
}

Model project(bool reverse, bool extra) {
    PackageData pkg;
    pkg.summary.folder_name = "/Game/Room";
    pkg.imports = {{"", "Class", 0, "Chair", "/Game/Z/Chair", false}, {"", "Class", 0, "Table", "/Game/A/Table", false},
                   {"", "Class", 0, "Stool", "/Game/M/Stool", false}, {"", "Class", 0, "Idle", "/Game/Idle", false}};
    if (reverse) std::swap(pkg.imports[0], pkg.imports[1]);
    const auto table = reverse ? -1 : -2, chair = reverse ? -2 : -1;
    auto object = [&](std::string name, i32 type, i32 outer = 0) {
        auto& entry = pkg.exports.emplace_back();
        entry.object_name = std::move(name);
        entry.class_index = type;
        entry.outer_index = outer;
    };
    object(reverse ? "A Desk" : "Zulu", reverse ? table : chair);
    object(reverse ? "Zulu" : "A Desk", reverse ? chair : table);
    object("0_Start", table);
    object("z", chair, reverse ? 1 : 2);
    object("a", chair, reverse ? 1 : 2);
    object("alpha", table);
    object("桌子", chair);
    if (extra) object("Mid", -3);
    return reread(export_package_to_model(pkg));
}

void order() {
    const auto before = project(false, false), same = project(true, false), after = project(true, true);
    const auto text = text::print_model(before);
    check(text.starts_with("package /Game/Room\nusing /Game/A/Table\nusing /Game/Z/Chair\n\n`0_Start` : Table") &&
          text.find("`A Desk` : Table") < text.find("Zulu : Chair") && text.find("z : Chair") < text.find("a : Chair") &&
          text.find("Zulu : Chair") < text.find("alpha : Table") && text.find("alpha : Table") < text.find("`桌子` : Chair"), text);
    check(text == text::print_model(same) && diff_models(before, same).ops.empty(), "table order leaked into asset diff");
    const auto next = text::print_model(after);
    check(next.find("using /Game/A/Table\nusing /Game/M/Stool\nusing /Game/Z/Chair") != next.npos &&
          next.find("`A Desk` : Table") < next.find("Mid : Stool") && next.find("Mid : Stool") < next.find("Zulu : Chair"), next);
    auto compare = [](const Model& from, const Model& to, PatchOpKind op) {
        const auto patch = diff_models(from, to);
        check(patch.ops.size() == 2 && patch.ops[0].op == PatchOpKind::SetUsings && patch.ops[1].op == op &&
              apply_patch(from, patch).structural_equals(to), "unexpected change outside one using and one root object");
    };
    compare(before, after, PatchOpKind::InsertEntry);
    compare(after, before, PatchOpKind::DeleteEntry);
}

void names() {
    auto model = parse(R"(package /Game/Room
Root : /Script/Engine.Actor {
    Left = /Script/A.Shared
    Right = /Script/B.Shared
    Local = ./Root
    Text = "/Script/A.Shared"
    Things : Map</Script/CoreUObject.Class, [/Script/Engine.Actor]>
    Filter : Class</Script/Engine.Actor>
    Enabled = true
    Disabled = false
    Nested = [/Game/`A Folder`/Box.Box.`Red Light`, /Game/`A Folder`/Box.Box.Inner.Value]
    Scene : /Script/Engine.EdGraph {
        Actor = 1
        Other : /Script/Engine.Actor {}
    }
    WidgetTree : /Script/UMG.WidgetTree {}
    Shadowed = /Script/Engine.Texture
    Reserved = /Game/`using`.`using`
    OtherPackage = /Game/Z/West.West
    LowerCase = /Game/a/East.East
    This = /Game/Room.Root
    Absolute = /Game/Another
}
)");
    PackageData pkg;
    pkg.imports = {{"", "Package", 0, "/Script/Unused", "", false}, {"", "Class", -1, "Texture", "", false}};
    Imports imports;
    imports.include(pkg);
    const auto original = model;
    imports.shorten(model);
    auto restored = reread(model);
    const auto out = text::print_model(restored);
    Imports::qualify(restored);
    check(restored.structural_equals(original), "short names failed to recover the original references");
    check(out.starts_with("package /Game/Room\nusing /Game/`A Folder`/Box\nusing /Game/Z/West\nusing /Game/a/East\n"
                          "using /Game/`using`\nusing /Script/CoreUObject\nusing /Script/Engine\n\n"), out);
    for (auto expected : {"Root : Actor", "Left = /Script/A.Shared", "Right = /Script/B.Shared", "Local = ./Root",
                          "Text = \"/Script/A.Shared\"", "Map<Class, [Actor]>", "[Box.`Red Light`, Box.Inner.Value]",
                          "Scene : EdGraph", "Other : /Script/Engine.Actor", "WidgetTree : /Script/UMG.WidgetTree",
                          "Filter : Class<Actor>", "Enabled = true", "Disabled = false", "Shadowed = /Script/Engine.Texture",
                          "Reserved = `using`", "This = /Game/Room.Root", "Absolute = /Game/Another"})
        check(out.find(expected) != out.npos, "missing " + std::string(expected) + " in\n" + out);

    BootstrapRegistry registry;
    std::string error;
    check(registry.load_text(R"(package /test
Snapshot : /ue/bootstrap/reflection/UEReflection {
    Version = 3
    Types = [{ Path = "/Script/Engine.Actor", Kind = "Class" }, { Path = "/Script/UMG.Actor", Kind = "Class" }]
})", error), error);
    auto snapshot = parse("package /Game/Room\nA : /Script/Engine.Actor {}\nB : /Script/UMG.UserWidget {}\n");
    Imports{}.shorten(snapshot, &registry);
    const auto shown = text::print_model(snapshot);
    check(snapshot.usings.size() == 1 && shown.find("A : /Script/Engine.Actor") != shown.npos &&
          shown.find("B : UserWidget") != shown.npos, shown);
}

void shared_scopes() {
    auto share = [](Model& m) {
        const auto first = m.body_container_of(m.root_entries[0]), second = m.body_container_of(m.root_entries[1]);
        const auto a = m.container_entries(first).back(), b = m.container_entries(second).back();
        m.values[m.value_of_entry(b)].payload = m.values[m.value_of_entry(a)].payload;
    };
    auto full = parse("package /Game/C\nA { Link = /Script/Engine.Actor }\nB { Actor = 1, Link = /Script/Engine.Actor }");
    share(full);
    Imports{}.shorten(full);
    check(full.usings.empty(), "shared absolute reference shortened under a shadowing scope");
    auto short_name = parse("package /Game/C\nusing /Script/Engine\nA { Link = Actor }\nB { Actor = 1, Link = Actor }");
    share(short_name);
    ResolvedAsset result;
    std::string error;
    check(!resolve_asset(short_name, {}, result, error) && error.find("ambiguous shared") != error.npos,
          "shared reference changed a local binding: " + error);
}

void unknowns() {
    for (auto source : {"X : /Script/A.One {}\nY : /Script/B.Two {}", "X : /Script/B.One {}\nY : /Script/A.Two {}",
                        "X : /Script/A.One { Target = /Script/A.Label, Existing = Label }"}) {
        auto m = parse(std::string("package /Game/C\n") + source);
        auto original = m;
        Imports{}.shorten(m);
        check(reread(m).structural_equals(original), "cannot infer the original module from the text");
    }
    auto missing = parse("package /Game/C\nCopy : /Game/Styles.Base_C {}");
    Imports{}.shorten(missing);
    ResolvedAsset result;
    std::string error;
    check(resolve_asset(reread(missing), {}, result, error) && result.diagnostics.size() == 1 &&
          result.diagnostics.front().ends_with("/Game/Styles.Base_C"), "lost non-primary object path: " + error);
    auto base = parse("package /Game/Base\nusing /Script/PluginA\nBase : /Script/Engine.Actor { Link = Widget }");
    auto child = parse("package /Game/Child\nWidget : /Script/Engine.Actor {}\nCopy : /Game/Base.Base {}");
    const Model* docs[]{&base};
    check(resolve_asset(child, docs, result, error) && text::print_model(result.model).find("Link = /Script/PluginA.Widget") != std::string::npos,
          "child captured an imported reference: " + error);
    base = parse("package /Game/Base\nusing /Script/A\nusing /Script/B\nBase : /Script/Engine.Actor { Link = Widget }");
    check(!resolve_asset(child, docs, result, error) && error.find("full path") != error.npos, "unknown import guessed");
    base = parse("package /Game/Base\nOther : /Script/Engine.Actor {}");
    auto styles = parse("package /Game/Styles\nBase_C : /Script/Engine.Actor { N = 5 }");
    const Model* both[]{&base, &styles};
    child = parse("package /Game/C\nusing /Game/Base\nusing /Game/Styles\nCopy : Base_C {}");
    check(resolve_asset(child, both, result, error) && result.inherited_from.at("/Game/C.Copy.N") == "/Game/Styles.Base_C.N",
          "inferred names displaced real declarations: " + error);
}

void labels() {
    auto source = parse(R"(package /Game/Data
Table : /Script/Engine.DataTable {
    RowStruct = /Game/Row.Row
    Rows { First : /Game/Row.Row { Effect = Close } }
}
Schema : /Script/CoreUObject.UserDefinedStruct { Mode : /Game/Choice.Choice = Open }
)");
    auto shown = source;
    Imports{}.shorten(shown);
    auto restored = reread(shown);
    const auto text = text::print_model(restored);
    for (auto expected : {"Table : DataTable", "First : Row", "Effect = Close", "Mode : Choice = Open"})
        check(text.find(expected) != text.npos, text);
    Imports::qualify(restored);
    check(restored.structural_equals(source), "enum labels became object references");
}

void class_metadata() {
    const auto full = parse(R"(package /Game/Child
#[{ Class = /Script/Engine.MaterialInstanceConstant }]
Paint : /Game/Base.Base { Class = 3 }
#[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
Child_C : /Script/Engine.Actor {}
Room {
    MaterialInstanceConstant : /Script/Engine.Actor {}
    #[{ Class = /Script/Engine.MaterialInstanceConstant }]
    Paint : /Game/Base.Base {}
}
)");
    auto projected = full;
    Imports{}.shorten(projected);
    const auto shown = text::print_model(projected);
    for (auto expected : {"using /Game/Base\nusing /Script/Engine", "#[{ Class = MaterialInstanceConstant }]\nPaint : Base",
                          "#[{ MetaClass = BlueprintGeneratedClass }]\nChild_C : Actor",
                          "#[{ Class = /Script/Engine.MaterialInstanceConstant }]\n    Paint : Base"})
        check(shown.find(expected) != shown.npos, shown);
    auto qualified = reread(projected);
    Imports::qualify(qualified);
    check(qualified.structural_equals(full), "lost class path in metadata");
    const auto shared = parse(R"(#[!Source]
package /Game/Child
using /Game/Base
using /Script/Engine
#[!MI] Paint : Base { Class = 3 }
#[!MI] Other : Base {}
!Source = [Display{ Title = "Child" }, UEAssetSource{ SourceBlake3 = "original" }]
!MI = [{ Class = MaterialInstanceConstant }]
)");
    Model lowered;
    std::string error;
    check(lower_asset_inheritance(reread(shared), lowered, error), error);
    const auto text = text::print_model(lowered);
    for (auto expected : {"Paint : /Script/Engine.MaterialInstanceConstant", "Other : /Script/Engine.MaterialInstanceConstant",
                          "base = /Game/Base.Base", "Class = 3"})
        check(text.find(expected) != text.npos, text);
    ResolvedAsset result;
    check(resolve_asset(shared, {}, result, error), error);
    const auto preview = text::print_model(reread(result.model));
    check(preview.find("Display{ Title = \"Child\" }") != preview.npos && preview.find("SourceBlake3") == preview.npos &&
          preview.find("#[{ Class = MaterialInstanceConstant }]\nOther : Base") != preview.npos &&
          shared.metadata_decls.size() == 2, "lost shared metadata or leaked the write binding: " + preview);
}

void inheritance() {
    auto compact = [](std::string_view source) {
        auto m = parse(source);
        Imports{}.shorten(m);
        return reread(m);
    };
    auto base = compact(R"(package /Game/Styles/Base
#[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
Base_C : /Script/Engine.Actor { ClassDefaultObject = Defaults }
Defaults : Base_C { Color = "green", Texture = /Game/Icons/Tile.Tile.Icon, FromParent = /Game/A/Brush.Brush }
)");
    auto child = compact(R"(package /Game/Child
Tile : /Script/Engine.Actor {}
Copy : /Game/Styles/Base.Base_C { Local = /Game/B/Brush.Brush }
)");
    std::string error;
    ResolvedAsset result;
    check(resolve_asset(child, {}, result, error) && result.diagnostics.size() == 1 &&
          result.diagnostics[0].ends_with("/Game/Styles/Base.Base_C"), "lost missing parent: " + error);
    const auto original = text::print_model(child);
    const Model* docs[]{&base};
    auto resolve = [&] {
        check(resolve_asset(child, docs, result, error), error);
        return text::print_model(reread(result.model));
    };
    const auto out = resolve();
    check(original == text::print_model(child) && result.diagnostics.empty() &&
          result.inherited_from.at("/Game/Child.Copy.Color") == "/Game/Styles/Base.Defaults.Color", out);
    for (auto expected : {"Copy : Base_C", "Color = \"green\"", "Texture = /Game/Icons/Tile.Tile.Icon",
                          "Local = /Game/B/Brush.Brush", "FromParent = /Game/A/Brush.Brush"})
        check(out.find(expected) != out.npos, out);
    std::reverse(child.usings.begin(), child.usings.end());
    check(out == resolve(), "using order changed inheritance");

    auto a = parse("package /Game/A\nShared : /Script/Engine.Actor { Value = 1 }");
    auto b = parse("package /Game/B\nShared : /Script/Engine.Actor { Value = 2 }");
    auto input = parse("package /Game/C\nusing /Game/B\nusing /Game/A\nCopy : Shared {}");
    std::vector<const Model*> both{&a, &b};
    for (int i = 0; i < 2; ++i) {
        check(!resolve_asset(input, both, result, error) && error.find("ambiguous") != error.npos &&
              text::print_model(result.model) == out, "silently used the first import");
        std::reverse(input.usings.begin(), input.usings.end());
        std::reverse(both.begin(), both.end());
    }
    input = parse("package /Game/C\nusing /Game/B\nusing /Game/A\nCopy : /Game/B.Shared {}");
    check(resolve_asset(input, both, result, error) && result.inherited_from.at("/Game/C.Copy.Value") == "/Game/B.Shared.Value",
          "explicit qualification lost: " + error);
}
}

int main() {
    try {
        order();
        names();
        shared_scopes();
        unknowns();
        labels();
        class_metadata();
        inheritance();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
