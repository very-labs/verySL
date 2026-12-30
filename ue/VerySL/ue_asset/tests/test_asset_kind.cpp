#include "vsl/ext/ue_asset/asset_kind.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

using namespace vsl::ext::ue_asset;

namespace {
void expect(const PackageData& data, i32 index, AssetKind expected) {
    ExportEntry entry;
    entry.object_name = "WidgetBlueprint";
    entry.class_index = index;
    const auto actual = asset_kind(data, entry);
    if (actual != expected)
        throw std::runtime_error("expected " + std::string(asset_kind_name(expected)) + ", got " +
                                 std::string(asset_kind_name(actual)) + " at " + std::to_string(index));
}

void native_classes() {
    PackageData data;
    data.imports = {{"", "Package", 0, "/Script/Engine", "", false},
                    {"", "Class", -1, "Blueprint", "", false},
                    {"", "Class", -1, "AnimBlueprint", "", false},
                    {"", "Class", -1, "MaterialInstanceConstant", "", false},
                    {"", "Class", -1, "BlendSpace1D", "", false},
                    {"", "Class", 0, "NiagaraEmitter", "/Script/Niagara", false},
                    {"", "Class", 0, "Blueprint", "/Script/Example", false},
                    {"", "Class", 0, "WidgetBlueprint", "", false},
                    {"", "Class", -1, "ExampleBlueprint", "", false},
                    {"", "Class", -10, "Blueprint", "", false}};
    expect(data, -2, AssetKind::Blueprint);
    expect(data, -3, AssetKind::AnimBlueprint);
    expect(data, -4, AssetKind::MaterialInstance);
    expect(data, -5, AssetKind::Animation);
    expect(data, -6, AssetKind::Niagara);
    expect(data, -7, AssetKind::Generic);
    expect(data, -8, AssetKind::Generic);
    expect(data, -9, AssetKind::Generic);
    expect(data, -10, AssetKind::Generic);
    expect(data, 0, AssetKind::Generic);
    expect(data, std::numeric_limits<i32>::min(), AssetKind::Generic);
    expect(data, std::numeric_limits<i32>::max(), AssetKind::Generic);
    data.exports.resize(1);
    data.exports[0].super_index = -3;
    expect(data, 1, AssetKind::AnimBlueprint);
    if (asset_kind_name(AssetKind::MaterialInstance) != "MaterialInstance" ||
        asset_kind_name(AssetKind::Generic) != "Generic") throw std::runtime_error("asset kind name");
}

void inheritance() {
    PackageData data;
    data.imports = {{"", "Class", 0, "Panel", "/Script/Example", false},
                    {"", "Class", 0, "BlueprintGeneratedClass", "/Script/Engine", false},
                    {"", "Class", 0, "Scores", "/Script/Example", false},
                    {"", "Class", 0, "Legacy", "/Script/Example", false},
                    {"", "Class", 0, "WidgetBlueprint", "/Script/Example", false},
                    {"", "Class", 0, "Short", "/Script/Example", false}};
    data.exports.resize(2);
    data.exports[0].class_index = -2;
    data.exports[0].super_index = 2;
    data.exports[1].class_index = -2;
    data.exports[1].super_index = -1;
    expect(data, 1, AssetKind::Generic);
    auto registry = std::make_shared<BootstrapRegistry>();
    std::string error;
    if (!registry->load_text(R"(package /test
Snapshot : /ue/bootstrap/reflection/UEReflection {
 Version = 3
 Redirects = [{ Kind = "Class", Old = "/Script/Example.Legacy", New = "/Script/Engine.CurveVector" }]
 Types = [{ Path = "/Script/Example.Panel", Kind = "Class", Super = "/Script/Example.View" }
          { Path = "/Script/Example.View", Kind = "Class", Super = "/Script/UMGEditor.WidgetBlueprint" }
          { Path = "/Script/UMGEditor.WidgetBlueprint", Kind = "Class", Super = "/Script/Engine.Blueprint" }
          { Path = "/Script/Example.Scores", Kind = "Class", Super = "/Script/Engine.DataTable" }
          { Path = "/Script/Example.Short", Kind = "Class", Super = "WidgetBlueprint" }]
})", error)) throw std::runtime_error(error);
    data.reflection = registry;
    expect(data, -1, AssetKind::WidgetBlueprint);
    expect(data, 1, AssetKind::WidgetBlueprint);
    expect(data, -2, AssetKind::Generic);
    expect(data, -3, AssetKind::DataTable);
    expect(data, -4, AssetKind::CurveVector);
    expect(data, -5, AssetKind::Generic);
    expect(data, -6, AssetKind::Generic);
    data.exports[1].super_index = 1;
    expect(data, 1, AssetKind::Generic);
    data.exports[1].super_index = 3;
    expect(data, 1, AssetKind::Generic);
}
}

int main() {
    try {
        native_classes();
        inheritance();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
