#include "local_export.hpp"

#include "asset_names.hpp"
#include "field_codec.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Block = TaggedPropertyBlock;

bool simple_fields(const PackageData& pkg, const ExportEntry& exp, Block& block, std::string& error) {
    std::span<const u8> tail;
    return !exp.script_start_offset && !exp.super_index && !exp.template_index && exp.object_flags == 8 &&
           read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) && !block.control_ext &&
           exp.script_end_offset == block.bytes_consumed && tail.size() == 4 && std::ranges::all_of(tail, [](u8 v) { return !v; });
}

bool named(const TaggedProperty& p, std::string_view name, std::string_view type, size_t size) {
    return p.name == name && p.type_display == type && !p.array_index && p.prop_guid.empty() &&
           !(p.flags & ~8u) && p.raw_value.size() == size;
}

i32 reference(const TaggedProperty& p, std::string_view name) {
    i32 index = 0;
    if (named(p, name, "ObjectProperty", 4)) std::memcpy(&index, p.raw_value.data(), 4);
    return index;
}

std::vector<u8> nodes(i32 root, i32 child = 0) {
    const std::array<i32, 3> values{child ? 2 : 1, root, child};
    std::vector<u8> bytes(child ? 12 : 8);
    std::memcpy(bytes.data(), values.data(), bytes.size());
    return bytes;
}

bool root_fields(const PackageData& pkg, const ExportEntry& root, Block& block, std::string& error) {
    const auto& p = block.props;
    if (!simple_fields(pkg, root, block, error) || p.size() != 5 ||
        field_detail::reflected_class_path(pkg, reference(p[0], "ComponentClass")) != "/Script/Engine.SceneComponent" ||
        !named(p[2], "CategoryName", "TextProperty", pkg.summary.ue5_version == 1013 ? 37 : 41) ||
        !named(p[3], "VariableGuid", "StructProperty(Guid(/Script/CoreUObject))", 16) ||
        !named(p[4], "InternalVariableName", "NameProperty", 8) || p[4].vsl_value != "\"DefaultSceneRoot\"") return false;
    const i32 id = reference(p[1], "ComponentTemplate");
    if (id <= 0 || size_t(id) > pkg.exports.size()) return false;
    const auto& scene = pkg.exports[id - 1];
    return scene.object_name == "DefaultSceneRoot_GEN_VARIABLE" && scene.object_flags == 41 &&
           scene.outer_index == pkg.exports[root.outer_index - 1].outer_index && scene.class_index == reference(p[0], "ComponentClass");
}

bool update_script(const PackageData& pkg, size_t root, i32 add, ExportRewrite& change, std::string& error) {
    const auto& script = pkg.exports[root + 1];
    Block tree;
    if (!simple_fields(pkg, script, tree, error) || tree.props.size() != 3) return false;
    const auto& all = tree.props[1];
    if (!named(all, "AllNodes", "ArrayProperty(ObjectProperty)", add ? 8 : 12) || !all.has_size_field ||
        all.raw_value != nodes(i32(root + 1), add ? 0 : i32(root + 4))) return false;
    const auto data = nodes(i32(root + 1), add);
    const auto length = i32(data.size());
    change.export_index = root + 1;
    change.bytes.assign(script.raw_tail.begin(), script.raw_tail.begin() + all.value_offset);
    std::memcpy(change.bytes.data() + all.size_field_offset, &length, 4);
    change.bytes.insert(change.bytes.end(), data.begin(), data.end());
    change.bytes.insert(change.bytes.end(), script.raw_tail.begin() + all.total_end_offset, script.raw_tail.end());
    change.update_script_offsets = true;
    change.script_end_offset = change.bytes.size() - 4;
    return true;
}

}

bool detail::PreviewArrow::validate(const PackageData& pkg, size_t defaults, ExportRewrite& names, std::string& error) const {
    const auto& s = pkg.summary;
    if (!pkg.reflection || s.ue4_version != 522 || (s.ue5_version != 1013 && s.ue5_version != 1018) || s.licensee_version ||
        (s.package_flags & 0x80002200u) || pkg.exports.size() < 5 || pkg.exports.size() > size_t(std::numeric_limits<i32>::max() - 2) ||
        defaults >= pkg.exports.size() - 2 || !pkg.reflection->is_a(type, "/Script/Engine.PrimitiveComponent")) return false;
    const auto& cdo = pkg.exports[defaults];
    if (cdo.class_index <= 0 || size_t(cdo.class_index) > pkg.exports.size() - 2 || cdo.outer_index || cdo.object_flags != 49 ||
        cdo.template_index || cdo.super_index) return false;
    const auto& cls = pkg.exports[cdo.class_index - 1];
    const auto parent = field_detail::reflected_class_path(pkg, cls.super_index);
    if (cls.super_index >= 0 || cls.outer_index || cls.template_index || cls.object_flags != 9 ||
        field_detail::reflected_class_path(pkg, cls.class_index) != "/Script/Engine.BlueprintGeneratedClass" ||
        !pkg.reflection->is_a(parent, "/Script/Engine.Actor") || cdo.object_name != "Default__" + cls.object_name ||
        pkg.reflection->find_property(parent, variable) || pkg.reflection->find_function(parent, variable)) return false;
    const i32 scs = i32(pkg.exports.size());
    const auto& script = pkg.exports.back();
    const auto& root = pkg.exports[scs - 2];
    if (script.outer_index != cdo.class_index || script.object_name != "SimpleConstructionScript_0" || root.outer_index != scs ||
        root.object_name != "SCS_Node_0" || root.class_index >= 0 ||
        field_detail::reflected_class_path(pkg, root.class_index) != "/Script/Engine.SCS_Node" ||
        field_detail::reflected_class_path(pkg, script.class_index) != "/Script/Engine.SimpleConstructionScript") return false;
    Block tree, node, generated;
    std::span<const u8> tail;
    if (!read_export_properties(pkg, cls, cls.raw_tail, generated, tail, error) ||
        std::ranges::count_if(generated.props, [&](const auto& p) { return reference(p, "SimpleConstructionScript") == scs; }) != 1 ||
        !simple_fields(pkg, script, tree, error) || tree.props.size() != 3 ||
        !named(tree.props[0], "RootNodes", "ArrayProperty(ObjectProperty)", 8) || tree.props[0].raw_value != nodes(scs - 1) ||
        !named(tree.props[1], "AllNodes", "ArrayProperty(ObjectProperty)", 8) || tree.props[1].raw_value != nodes(scs - 1) ||
        reference(tree.props[2], "DefaultSceneRootNode") != scs - 1 || !root_fields(pkg, root, node, error)) return false;
    const auto id = std::span(reinterpret_cast<const u8*>(guid.data()), 16);
    for (const auto& exp : pkg.exports) {
        if ((exp.outer_index == scs && &exp != &root) || !std::ranges::search(exp.raw_tail, id).empty()) return false;
    }
    names.export_index = scs - 2;
    names.bytes = root.raw_tail;
    names.new_names = {variable, variable + "_GEN_VARIABLE"};
    if (std::ranges::find(pkg.names, "ChildNodes") == pkg.names.end()) names.new_names.emplace_back("ChildNodes");
    for (const auto& name : names.new_names) {
        const auto key = asset::folded(name);
        if (std::ranges::any_of(pkg.names, [&](const auto& existing) { return asset::folded(existing) == key; })) return false;
    }
    return true;
}

bool detail::PreviewArrow::encode(const PackageData& pkg, std::vector<ExportRewrite>& writes, std::string& error) const {
    if (pkg.exports.size() < 7) return false;
    const auto first = pkg.exports.size() - 4;
    const auto& root = pkg.exports[first];
    const auto& arrow = pkg.exports[first + 2];
    const auto& child = pkg.exports.back();
    Block block;
    if (root.outer_index != i32(first + 2) || !root_fields(pkg, root, block, error) || !arrow.raw_tail.empty() ||
        !child.raw_tail.empty() || child.outer_index != root.outer_index || child.class_index != root.class_index ||
        field_detail::reflected_class_path(pkg, arrow.class_index) != type) return false;
    writes.resize(4);
    for (size_t i = 0; i < writes.size(); ++i) {
        writes[i].export_index = first + i;
        writes[i].update_script_offsets = true;
    }
    const auto& p = block.props;
    auto& node = writes[3];
    node.bytes = root.raw_tail;
    std::vector<u8> name;
    if (!encode_fname_bytes(pkg, variable, name, error)) return false;
    const auto component = i32(first + 3);
    std::memcpy(node.bytes.data() + p[0].value_offset, &arrow.class_index, 4);
    std::memcpy(node.bytes.data() + p[1].value_offset, &component, 4);
    std::memcpy(node.bytes.data() + p[3].value_offset, guid.data(), 16);
    std::memcpy(node.bytes.data() + p[4].value_offset, name.data(), 8);
    node.script_end_offset = root.script_end_offset;
    PropertyWriteSpec link;
    link.name = "ChildNodes";
    link.type_nodes = {{"ArrayProperty", 1}, {"ObjectProperty", 0}};
    link.payload = nodes(component + 1);
    std::vector<u8> bytes;
    if (!encode_tagged_property(pkg, link, bytes, error) || !update_script(pkg, first, component + 1, writes[1], error)) return false;
    auto& parent = writes[0];
    parent.bytes = root.raw_tail;
    parent.bytes.insert(parent.bytes.begin() + p[3].tag_offset, bytes.begin(), bytes.end());
    parent.script_end_offset = root.script_end_offset + bytes.size();
    auto& part = writes[2];
    if (!encode_struct_property_payload(pkg, {}, part.bytes, error)) return false;
    part.bytes.insert(part.bytes.begin(), 0);
    part.script_end_offset = part.bytes.size();
    part.bytes.resize(part.bytes.size() + 8);
    return true;
}

bool detail::PreviewArrow::detach(const PackageData& pkg, std::vector<ExportRewrite>& writes, std::string& error) {
    if (pkg.exports.size() < 7) return false;
    const auto first = pkg.exports.size() - 4;
    writes.resize(4);
    for (size_t i = 0; i < writes.size(); ++i) {
        writes[i].export_index = first + i;
        writes[i].update_script_offsets = true;
    }
    if (!remove_tagged_property(pkg, pkg.exports[first].raw_tail, "ChildNodes", writes[0].bytes, error) ||
        writes[0].bytes.size() < 4 || !update_script(pkg, first, 0, writes[1], error)) return false;
    writes[0].script_end_offset = writes[0].bytes.size() - 4;
    return true;
}

bool prepare_ue_preview_arrow(std::span<const u8> source, std::size_t defaults, std::string_view variable,
                              const std::array<u32, 4>& guid, std::vector<u8>& out, i32& component,
                              LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    error.clear();
    constexpr std::string_view letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    if (!opts.receipt && !opts.undo && opts.reflection && !variable.empty() && variable.size() <= 64 &&
        variable.find_first_not_of(letters) == variable.npos && detail::asset::folded(variable) != "none" &&
        guid != std::array<u32, 4>{} && detail::PreviewArrow{std::string(variable), guid}.prepare(source, defaults, out, component,
                                                                                               receipt, error, opts)) return true;
    if (error.empty()) error = "expected an unused preview name and GUID on an actor with only the default scene root";
    return false;
}

}
