#include "../src/package/asset_view.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

void parent(PackageData& pkg, ExportEntry& entry, i32 target, const std::string& key = "Parent") {
    PropertyWriteSpec prop;
    prop.name = key;
    prop.type_nodes = {{"ObjectProperty", 0}};
    prop.payload = encode_object_property_bytes(target);
    std::string error;
    std::vector<u8> bytes;
    check(add_or_replace_tagged_property(pkg, std::vector<u8>(9), prop, bytes, error), error);
    entry.raw_tail = std::move(bytes);
}

PackageData example() {
    PackageData pkg;
    pkg.summary.folder_name = "/Game/Examples/Room";
    pkg.summary.ue5_version = 1018;
    pkg.names = {"None", "Parent", "ObjectProperty"};
    pkg.imports = {{"", "Package", 0, "/Script/Engine", "", false},
                   {"", "Class", -1, "BlueprintGeneratedClass", "", false},
                   {"", "Class", -1, "Actor", "", false},
                   {"", "Actor", -1, "Default__Actor", "", false},
                   {"", "Class", -1, "MaterialInstanceConstant", "", false},
                   {"", "Package", 0, "/Game/Materials/Base", "", false},
                   {"", "Material", -6, "Base", "", false},
                   {"", "MaterialInstanceConstant", -1, "Default__MaterialInstanceConstant", "", false}};
    auto add = [&](std::string name, i32 type, i32 outer = 0) -> ExportEntry& {
        auto& e = pkg.exports.emplace_back();
        e.object_name = std::move(name);
        e.class_index = type;
        e.outer_index = outer;
        return e;
    };
    add("Room_C", -2).super_index = -3;
    auto& defaults = add("Default__Room_C", 1);
    defaults.object_flags = 0x10;
    defaults.template_index = -4;
    add("Desk", 1);
    add("OtherDesk", 1).template_index = 3;
    add("Red Light", -3, 3);
    auto& light = add("Red Light", -3, 4);
    parent(pkg, light, 5);
    auto& mi = add("Paint", -5);
    mi.template_index = -8;
    parent(pkg, mi, -7);
    parent(pkg, add("Paint2", -5), 7);
    add("RoomVariant_C", -2).super_index = 1;
    return pkg;
}

void declarations() {
    const auto pkg = example();
    Model m;
    std::string error;
    check(vsl::ext::ue_asset::detail::project_asset(pkg, {}, {}, nullptr, m, error), error);
    check(check_export_hygiene(m).ok() && export_package_to_model(pkg).structural_equals(m), "canonical projection");
    check(wire::decode(wire::encode(m, true)).structural_equals(m), "asset wire round trip");
    const auto source = text::print_model(m);
    for (std::string_view expect : {"package /Game/Examples/Room\nusing /Game/Materials/Base\nusing /Script/Engine\n\n",
            "#[{ MetaClass = BlueprintGeneratedClass }]\nRoom_C : Actor",
            "#[{ MetaClass = BlueprintGeneratedClass }]\nRoomVariant_C : Room_C",
            "Default__Room_C : Room_C", "ClassDefaultObject = Default__Room_C",
            "Template = Default__Actor", "Desk : Room_C", "OtherDesk : Desk", "`Red Light` : Actor",
            "Parent = Desk.`Red Light`", "#[{ Class = MaterialInstanceConstant }]\nPaint : Base", "Paint2 : Paint",
            "Template = Default__MaterialInstanceConstant"})
        check(source.find(expect) != source.npos, "missing " + std::string(expect) + " in\n" + source);
    for (auto extra : {"base =", "class =", "UEExport", "UEImport", "SourceBlake3", "ClassIndex", "Import:", "Export:"})
        check(source.find(extra) == source.npos, "unexpected " + std::string(extra));
    for (const auto& scope : m.scope_entries()) {
        const auto name = m.scope_name(scope);
        const bool annotated = name == "Paint" || name == "Room_C" || name == "RoomVariant_C";
        check(m.entries[scope.entry_id].mounts_cnt == unsigned(annotated), "redundant or missing metadata: " + name);
    }
    Model lowered;
    check(lower_asset_inheritance(m, lowered, error), error);
    const auto internal = text::print_model(lowered);
    for (auto value : {"Room_C : Type", "base = [/Script/Engine.Actor]", "OtherDesk : Room_C", "base = Desk",
                       "Paint2 : /Script/Engine.MaterialInstanceConstant", "base = /Game/Materials/Base.Base"})
        check(internal.find(value) != internal.npos, "missing " + std::string(value) + " in\n" + internal);
    check(text::print_model(m) == source, "lowering changed the source");
}

void parents() {
    auto pkg = example();
    pkg.imports.push_back({"", "Package", 0, "/Script/AIModule", "", false});
    pkg.imports.push_back({"", "Class", -9, "BlackboardData", "", false});
    pkg.imports.push_back({"", "Class", -1, "MaterialFunctionInstance", "", false});
    auto add = [&](const std::string& name, i32 type) -> ExportEntry& {
        auto& e = pkg.exports.emplace_back();
        e.object_name = name;
        e.class_index = type;
        return e;
    };
    add("Shared", -10);
    auto& enemy = add("Enemy", -10);
    enemy.template_index = 10;
    parent(pkg, enemy, 10);
    add("Tint", -11);
    parent(pkg, add("Highlight", -11), 12);
    pkg.names.push_back("base");
    parent(pkg, add("Box", -3), 3, "base");
    const auto model = export_package_to_model(pkg);
    const auto source = text::print_model(model);
    for (auto item : {"Enemy : Shared", "Template = Shared", "Highlight : Tint", "`base` = Desk"})
        check(source.find(item) != source.npos, "missing " + std::string(item) + " in\n" + source);
    std::string error;
    Model lowered;
    check(lower_asset_inheritance(model, lowered, error), error);
    const auto converted = text::print_model(lowered);
    check(converted.find("base = Shared") != converted.npos && converted.find("base = Tint") != converted.npos &&
          converted.find("`base` = Desk") != converted.npos,
          "prototype and original property names");
}

void shadowed_type() {
    auto pkg = example();
    for (auto name : {"Room_C", "Chair"}) {
        auto& nested = pkg.exports.emplace_back();
        nested.object_name = name;
        nested.class_index = 1;
        nested.outer_index = 3;
    }
    parent(pkg, pkg.exports.back(), 1);
    const auto model = export_package_to_model(pkg);
    const auto source = text::print_model(model);
    for (auto item : {"Room_C : ./Room_C", "Chair : ./Room_C", "Parent = ./Room_C", "Desk : Room_C"})
        check(source.find(item) != source.npos, "missing " + std::string(item) + " in\n" + source);
    std::string error;
    Model lowered;
    check(lower_asset_inheritance(model, lowered, error), error);
    const auto converted = text::print_model(lowered);
    check(converted.find("base = Default__Room_C") != converted.npos, "shadowed class default object");
}

void class_metadata() {
    auto pkg = example();
    pkg.names.insert(pkg.names.end(), {"Class", "MetaClass", "class", "metaclass"});
    for (const auto* key : {"Class", "MetaClass", "class", "metaclass"}) {
        auto& item = pkg.exports.emplace_back();
        item.object_name = std::string("With_") + key;
        item.class_index = 1;
        item.template_index = -4;
        parent(pkg, item, 3, key);
    }
    auto& copy = pkg.exports.emplace_back();
    copy.object_name = "Copy";
    copy.class_index = -5;
    copy.template_index = 3;
    const auto m = export_package_to_model(pkg);
    const auto source = text::print_model(m);
    for (auto key : {"Class", "MetaClass", "`class`", "`metaclass`"})
        check(source.find(std::string(key) + " = Desk") != source.npos, "lost user property: " + source);
    check(source.find("#[{ Class = Room_C }]\nWith_Class : Default__Actor") != source.npos &&
          source.find("#[{ Class = MaterialInstanceConstant }]\nCopy : Desk") != source.npos, source);
    Model lowered;
    std::string error;
    check(lower_asset_inheritance(wire::decode(wire::encode(m, true)), lowered, error), error);
    const auto text = text::print_model(lowered);
    check(text.find("With_Class : Room_C") != text.npos && text.find("Copy : /Script/Engine.MaterialInstanceConstant") != text.npos &&
          text.find("Class = Desk") != text.npos && text.find("`class` = Desk") != text.npos, text);
}

void bound_defaults() {
    auto profile = profile::ProfileIndex::with_bootstrap();
    std::vector<profile::ProfileDiag> diagnostics;
    std::ifstream file(VSL_UE_EXT_DIR "/profiles/built-in/bootstrap/ue_base.vsl");
    const std::string source{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    check(profile.load_model(text::parse_text(source).model, diagnostics), "UE profile");
    auto verify = [&](std::string_view body, std::string_view path, std::string_view expected) {
        auto input = text::parse_text("package /Game/Example\n" + std::string(body));
        check(!input.diags.has_errors(), "invalid shadowing example");
        std::string error;
        Model model;
        check(lower_asset_inheritance(wire::decode(wire::encode(input.model, true)), model, error), error);
        auto defs = profile;
        check(defs.load_model(model, diagnostics), "load bound class");
        const auto result = sema::analyze(model, defs);
        const auto& fields = result.materialized_fields.at("/Game/Example/" + std::string(path));
        check(fields.at("X") == expected, "wrong inherited object: " + text::print_model(model));
        return text::print_model(model);
    };
    const std::string root = R"(#[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
C : /Script/Engine.Actor {
    ClassDefaultObject = D
    X : int32
}
D : C { X = 1 }
)";
    verify(root + "Room { D : /Script/Other.T { X = 9 }, A : C {} }", "Room/A", "1");
    verify(root + "Room { D : C { X = 2 }, A : C {} }", "Room/A", "1");
    verify(root + "Room { D : C { X = 2 }, A : C {} }", "Room/D", "2");
    verify(root + R"(Room {
        D : /Script/Other.T { X = 9 }
        #[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
        Child : C { ClassDefaultObject = E }
        E : Child { }
        A : Child { }
    })", "Room/A", "1");
    const auto copy = verify(root + R"(T : C { X = 8 }
    Room { C : /Script/Other.T { X = 3 }, A : T { } })", "Room/A", "8");
    check(copy.find("A : ./C") != copy.npos, "prototype type captured a local name");
    verify(R"(Bag {
        C : Type { ClassDefaultObject = `First One`, X : int32 }
        `First One` : C { X = 4 }
    }
    `First One` : /Script/Other.T { X = 5 }
    A : Bag.C { })", "A", "4");
    verify(R"(C : Type { ClassDefaultObject = D, X : int32, D : C { X = 6 } }
    D : /Script/Other.T { X = 9 }
    A : C { })", "A", "6");
    verify(root + R"(#[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
    Child : C { ClassDefaultObject = E }
    E : Child { Template = T, T : C { X = 7 } }
    T : C { X = 8 }
    A : Child { })", "A", "7");
    verify(root + R"(T : C { X = 8 }
    A : C { Template = T })", "A", "8");
}

void inheritance() {
    auto input = text::parse_text(R"(package /Game/Stats
Unit : Type { Health : int32, Armor : int32 }
Knight : Unit { Shield : int32 }
#[{ MetaClass = /Script/Engine.BlueprintGeneratedClass }]
Elite : Knight {
    ClassDefaultObject = Default__Elite
    Rank : int32
}
Default__Elite : Elite { Health = 12, Armor = 5, Rank = 1 }
Captain : Elite { Armor = 20 }
Boss : Captain { Health = 50 }
Room {
    Leader : Boss { Rank = 2 }
    Guard : Leader { Armor = 8 }
}
)");
    check(!input.diags.has_errors(), "invalid inheritance example");
    std::string error;
    Model model;
    check(lower_asset_inheritance(wire::decode(wire::encode(input.model, true)), model, error), error);
    auto profile = profile::ProfileIndex::with_bootstrap();
    std::vector<profile::ProfileDiag> diagnostics;
    std::ifstream file(VSL_UE_EXT_DIR "/profiles/built-in/bootstrap/ue_base.vsl");
    std::string source{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    auto defs = text::parse_text(source);
    check(!defs.diags.has_errors() && profile.load_model(defs.model, diagnostics) && profile.find_overlay("UEInstance"),
          "asset profile load");
    check(profile.load_model(model, diagnostics) && profile.validate(diagnostics), "generated type profile");
    const auto& fields = profile.resolve_fields("Elite");
    check(fields.size() == 4 && fields[0].name == "Health" && fields[0].type == "int32" &&
          fields[2].name == "Shield" && fields[3].name == "Rank", "inherited fields: " + text::print_model(model));
    const auto result = sema::analyze(model, profile);
    const auto& boss = result.materialized_fields.at("/Game/Stats/Boss");
    check(boss.at("Health") == "50" && boss.at("Armor") == "20" && boss.at("Rank") == "1", "prototype overrides");
    const auto& guard = result.materialized_fields.at("/Game/Stats/Room/Guard");
    check(guard.at("Health") == "50" && guard.at("Armor") == "8" && guard.at("Rank") == "2", "nested inheritance");
    const auto opaque = text::parse_text("Item : /Script/Other.Item { Unknown : Data }\nCopy : Item {}\n");
    check(!opaque.diags.has_errors() && lower_asset_inheritance(opaque.model, model, error) &&
          text::print_model(model).find("Copy : /Script/Other.Item") != std::string::npos, "opaque field incorrectly declared a type");
    const auto before = text::print_model(model);
    for (const auto* cycle : {"A : B {}\nB : A {}", "A : B { X : int32 }\nB : A { Y : int32 }"}) {
        auto doc = text::parse_text(cycle);
        check(!doc.diags.has_errors() && !lower_asset_inheritance(doc.model, model, error) && error.starts_with("E0307") &&
              text::print_model(model) == before, "cycle was not rejected atomically: " + error);
    }
}

void rejected() {
    auto reject = [](PackageData pkg) {
        std::string error;
        Model out;
        check(!vsl::ext::ue_asset::detail::project_asset(pkg, {}, {}, nullptr, out, error) && !error.empty(),
              "invalid package accepted");
    };
    auto pkg = example();
    pkg.exports[0].super_index = 9;
    reject(pkg);
    pkg = example();
    pkg.exports[2].template_index = 4;
    reject(pkg);
    pkg = example();
    pkg.exports[2].outer_index = 5;
    reject(pkg);
    pkg = example();
    parent(pkg, pkg.exports[6], 8);
    reject(pkg);
    pkg = example();
    pkg.exports[0].class_index = -100;
    reject(pkg);
}
}

int main() {
    try {
        declarations();
        parents();
        shadowed_type();
        class_metadata();
        bound_defaults();
        inheritance();
        rejected();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
