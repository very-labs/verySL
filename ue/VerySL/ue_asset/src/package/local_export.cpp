#include "local_export.hpp"

#include "asset_names.hpp"
#include "bootstrap/reflection_flags.hpp"
#include "field_codec.hpp"
#include "material_input.hpp"
#include "name_parts.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Buffer = std::vector<u8>;
using Bytes = std::span<const u8>;

template<class T>
Buffer payload(const T& value) {
    Buffer bytes(sizeof(value));
    std::memcpy(bytes.data(), &value, bytes.size());
    return bytes;
}

PropertyWriteSpec property(std::string name, std::string kind, Buffer data = {}) {
    PropertyWriteSpec spec;
    spec.name = std::move(name);
    spec.type_nodes = {{std::move(kind), 0}};
    spec.payload = std::move(data);
    return spec;
}

PropertyWriteSpec structure(std::string name, std::string type, Buffer data) {
    PropertyWriteSpec spec;
    spec.name = std::move(name);
    spec.type_nodes = {{"StructProperty", 1}, {std::move(type), 1}, {"/Script/CoreUObject", 0}};
    spec.flags = 8;
    spec.payload = std::move(data);
    return spec;
}

PropertyWriteSpec invariant(std::string name, std::string_view text) {
    auto bytes = payload(u32{2});
    bytes.push_back(255);
    const auto present = payload(i32{1});
    bytes.insert(bytes.end(), present.begin(), present.end());
    const auto value = encode_fstring_bytes(text);
    bytes.insert(bytes.end(), value.begin(), value.end());
    return property(std::move(name), "TextProperty", std::move(bytes));
}

constexpr std::string_view mapping_context = "/Script/EnhancedInput.InputMappingContext";
constexpr std::string_view mapping_type = "/Script/EnhancedInput.EnhancedActionKeyMapping";
constexpr std::string_view settings_type = "/Script/EnhancedInput.PlayerMappableKeySettings";
constexpr std::string_view preset_type = "/Script/LiveLink.LiveLinkPreset";
constexpr std::string_view subject_type = "/Script/LiveLinkInterface.LiveLinkSubjectPreset";
constexpr std::string_view subject_settings = "/Script/LiveLinkInterface.LiveLinkSubjectSettings";
constexpr std::string_view subject_key = "/Script/LiveLinkInterface.LiveLinkSubjectKey";

const TaggedProperty* unique(const TaggedPropertyBlock& block, std::string_view name, std::string_view type) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : block.props) {
        if (detail::asset::folded(p.name) != detail::asset::folded(name)) continue;
        if (result || p.name != name || p.type_display != type || p.array_index || p.flags || p.opaque_value) return nullptr;
        result = &p;
    }
    return result;
}

bool context_mappings(const PackageData& pkg, size_t owner) {
    const auto& exp = pkg.exports[owner];
    if (exp.outer_index || exp.super_index || exp.template_index || exp.object_flags != 11 ||
        field_detail::reflected_class_path(pkg, exp.class_index) != mapping_context) return false;
    const auto& types = *pkg.reflection;
    const auto* mappings = types.find_property(mapping_context, "Mappings");
    const auto* setting = types.find_property(mapping_type, "PlayerMappableKeySettings");
    const auto* mode = types.find_property(mapping_type, "SettingBehavior");
    if (!mappings || mappings->kind != "ArrayProperty" || !mappings->element || mappings->element->kind != "StructProperty" ||
        mappings->element->target != mapping_type || !setting || setting->kind != "ObjectProperty" || setting->target != settings_type ||
        !mode || mode->kind != "EnumProperty" || mode->target != "/Script/EnhancedInput.EPlayerMappableKeySettingBehaviors") return false;
    for (const auto& child : pkg.exports) if (child.outer_index == i32(owner + 1) &&
        (detail::asset::folded(child.object_name) == "playermappablekeysettings_0" ||
         types.is_a(field_detail::reflected_class_path(pkg, child.class_index), settings_type))) return false;
    TaggedPropertyBlock block;
    Bytes tail;
    std::string error;
    if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) || block.control_ext || exp.script_start_offset ||
        block.bytes_consumed != exp.script_end_offset || !skip_object_guid(tail) || !tail.empty()) return false;
    const auto* field = unique(block, "Mappings", pkg.summary.ue5_version < 1012 ? "ArrayProperty(StructProperty)" :
                               "ArrayProperty(StructProperty(EnhancedActionKeyMapping(/Script/EnhancedInput)))");
    std::vector<TaggedPropertyBlock> records;
    return field && !field->has_opaque_children && decode_struct_array(pkg, *field, records) && !records.empty() &&
        std::ranges::any_of(records, [](const auto& record) {
            const auto* settings = unique(record, "PlayerMappableKeySettings", "ObjectProperty");
            return settings && settings->raw_value == encode_object_property_bytes(0);
        });
}

bool empty_collection(const PackageData& pkg, size_t editor) {
    const auto& data = pkg.exports[editor];
    if (data.outer_index <= 0 || size_t(data.outer_index) > pkg.exports.size() || data.template_index || data.super_index ||
        data.object_flags != 9 || asset_object_path(pkg, data.class_index) != "/Script/Engine.MaterialEditorOnlyData") return false;
    const auto& mat = pkg.exports[data.outer_index - 1];
    if (mat.outer_index || mat.super_index || mat.template_index || mat.object_flags != 11 ||
        asset_object_path(pkg, mat.class_index) != "/Script/Engine.Material") return false;
    const auto* collection = pkg.reflection->find_property("/Script/Engine.MaterialEditorOnlyData", "ExpressionCollection");
    if (!collection || collection->kind != "StructProperty" || collection->target != "/Script/Engine.MaterialExpressionCollection") return false;
    const auto* items = pkg.reflection->find_property(collection->target, "Expressions");
    if (!items || items->kind != "ArrayProperty" || !items->element || items->element->kind != "ObjectProperty" ||
        items->element->target != "/Script/Engine.MaterialExpression") return false;
    for (const auto& exp : pkg.exports) {
        if (&exp == &data || exp.outer_index != data.outer_index) continue;
        const auto cls = asset_object_path(pkg, exp.class_index);
        if (cls != "/Script/UnrealEd.SceneThumbnailInfoWithPrimitive" && cls != "/Script/UnrealEd.SceneThumbnailInfo") return false;
    }
    TaggedPropertyBlock block;
    Bytes tail;
    std::string error;
    if (!read_export_properties(pkg, mat, mat.raw_tail, block, tail, error)) return false;
    const auto* link = unique(block, "EditorOnlyData", "ObjectProperty");
    if (!link || link->raw_value != encode_object_property_bytes(i32(editor) + 1) || data.script_start_offset ||
        !read_export_properties(pkg, data, data.raw_tail, block, tail, error) || block.control_ext ||
        block.bytes_consumed != data.script_end_offset || data.raw_tail.size() != data.script_end_offset + 8 ||
        !std::ranges::all_of(tail, [](u8 v) { return !v; })) return false;
    return std::ranges::none_of(block.props, [](const auto& p) { return detail::asset::folded(p.name) == "expressioncollection"; });
}

bool declared(const BootstrapRegistry& types, const std::string& cls, const PropertyWriteSpec& spec) {
    const auto* field = types.find_property(cls, spec.name);
    if (!field || field->name != spec.name || field->array_dim != 1 || field_detail::transient_reference(field)) return false;
    if (cls == subject_settings && spec.name == "Role")
        return field->kind == "ClassProperty" && field->target == "/Script/LiveLinkInterface.LiveLinkRole" &&
            spec.type_nodes.front().name == "ObjectProperty";
    if (field->kind != spec.type_nodes.front().name) return false;
    if (cls == subject_settings && spec.name == "Key") return field->target == subject_key && field->kind == "StructProperty";
    if (spec.name == "EventTag" && field->kind == "StructProperty")
        return spec.type_nodes.size() == 2 && spec.type_nodes[1].name == "GameplayTag" && field->target == "/Script/GameplayTags.GameplayTag";
    if (field->kind == "StructProperty")
        return spec.type_nodes.size() == 3 && field->target == spec.type_nodes[2].name + "." + spec.type_nodes[1].name;
    return field->kind != "ObjectProperty" || (spec.name == "Material" && field->target == "/Script/Engine.Material");
}

}

bool detail::LocalExportPlan::concrete(const PackageData& pkg) const {
    const auto* cls = pkg.reflection ? pkg.reflection->find_type(type) : nullptr;
    if (!cls || cls->path != type || cls->kind != "Class") return false;
    const auto bits = reflection_flags(cls->flags).value_or(0);
    return (bits & 0x82040089) == 0x80;
}

bool detail::local_names(PackageData& pkg, std::span<const std::string> names, std::string& error) {
    for (const auto& name : names) {
        const auto id = asset::folded(name);
        const auto match = [&](const auto& s) { return asset::folded(s) == id; };
        if (std::ranges::none_of(pkg.names, match)) pkg.names.push_back(name);
        else if (std::ranges::count(pkg.names, name) != 1 || std::ranges::count_if(pkg.names, match) != 1) {
            error = "ambiguous local property name: " + name; return false;
        }
    }
    return true;
}

bool detail::LocalExportPlan::encode(PackageData& pkg, std::vector<ExportRewrite>& writes, std::string& error) {
    const auto original_count = pkg.names.size();
    if (conversion && !conversion_fields(pkg, error)) return false;
    PropertyWriteSpec collection, items, tag;
    auto names = additional_names;
    if (expression) {
        collection.name = "ExpressionCollection";
        collection.type_nodes = {{"StructProperty", 1}, {"MaterialExpressionCollection", 1}, {"/Script/Engine", 0}};
        items.name = "Expressions";
        items.type_nodes = {{"ArrayProperty", 1}, {"ObjectProperty", 0}};
        items.payload = payload(std::array<i32, 2>{1, i32(pkg.exports.size())});
        collect_required_names(collection, names);
        collect_required_names(items, names);
    }
    for (const auto& spec : fields) {
        if (!declared(*pkg.reflection, type, spec)) { error = "unconfirmed local property: " + spec.name; return false; }
        collect_required_names(spec, names);
        if (spec.name == "EventTag") {
            tag = property("TagName", "NameProperty");
            if (!declared(*pkg.reflection, "/Script/GameplayTags.GameplayTag", tag)) { error = "missing GameplayTag.TagName"; return false; }
            collect_required_names(tag, names);
        }
    }
    const auto parts = field_detail::split_name(name_value);
    if (!parts.base.empty()) names.emplace_back(parts.base);
    if (!local_names(pkg, names, error)) return false;
    auto& object = writes.emplace_back();
    object.export_index = pkg.exports.size() - 1;
    object.new_names.assign(pkg.names.begin() + original_count, pkg.names.end());
    for (auto& field : fields) {
        if (field.type_nodes.front().name == "NameProperty" && !encode_fname_bytes(pkg, parts.base, field.payload, error, parts.number)) return false;
        if (field.name == "EventTag" && (!encode_fname_bytes(pkg, parts.base, tag.payload, error, parts.number) ||
            !encode_struct_property_payload(pkg, std::span(&tag, 1), field.payload, error))) return false;
    }
    if (!encode_struct_property_payload(pkg, fields, object.bytes, error)) return false;
    if (pkg.summary.ue5_version >= 1011) object.bytes.insert(object.bytes.begin(), 0);
    object.update_script_offsets = pkg.summary.ue5_version >= 1010;
    if (object.update_script_offsets) object.script_end_offset = object.bytes.size();
    object.bytes.resize(object.bytes.size() + 4);
    if (expression) {
        auto& change = writes.emplace_back();
        const auto& editor = pkg.exports[owner];
        change.export_index = owner;
        if (!encode_struct_property_payload(pkg, std::span(&items, 1), collection.payload, error) ||
            !add_or_replace_tagged_property(pkg, editor.raw_tail, collection, change.bytes, error) ||
            change.bytes.size() <= editor.raw_tail.size()) return false;
        change.update_script_offsets = true;
        change.script_end_offset = editor.script_end_offset + (change.bytes.size() - editor.raw_tail.size());
    }
    return true;
}

bool detail::LocalExportPlan::verify(const PackageData& pkg, std::string& error) const {
    const auto& exp = pkg.exports.back();
    const i32 index = i32(pkg.exports.size());
    TaggedPropertyBlock block;
    Bytes tail;
    if (exp.outer_index != outer || exp.object_flags != flags || exp.template_index || exp.super_index || exp.script_start_offset ||
        asset_object_path(pkg, exp.class_index) != type || !read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) ||
        block.props.size() != fields.size() || block.control_ext || !skip_object_guid(tail) || !tail.empty() ||
        (pkg.summary.ue5_version >= 1010 && block.bytes_consumed != exp.script_end_offset)) return false;
    for (size_t i = 0; i < fields.size(); ++i) {
        const auto& p = block.props[i];
        if (p.name != fields[i].name || p.opaque_value || p.raw_value != fields[i].payload || p.flags != fields[i].flags ||
            (p.type_display == "BoolProperty" && p.bool_val != fields[i].bool_val)) return false;
    }
    if (type == settings_type) return valid_mapping_settings(pkg, pkg.exports[owner], index);
    if (!expression) return true;
    const auto& editor = pkg.exports[owner];
    if (!field_detail::material_output(pkg, editor, index, 0) ||
        !read_export_properties(pkg, editor, editor.raw_tail, block, tail, error) || block.bytes_consumed != editor.script_end_offset) return false;
    const auto* collection = unique(block, "ExpressionCollection", "StructProperty(MaterialExpressionCollection(/Script/Engine))");
    TaggedPropertyBlock nested;
    if (!collection || !decode_struct_fields(pkg, collection->raw_value, nested, error) || nested.props.size() != 1 ||
        nested.bytes_consumed != collection->raw_value.size()) return false;
    const auto* items = unique(nested, "Expressions", "ArrayProperty(ObjectProperty)");
    return items && items->raw_value == payload(std::array<i32, 2>{1, index});
}

bool prepare_ue_material_constant(Bytes source, size_t editor_export, const MaterialConstant& value, Buffer& prepared,
                                  i32& expression, LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    PackageData pkg;
    if (!read_ue_uasset(source, pkg, error, opts)) return false;
    const auto& s = pkg.summary;
    if (!pkg.reflection || opts.undo || opts.receipt || editor_export >= pkg.exports.size() || pkg.exports.size() >= size_t(INT32_MAX) ||
        s.ue4_version != 522 || s.ue5_version < 1012 || s.ue5_version > 1018 || s.licensee_version ||
        value.guid == std::array<u32, 4>{} || !empty_collection(pkg, editor_export)) {
        error = "expected a nonzero expression GUID and an empty material expression collection"; return false;
    }
    detail::LocalExportPlan plan;
    plan.owner = editor_export;
    plan.outer = pkg.exports[editor_export].outer_index;
    plan.dependency = plan.outer;
    plan.use = ReferenceUse::EditorOnly;
    plan.expression = true;
    if (const auto* scalar = std::get_if<float>(&value.value)) {
        if (!std::isfinite(*scalar)) { error = "invalid scalar material constant"; return false; }
        plan.type = "/Script/Engine.MaterialExpressionConstant";
        plan.fields.push_back(property("R", "FloatProperty", payload(*scalar)));
    } else {
        const auto& v = std::get<std::array<float, 3>>(value.value);
        if (!std::ranges::all_of(v, [](float n) { return std::isfinite(n); })) { error = "invalid material vector"; return false; }
        plan.type = "/Script/Engine.MaterialExpressionConstant3Vector";
        plan.fields.push_back(structure("Constant", "LinearColor", payload(std::array<float, 4>{v[0], v[1], v[2], 0.f})));
    }
    plan.fields.push_back(property("MaterialExpressionEditorX", "IntProperty", payload(value.editor_x)));
    plan.fields.push_back(property("MaterialExpressionEditorY", "IntProperty", payload(value.editor_y)));
    plan.fields.push_back(structure("MaterialExpressionGuid", "Guid", payload(value.guid)));
    plan.fields.push_back(property("Material", "ObjectProperty", encode_object_property_bytes(plan.outer)));
    return plan.prepare(source, prepared, expression, receipt, error, opts);
}

bool detail::valid_mapping_settings(const PackageData& pkg, const ExportEntry& context, i32 index) {
    if (!pkg.reflection || index <= 0 || size_t(index) > pkg.exports.size() ||
        field_detail::reflected_class_path(pkg, context.class_index) != mapping_context) return false;
    const auto& obj = pkg.exports[index - 1];
    if (obj.outer_index <= 0 || size_t(obj.outer_index) > pkg.exports.size() || &pkg.exports[obj.outer_index - 1] != &context ||
        obj.super_index || obj.template_index || (obj.object_flags & 0x24870) ||
        !pkg.reflection->is_a(field_detail::reflected_class_path(pkg, obj.class_index), settings_type)) return false;
    TaggedPropertyBlock fields;
    Bytes tail;
    std::string error;
    if (!read_export_properties(pkg, obj, obj.raw_tail, fields, tail, error)) return false;
    const auto* name = unique(fields, "Name", "NameProperty");
    return name && name->raw_value.size() == 8 && name->vsl_value.size() > 2 && asset::folded(name->vsl_value) != "\"none\"";
}

bool prepare_ue_mapping_settings(Bytes source, size_t context_export, const PlayerMappableKeySettings& value,
                                 Buffer& prepared, i32& settings, LocalExportReceipt& receipt,
                                 std::string& error, const PackageReadOptions& opts) {
    PackageData pkg;
    if (!read_ue_uasset(source, pkg, error, opts)) return false;
    const auto& s = pkg.summary;
    const auto label = [](const std::string& text) {
        return text.size() <= 4096 && text.find_first_of("\0\r\n", 0, 3) == text.npos && text.find_first_not_of(" \t") != text.npos;
    };
    if (!pkg.reflection || opts.undo || opts.receipt || context_export >= pkg.exports.size() || pkg.exports.size() >= size_t(INT32_MAX) ||
        s.ue4_version != 522 || s.ue5_version < 1011 || s.ue5_version > 1013 || s.licensee_version ||
        (s.find_custom_version("EditorObject") >= 0 && s.find_custom_version("EditorObject") < 32) ||
        value.name.empty() || value.name.size() >= 1024 || detail::asset::folded(value.name) == "none" ||
        value.name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != value.name.npos ||
        !label(value.display_name) || !label(value.display_category) || !context_mappings(pkg, context_export)) {
        error = "expected named player settings and an input context without existing settings"; return false;
    }
    detail::LocalExportPlan plan;
    plan.owner = context_export;
    plan.outer = i32(context_export + 1);
    plan.flags = 9;
    plan.type = settings_type;
    plan.name_value = value.name;
    plan.fields.push_back(property("Name", "NameProperty"));
    plan.fields.push_back(invariant("DisplayName", value.display_name));
    plan.fields.push_back(invariant("DisplayCategory", value.display_category));
    return plan.prepare(source, prepared, settings, receipt, error, opts);
}

bool prepare_ue_local_context(Bytes source, size_t owner_export, LocalContext kind, Buffer& prepared, i32& context,
                              LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    PackageData pkg;
    if (!read_ue_uasset(source, pkg, error, opts)) return false;
    const bool results = kind == LocalContext::InterchangeResultsContainer;
    const auto& s = pkg.summary;
    if ((!results && kind != LocalContext::PCapNamingTokensContext) || !pkg.reflection || opts.undo || opts.receipt ||
        owner_export >= pkg.exports.size() || pkg.exports.size() >= size_t(INT32_MAX) || s.licensee_version ||
        s.ue4_version != 522 || s.ue5_version != (results ? 1009 : 1018)) {
        error = "unsupported local context package or owner"; return false;
    }
    detail::LocalExportPlan plan;
    plan.owner = owner_export;
    plan.outer = i32(owner_export + 1);
    plan.use = ReferenceUse::EditorOnly;
    plan.flags = 0;
    plan.type = results ? "/Script/InterchangeCore.InterchangeResultsContainer" : "/Script/PerformanceCaptureWorkflow.PCapNamingTokensContext";
    const auto* cls = results ? "/Script/InterchangePipelines.InterchangeGenericTexturePipeline" : "/Script/PerformanceCaptureWorkflow.PCapSessionTemplate";
    const auto* name = results ? "Results" : "NamingTokensContext";
    const auto& owner = pkg.exports[owner_export];
    const auto& types = *pkg.reflection;
    const auto* field = types.find_property(cls, name);
    if (owner.template_index || owner.super_index || owner.script_start_offset || owner.object_flags != (results ? 8u : 11u) ||
        (results ? (owner.outer_index <= 0 || size_t(owner.outer_index) > pkg.exports.size() ||
                    field_detail::reflected_class_path(pkg, pkg.exports[owner.outer_index - 1].class_index) != "/Script/InterchangeEngine.InterchangeAssetImportData") :
                    owner.outer_index != 0) || field_detail::reflected_class_path(pkg, owner.class_index) != cls || !plan.concrete(pkg) ||
        !field || field->name != name || field->kind != "ObjectProperty" || field->array_dim != 1 ||
        field->target != plan.type || field_detail::transient_reference(field)) {
        error = "invalid context declaration or owner"; return false;
    }
    const auto* type = types.find_type(plan.type);
    const auto* member = types.find_property(plan.type, results ? "Results" : "SessionTemplate");
    if (!type || type->super != "/Script/CoreUObject.Object" || type->fields.size() != 1 || !member || member->array_dim != 1 ||
        (results ? (member->kind != "ArrayProperty" || !member->element || member->element->kind != "ObjectProperty" ||
                    member->element->target != "/Script/InterchangeCore.InterchangeResult") :
                   (member->kind != "ObjectProperty" || member->target != cls || !field_detail::transient_reference(member)))) {
        error = "unexpected context state"; return false;
    }
    const auto proposed = detail::asset::folded(plan.type.substr(plan.type.rfind('.') + 1) + "_0");
    for (const auto& item : pkg.exports) if (item.outer_index == plan.outer &&
        (detail::asset::folded(item.object_name) == proposed || types.is_a(field_detail::reflected_class_path(pkg, item.class_index), plan.type))) {
        error = "existing local context or name conflict"; return false;
    }
    TaggedPropertyBlock block;
    Bytes tail;
    if (!read_export_properties(pkg, owner, owner.raw_tail, block, tail, error)) return false;
    const auto* tag = unique(block, name, "ObjectProperty");
    if (!tag || tag->is_legacy_tag != results || tag->raw_value != encode_object_property_bytes(0) || block.control_ext ||
        (!results && block.bytes_consumed != owner.script_end_offset) || !skip_object_guid(tail) || !tail.empty()) {
        error = "expected a unique empty context reference"; return false;
    }
    return plan.prepare(source, prepared, context, receipt, error, opts);
}

bool detail::valid_subject_settings(const PackageData& pkg, const ExportEntry& preset, Bytes subject) {
    TaggedPropertyBlock record, settings;
    std::string error;
    if (!decode_struct_fields(pkg, subject, record, error) || record.bytes_consumed != subject.size()) return false;
    const auto* ref = unique(record, "Settings", "ObjectProperty");
    if (!ref || ref->raw_value.size() != 4) return false;
    i32 index;
    std::memcpy(&index, ref->raw_value.data(), 4);
    if (!index) return true;
    if (index < 0 || size_t(index) > pkg.exports.size() || field_detail::reflected_class_path(pkg, preset.class_index) != preset_type) return false;
    const auto& object = pkg.exports[index - 1];
    Bytes tail;
    if (object.outer_index <= 0 || size_t(object.outer_index) > pkg.exports.size() || &pkg.exports[object.outer_index - 1] != &preset ||
        field_detail::reflected_class_path(pkg, object.class_index) != subject_settings || object.template_index || object.super_index ||
        (object.object_flags & 0x24870u) || !read_export_properties(pkg, object, object.raw_tail, settings, tail, error) ||
        !skip_object_guid(tail) || !tail.empty()) return false;
    const auto* key = unique(record, "Key", "StructProperty(LiveLinkSubjectKey)");
    const auto* role = unique(record, "Role", "ObjectProperty");
    const auto* saved_key = unique(settings, "Key", "StructProperty(LiveLinkSubjectKey)");
    const auto* saved_role = unique(settings, "Role", "ObjectProperty");
    return key && role && saved_key && saved_role && key->raw_value == saved_key->raw_value && role->raw_value == saved_role->raw_value;
}

bool prepare_ue_live_link_settings(Bytes source, size_t preset_export, size_t subject_index, bool rebroadcast, Buffer& prepared,
                                   i32& settings, LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    PackageData pkg;
    if (!read_ue_uasset(source, pkg, error, opts)) return false;
    const auto& s = pkg.summary;
    auto fail = [&](const char* message) { error = message; return false; };
    if (!pkg.reflection || opts.undo || opts.receipt || preset_export >= pkg.exports.size() || pkg.exports.size() >= size_t(INT32_MAX) ||
        s.ue4_version != 522 || s.ue5_version != 1009 || s.licensee_version) return fail("unsupported subject preset package");
    detail::LocalExportPlan plan;
    plan.owner = preset_export;
    plan.outer = i32(preset_export + 1);
    plan.type = subject_settings;
    plan.flags = 0;
    const auto& preset = pkg.exports[preset_export];
    const auto& types = *pkg.reflection;
    const auto* array = types.find_property(preset_type, "Subjects");
    const auto* slot = types.find_property(subject_type, "Settings");
    const auto* cls = types.find_property(subject_type, "Role");
    const auto* identity = types.find_property(subject_type, "Key");
    if (preset.outer_index || preset.super_index || preset.template_index || preset.object_flags != 11 ||
        field_detail::reflected_class_path(pkg, preset.class_index) != preset_type || !plan.concrete(pkg) ||
        !array || array->kind != "ArrayProperty" || !array->element || array->element->kind != "StructProperty" ||
        array->element->target != subject_type || !slot || slot->kind != "ObjectProperty" || slot->target != subject_settings ||
        field_detail::transient_reference(slot) || !identity || identity->kind != "StructProperty" || identity->target != subject_key ||
        !cls || cls->kind != "ClassProperty" || cls->target != "/Script/LiveLinkInterface.LiveLinkRole") return fail("invalid Live Link preset declaration");
    for (const auto& exp : pkg.exports) if (exp.outer_index == plan.outer &&
        (detail::asset::folded(exp.object_name) == "livelinksubjectsettings_0" ||
         types.is_a(field_detail::reflected_class_path(pkg, exp.class_index), subject_settings))) return fail("existing subject settings");
    TaggedPropertyBlock block, key_fields, name_fields;
    Bytes tail;
    if (!read_export_properties(pkg, preset, preset.raw_tail, block, tail, error) || !skip_object_guid(tail) || !tail.empty())
        return fail("invalid subject preset data");
    const auto* subjects = unique(block, "Subjects", "ArrayProperty(StructProperty)");
    std::vector<TaggedPropertyBlock> items;
    if (!subjects || !subjects->is_legacy_tag || subjects->has_opaque_children || subjects->raw_value.size() > 65536 ||
        !decode_struct_array(pkg, *subjects, items) || items.size() != 1 || subject_index >= items.size() ||
        items.front().bytes_consumed + 53 != subjects->raw_value.size()) return fail("expected one tagged subject");
    const auto& item = items[subject_index];
    const auto* key = unique(item, "Key", "StructProperty(LiveLinkSubjectKey)");
    const auto* role = unique(item, "Role", "ObjectProperty");
    const auto* target = unique(item, "Settings", "ObjectProperty");
    if (!key || !role || role->raw_value.size() != 4 || !target || target->raw_value != encode_object_property_bytes(0) ||
        !decode_struct_fields(pkg, key->raw_value, key_fields, error) || key_fields.bytes_consumed != key->raw_value.size() ||
        key_fields.props.size() != 2) return fail("expected unassigned subject with a key and role");
    const auto* guid = unique(key_fields, "Source", "StructProperty(Guid)");
    const auto* name = unique(key_fields, "SubjectName", "StructProperty(LiveLinkSubjectName)");
    if (!guid || guid->raw_value.size() != 16 || std::ranges::all_of(guid->raw_value, [](u8 x) { return !x; }) || !name ||
        !decode_struct_fields(pkg, name->raw_value, name_fields, error) || name_fields.bytes_consumed != name->raw_value.size() ||
        name_fields.props.size() != 1) return fail("missing source or subject name");
    const auto* id = unique(name_fields, "Name", "NameProperty");
    std::memcpy(&plan.dependency, role->raw_value.data(), 4);
    if (!id || id->vsl_value.size() <= 2 || detail::asset::folded(id->vsl_value) == "\"none\"" || plan.dependency >= 0 ||
        !field_detail::compatible_reference(pkg, cls, "ObjectProperty", plan.dependency) ||
        field_detail::reflected_class_path(pkg, plan.dependency) != "/Script/LiveLinkInterface.LiveLinkTransformRole")
        return fail("expected a named transform subject");
    plan.fields.push_back(property("Role", "ObjectProperty", role->raw_value));
    plan.fields.push_back(property("bRebroadcastSubject", "BoolProperty"));
    plan.fields.back().bool_val = rebroadcast;
    plan.fields.push_back(property("Key", "StructProperty", key->raw_value));
    plan.fields.back().type_nodes = {{"StructProperty", 1}, {"LiveLinkSubjectKey", 0}};
    return plan.prepare(source, prepared, settings, receipt, error, opts);
}

}
