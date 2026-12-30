#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <array>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace vsl::ext::ue_asset {

// References are signed FPackageIndex values: positive exports, negative imports, zero null.
struct WidgetNode {
    i32 widget = 0, parent = 0, slot = 0;
    std::vector<i32> slots;
    bool operator==(const WidgetNode&) const = default;
};

struct MaterialLink {
    i32 source = 0, output = 0, destination = 0;
    std::string input;
    i32 array_index = 0;
    std::array<i32, 5> mask{};
    bool operator==(const MaterialLink&) const = default;
};

struct MaterialParameter {
    i32 owner = 0;
    std::string field;
    i32 element = -1;
    std::string name, association;
    i32 index = -1;
    std::string expression_guid;
    i32 texture = 0;
    bool operator==(const MaterialParameter&) const = default;
};

using DomainValue = std::variant<bool, i32, float, std::array<float, 4>>;
struct DomainField {
    i32 owner = 0;
    std::string field;
    i32 element = -1;
    DomainValue value;
    bool operator==(const DomainField&) const = default;
};

struct DomainView {
    enum class Kind { WidgetBlueprint, Material, MaterialInstance } kind{};
    i32 asset = 0;
    std::string source_digest;
    i32 widget_tree = 0, root_widget = 0;
    std::vector<WidgetNode> widgets;
    i32 editor_data = 0, parent_material = 0;
    std::vector<i32> expressions;
    std::vector<MaterialLink> links;
    std::vector<MaterialParameter> parameters;
    std::vector<DomainField> editable;
    std::vector<DomainField> read_only;
    bool operator==(const DomainView&) const = default;
};

bool read_domain_view(const PackageData& package, i32 asset, DomainView& view, std::string& error);
bool read_domain_view(std::span<const u8> source, i32 asset, DomainView& view, std::string& error);

// Only patches a listed serialized field; generated classes and shader caches require editor rebuild.
bool rewrite_domain_value(std::span<const u8> source, const DomainView& baseline,
                          const DomainField& expected, const DomainValue& replacement,
                          std::vector<u8>& output, std::string& error);

}
