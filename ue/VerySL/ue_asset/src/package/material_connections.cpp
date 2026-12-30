#include "material_input.hpp"
#include "field_codec.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {
namespace {

using Block = TaggedPropertyBlock;
using Bytes = std::span<const u8>;
constexpr std::string_view expression_class = "/Script/Engine.MaterialExpression";
constexpr std::string_view attributes_class = "/Script/Engine.MaterialExpressionGetMaterialAttributes";

bool properties(const PackageData& pkg, const ExportEntry& exp, Block& block) {
    Bytes tail;
    std::string error;
    return read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) && skip_object_guid(tail) && tail.empty();
}

bool acyclic(const PackageData& pkg, const ExportEntry& owner, i32 start) {
    const auto cls = reflected_class_path(pkg, owner.class_index);
    if (!pkg.reflection->is_a(cls, expression_class))
        return cls == "/Script/Engine.Material" || cls == "/Script/Engine.MaterialEditorOnlyData" ||
               cls == "/Script/Engine.MaterialFunctionEditorOnlyData" || pkg.reflection->is_a(cls, "/Script/Engine.MaterialFunction");
    std::vector<u8> state(pkg.exports.size());
    std::vector<i32> stack{start};
    while (!stack.empty()) {
        const i32 index = stack.back();
        stack.pop_back();
        if (index < 0) { state[-(index + 1)] = 2; continue; }
        const auto& exp = pkg.exports[index - 1];
        auto& mark = state[index - 1];
        if (&exp == &owner || exp.outer_index != owner.outer_index || mark == 1) return false;
        if (mark == 2) continue;
        mark = 1;
        stack.push_back(-index);
        Block block;
        if (!properties(pkg, exp, block)) return false;
        auto reference = [&](i32 target) -> std::string {
            if (target > 0) {
                if (size_t(target) > pkg.exports.size()) return {};
                const auto& next = pkg.exports[target - 1];
                if (pkg.reflection->is_a(reflected_class_path(pkg, next.class_index), expression_class)) stack.push_back(target);
            }
            return "null";
        };
        for (const auto& p : block.props) {
            if ((p.name == "Function" || p.name == "Material" || p.name == "SubgraphExpression") && p.type_display == "ObjectProperty") continue;
            const auto& type = p.type_nodes.front().name;
            if (!p.is_object_reference() && type != "StructProperty" && type != "ArrayProperty" &&
                type != "MapProperty" && type != "SetProperty" && type != "OptionalProperty") continue;
            std::string text;
            if (p.opaque_value || p.has_opaque_children || !project_references(pkg, p, reference, text)) return false;
        }
    }
    return true;
}

const TaggedProperty* unique(const Block& block, std::string_view name, std::string_view type, u8 flags = 0) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : block.props) if (p.name == name) {
        if (result || p.array_index || p.flags != flags || p.is_legacy_tag || p.opaque_value || p.has_opaque_children ||
            p.type_display != type || !p.prop_guid.empty()) return nullptr;
        result = &p;
    }
    return result;
}

i32 number(Bytes bytes, size_t offset = 0) {
    i32 result;
    std::memcpy(&result, bytes.data() + offset, 4);
    return result;
}

i32 object(const Block& block, std::string_view key) {
    const auto* p = unique(block, key, "ObjectProperty");
    return p && p->raw_value.size() == 4 ? number(p->raw_value) : 0;
}

std::string_view plain_name(const PackageData& pkg, const TaggedProperty* name) {
    if (!name || name->raw_value.size() != 8 || number(name->raw_value, 4)) return {};
    const auto idx = number(name->raw_value);
    if (idx < 0 || size_t(idx) >= pkg.names.size()) return {};
    return pkg.names[idx];
}

bool output_matches(const PackageData& pkg, const Block& block, const BootstrapMaterialAttribute* attribute) {
    const auto display = plain_name(pkg, unique(block, "OutputName", "NameProperty"));
    if (block.props.size() != 6 || display.empty()) return false;
    if (!attribute) {
        if (display != "MaterialAttributes") return false;
    } else if (display != attribute->display_name && display != attribute->name) {
        std::string spaced;
        for (char c : attribute->name) {
            if (!spaced.empty() && spaced.back() >= 'a' && spaced.back() <= 'z' && c >= 'A' && c <= 'Z') spaced += ' ';
            spaced += c;
        }
        if (display != spaced) return false;
    }
    constexpr std::array<std::string_view, 5> channels{"Mask", "MaskR", "MaskG", "MaskB", "MaskA"};
    for (auto key : channels) {
        const auto* p = unique(block, key, "IntProperty");
        if (!p || p->raw_value.size() != 4 || number(p->raw_value)) return false;
    }
    return true;
}

bool graph_member(const PackageData& pkg, const ExportEntry& exp, i32 root, std::string_view back, Block& block) {
    return exp.outer_index == root && !exp.super_index && !exp.template_index && exp.object_flags == 8 &&
        properties(pkg, exp, block) && object(block, back) == root &&
        std::ranges::none_of(block.props, [](const auto& p) { return p.name == "SubgraphExpression"; });
}

const BootstrapMaterialAttribute* attribute_output(const PackageData& pkg, const ExportEntry& exp, i32 root,
                                                   std::string_view back, i32 output, const std::set<i32>& expressions) {
    Block block;
    if (reflected_class_path(pkg, exp.class_index) != attributes_class || !graph_member(pkg, exp, root, back, block)) return nullptr;
    const auto* input = unique(block, "MaterialAttributes", "StructProperty(MaterialAttributesInput(/Script/Engine))", 8);
    const auto* types = unique(block, "AttributeGetTypes", "ArrayProperty(StructProperty(Guid(/Script/CoreUObject)))", 8);
    const auto* outputs = unique(block, "Outputs", "ArrayProperty(StructProperty(ExpressionOutput(/Script/Engine)))");
    MaterialLink link;
    if (!input || !types || !outputs || !material_link(pkg, *input, link) || link.output || link.mask != std::array<i32, 5>{} ||
        !expressions.contains(link.source) || types->raw_value.size() < 4) return nullptr;
    const auto& source = pkg.exports[link.source - 1];
    const auto cls = reflected_class_path(pkg, source.class_index);
    Block upstream;
    if (!graph_member(pkg, source, root, back, upstream)) return nullptr;
    if (cls == "/Script/Engine.MaterialExpressionFunctionInput") {
        const auto* type = unique(upstream, "InputType", "ByteProperty(EFunctionInputType(/Script/Engine))");
        if (back != "Function" || plain_name(pkg, type) != "FunctionInput_MaterialAttributes") return nullptr;
    } else if (cls != attributes_class && cls != "/Script/Engine.MaterialExpressionMakeMaterialAttributes" &&
               cls != "/Script/Engine.MaterialExpressionSetMaterialAttributes") return nullptr;
    const Bytes ids(types->raw_value);
    const i32 count = number(ids);
    std::vector<Block> pins;
    if (count < output || count > 256 || ids.size() != 4 + 16 * size_t(count) || outputs->raw_value.size() < 4 ||
        number(outputs->raw_value) != count + 1 || !decode_struct_array(pkg, *outputs, pins) || pins.size() != size_t(count + 1) ||
        !output_matches(pkg, pins.front(), nullptr)) return nullptr;
    const BootstrapMaterialAttribute* selected = nullptr;
    std::set<std::string> used;
    for (i32 i = 0; i < count; ++i) {
        const auto guid = format_ue_guid_from_disk(ids.subspan(4 + 16 * i, 16));
        const auto* attr = pkg.reflection->material_attribute(guid);
        if (!attr || !attr->value_type || !used.insert(guid).second || !output_matches(pkg, pins[i + 1], attr)) return nullptr;
        if (i + 1 == output) selected = attr;
    }
    return selected;
}

bool in_collection(const PackageData& pkg, i32 root, bool function, const ExportEntry& owner, std::set<i32>& seen) {
    Block block, collection;
    const auto& asset = pkg.exports[root - 1];
    if (asset.outer_index || !properties(pkg, asset, block)) return false;
    const auto data = object(block, "EditorOnlyData");
    if (data <= 0 || size_t(data) > pkg.exports.size()) return false;
    const auto& editor = pkg.exports[data - 1];
    const auto type = function ? "/Script/Engine.MaterialFunctionEditorOnlyData" : "/Script/Engine.MaterialEditorOnlyData";
    if (editor.outer_index != root || reflected_class_path(pkg, editor.class_index) != type || !properties(pkg, editor, block)) return false;
    const auto* list = unique(block, "ExpressionCollection", "StructProperty(MaterialExpressionCollection(/Script/Engine))");
    std::string error;
    if (!list || !decode_struct_fields(pkg, list->raw_value, collection, error) || collection.bytes_consumed != list->raw_value.size()) return false;
    const auto* items = unique(collection, "Expressions", "ArrayProperty(ObjectProperty)");
    if (!items || items->raw_value.size() < 4) return false;
    const Bytes bytes(items->raw_value);
    const i32 count = number(bytes);
    if (count < 3 || size_t(count) > pkg.exports.size() || bytes.size() != 4 + 4 * size_t(count)) return false;
    bool found = false;
    for (size_t i = 4; i < bytes.size(); i += 4) {
        const auto index = number(bytes, i);
        if (index <= 0 || size_t(index) > pkg.exports.size() || !seen.insert(index).second ||
            pkg.exports[index - 1].outer_index != root ||
            !pkg.reflection->is_a(reflected_class_path(pkg, pkg.exports[index - 1].class_index), expression_class)) return false;
        if (&pkg.exports[index - 1] == &owner) found = true;
    }
    return found;
}

}

bool material_output(const PackageData& pkg, const ExportEntry& owner, i32 expression, i32 output) {
    if (!expression) return output >= -1;
    if (!pkg.reflection || expression < 0 || size_t(expression) > pkg.exports.size() || output < 0) return false;
    const auto& source = pkg.exports[expression - 1];
    if (&source == &owner || source.outer_index <= 0 || size_t(source.outer_index) > pkg.exports.size() ||
        (owner.outer_index != source.outer_index && &owner != &pkg.exports[source.outer_index - 1])) return false;
    const auto cls = reflected_class_path(pkg, source.class_index);
    if (!pkg.reflection->is_a(cls, expression_class) || (cls == attributes_class && output != 0)) return false;
    const auto* pins = pkg.reflection->material_pins(cls);
    return pins && size_t(output) < pins->outputs.size() && acyclic(pkg, owner, expression);
}

bool matching_attribute_outputs(const PackageData& pkg, const ExportEntry& owner, i32 from, i32 to, i32 output) {
    const auto& s = pkg.summary;
    const auto root = owner.outer_index;
    if (!pkg.reflection || s.ue4_version != 522 || s.ue5_version < 1012 || s.ue5_version > 1018 || s.licensee_version ||
        root <= 0 || size_t(root) > pkg.exports.size() || from <= 0 || to <= 0 || from == to || output <= 0 ||
        !pkg.reflection->is_a(reflected_class_path(pkg, owner.class_index), expression_class) ||
        !material_output(pkg, owner, from, 0) || !material_output(pkg, owner, to, 0)) return false;
    const auto cls = reflected_class_path(pkg, pkg.exports[root - 1].class_index);
    const bool function = pkg.reflection->is_a(cls, "/Script/Engine.MaterialFunction");
    const auto back = function ? "Function" : "Material";
    Block block;
    std::set<i32> expressions;
    if ((!function && cls != "/Script/Engine.Material") || !graph_member(pkg, owner, root, back, block) ||
        !in_collection(pkg, root, function, owner, expressions) || !expressions.contains(from) || !expressions.contains(to)) return false;
    const auto* attr = attribute_output(pkg, pkg.exports[from - 1], root, back, output, expressions);
    return attr && attr == attribute_output(pkg, pkg.exports[to - 1], root, back, output, expressions);
}

}
