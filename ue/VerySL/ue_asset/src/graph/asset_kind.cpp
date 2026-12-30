#include "vsl/ext/ue_asset/asset_kind.hpp"
#include "asset_families.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>

namespace vsl::ext::ue_asset {

namespace {
constexpr detail::AssetFamily families[] = {
    {AssetKind::Blueprint, "Blueprint", {"/Script/Engine.Blueprint"}},
    {AssetKind::WidgetBlueprint, "WidgetBlueprint", {"/Script/UMGEditor.WidgetBlueprint"}},
    {AssetKind::AnimBlueprint, "AnimBlueprint", {"/Script/Engine.AnimBlueprint"}},
    {AssetKind::BehaviorTree, "BehaviorTree", {"/Script/AIModule.BehaviorTree"}},
    {AssetKind::World, "World", {"/Script/Engine.World"}},
    {AssetKind::Blackboard, "Blackboard", {"/Script/AIModule.BlackboardData"}},
    {AssetKind::DataTable, "DataTable", {"/Script/Engine.DataTable"}},
    {AssetKind::StringTable, "StringTable", {"/Script/Engine.StringTable"}},
    {AssetKind::UserEnum, "UserEnum", {"/Script/Engine.UserDefinedEnum"}},
    {AssetKind::UserStruct, "UserStruct", {"/Script/CoreUObject.UserDefinedStruct", "/Script/Engine.UserDefinedStruct"}},
    {AssetKind::CurveFloat, "CurveFloat", {"/Script/Engine.CurveFloat"}},
    {AssetKind::CurveVector, "CurveVector", {"/Script/Engine.CurveVector"}},
    {AssetKind::CurveLinearColor, "CurveLinearColor", {"/Script/Engine.CurveLinearColor"}},
    {AssetKind::CurveTable, "CurveTable", {"/Script/Engine.CurveTable"}},
    {AssetKind::Material, "Material", {"/Script/Engine.Material"}},
    {AssetKind::MaterialFunction, "MaterialFunction", {"/Script/Engine.MaterialFunction"}},
    {AssetKind::MaterialInstance, "MaterialInstance", {"/Script/Engine.MaterialInstanceConstant", "/Script/Engine.MaterialInstance"}},
    {AssetKind::MaterialParameterCollection, "MaterialParameterCollection", {"/Script/Engine.MaterialParameterCollection"}},
    {AssetKind::MaterialFunctionInstance, "MaterialFunctionInstance", {"/Script/Engine.MaterialFunctionInstance"}},
    {AssetKind::Niagara, "Niagara", {"/Script/Niagara.NiagaraSystem", "/Script/Niagara.NiagaraEmitter",
                                    "/Script/Niagara.NiagaraScript"}},
    {AssetKind::LevelSequence, "LevelSequence", {"/Script/LevelSequence.LevelSequence"}},
    {AssetKind::Animation, "Animation", {"/Script/Engine.AnimationAsset", "/Script/Engine.AnimSequenceBase",
        "/Script/Engine.AnimSequence", "/Script/Engine.AnimCompositeBase", "/Script/Engine.AnimComposite",
        "/Script/Engine.AnimMontage", "/Script/Engine.PoseAsset", "/Script/Engine.BlendSpace",
        "/Script/Engine.BlendSpace1D", "/Script/Engine.AimOffsetBlendSpace", "/Script/Engine.AimOffsetBlendSpace1D"}},
    {AssetKind::Skeleton, "Skeleton", {"/Script/Engine.Skeleton"}}
};

AssetKind exact_kind(std::string_view path) {
    for (const auto& family : families)
        for (auto type : family.classes)
            if (path == type) return family.kind;
    return AssetKind::Generic;
}
}

std::span<const detail::AssetFamily> detail::asset_families() {
    return families;
}

AssetKind asset_kind(const PackageData& data, const ExportEntry& entry) {
    auto ref = entry.class_index;
    std::unordered_set<i32> visited;
    while (ref > 0) {
        const auto index = static_cast<std::size_t>(ref - 1);
        if (index >= data.exports.size() || !visited.insert(ref).second) return AssetKind::Generic;
        ref = data.exports[index].super_index;
    }

    const std::string imported = asset_object_path(data, ref);
    std::string_view path = imported;
    std::unordered_set<std::string_view> ancestors;
    while (path.starts_with('/') && path.find('.') != std::string_view::npos) {
        const auto kind = exact_kind(path);
        if (kind != AssetKind::Generic || !data.reflection) return kind;
        if (!ancestors.insert(path).second) break;
        const auto* type = data.reflection->find_type(path);
        if (!type) return exact_kind(data.reflection->resolve("Class", path));
        if (type->kind != "Class") break;
        path = type->path == path ? type->super : type->path;
    }
    return AssetKind::Generic;
}

std::string_view asset_kind_name(AssetKind kind) {
    for (const auto& family : families)
        if (family.kind == kind) return family.name;
    return "Generic";
}
}
