#pragma once

#include <string_view>

namespace vsl::ext::ue_asset {
struct PackageData;
struct ExportEntry;

enum class AssetKind {
    Generic, Blueprint, WidgetBlueprint, AnimBlueprint, BehaviorTree, World, Blackboard,
    DataTable, StringTable, UserEnum, UserStruct, CurveFloat, CurveVector, CurveLinearColor,
    CurveTable, Material, MaterialFunction, MaterialInstance, MaterialParameterCollection,
    MaterialFunctionInstance, Niagara, LevelSequence, Animation, Skeleton
};

AssetKind asset_kind(const PackageData& data, const ExportEntry& entry);
std::string_view asset_kind_name(AssetKind kind);
}
