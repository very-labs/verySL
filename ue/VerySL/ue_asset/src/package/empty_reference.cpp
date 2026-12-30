#include "field_codec.hpp"

#include "asset_names.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/graph_pin_codec.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {
namespace {

using Block = TaggedPropertyBlock;

const TaggedProperty* find(const Block& block, std::string_view name, std::string_view type, u8 flags = 0) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : block.props) {
        if (p.name != name) continue;
        if (result || p.type_display != type || p.array_index || p.flags != flags || !p.prop_guid.empty()) return nullptr;
        result = &p;
    }
    return result;
}

bool zero(const TaggedProperty* p, size_t n) {
    return p && p->raw_value.size() == n && std::ranges::all_of(p->raw_value, [](u8 b) { return b == 0; });
}

bool symbol(const PackageData& pkg, const TaggedProperty* p, std::string_view value) {
    std::vector<u8> bytes;
    std::string error;
    return p && encode_fname_bytes(pkg, value, bytes, error) && p->raw_value == bytes;
}

bool declared(const BootstrapProperty* field, std::string_view name, std::string_view kind, std::string_view target) {
    return field && field->name == name && field->array_dim == 1 && field->kind == kind && field->target == target;
}

bool read_object(const PackageData& pkg, const ExportEntry& exp, Block& block) {
    std::span<const u8> tail;
    std::string error;
    return read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) && !block.control_ext;
}

i32 object(const Block& block, std::string_view name) {
    const auto* ref = find(block, name, "ObjectProperty");
    i32 index = 0;
    if (ref && ref->raw_value.size() == 4) std::memcpy(&index, ref->raw_value.data(), 4);
    return index;
}

bool object_list(const Block& block, std::string_view name, size_t limit, std::vector<i32>& out) {
    const auto* p = find(block, name, "ArrayProperty(ObjectProperty)");
    if (!p || p->raw_value.size() < 4) return false;
    i32 count;
    std::memcpy(&count, p->raw_value.data(), 4);
    if (count <= 0 || size_t(count) > limit || p->raw_value.size() != 4 + 4 * size_t(count)) return false;
    out.resize(count);
    std::memcpy(out.data(), p->raw_value.data() + 4, 4 * size_t(count));
    return true;
}

bool construction_component(const PackageData& pkg, const ExportEntry& cls, const ExportEntry& part, i32 component) {
    constexpr std::string_view suffix = "_GEN_VARIABLE";
    Block fields;
    if (part.object_flags != 41 || !part.object_name.ends_with(suffix) || !read_object(pkg, cls, fields)) return false;
    const auto script = object(fields, "SimpleConstructionScript");
    if (script <= 0 || size_t(script) > pkg.exports.size()) return false;
    const auto& scs = pkg.exports[script - 1];
    Block tree;
    std::vector<i32> nodes, work;
    if (scs.outer_index != part.outer_index || scs.object_flags != 8 || scs.super_index || scs.template_index ||
        reflected_class_path(pkg, scs.class_index) != "/Script/Engine.SimpleConstructionScript" || !read_object(pkg, scs, tree) ||
        !object_list(tree, "AllNodes", pkg.exports.size(), nodes) || !object_list(tree, "RootNodes", nodes.size(), work)) return false;
    std::set<i32> remaining(nodes.begin(), nodes.end());
    if (nodes.size() != remaining.size()) return false;
    bool matched = false;
    while (!work.empty()) {
        const auto id = work.back();
        work.pop_back();
        if (id <= 0 || size_t(id) > pkg.exports.size() || !remaining.erase(id)) return false;
        const auto& node = pkg.exports[id - 1];
        Block data;
        if (node.outer_index != script || node.object_flags != 8 || node.super_index || node.template_index ||
            reflected_class_path(pkg, node.class_index) != "/Script/Engine.SCS_Node" || !read_object(pkg, node, data)) return false;
        if (object(data, "ComponentTemplate") == component) {
            const auto name = std::string_view(part.object_name).substr(0, part.object_name.size() - suffix.size());
            if (matched || name.empty() || object(data, "ComponentClass") != part.class_index ||
                !symbol(pkg, find(data, "InternalVariableName", "NameProperty"), name)) return false;
            matched = true;
        }
        if (std::ranges::any_of(data.props, [](const auto& item) { return item.name == "ChildNodes"; })) {
            std::vector<i32> children;
            if (work.size() > remaining.size() || !object_list(data, "ChildNodes", remaining.size() - work.size(), children)) return false;
            work.insert(work.end(), children.begin(), children.end());
        }
    }
    return matched && remaining.empty();
}

bool local_component(const PackageData& pkg, const ExportEntry& exp, i32 actor, i32 component) {
    if (component <= 0 || size_t(component) > pkg.exports.size()) return false;
    const auto& part = pkg.exports[component - 1];
    const auto& cls = pkg.exports[exp.class_index - 1];
    const auto parent = reflected_class_path(pkg, cls.super_index);
    const auto type = reflected_class_path(pkg, part.class_index);
    if (part.super_index || part.template_index || part.class_index >= 0 || !pkg.reflection->is_a(parent, "/Script/Engine.Actor") ||
        !pkg.reflection->is_a(type, "/Script/Engine.PrimitiveComponent")) return false;
    if (part.outer_index == exp.class_index) return construction_component(pkg, cls, part, component);
    Block data;
    if (part.outer_index != actor || part.object_flags != 0x40029 || !read_object(pkg, exp, data)) return false;
    for (const auto& p : data.props) {
        if (p.type_display != "ObjectProperty" || p.raw_value != encode_object_property_bytes(component) || object(data, p.name) != component) continue;
        const auto* field = pkg.reflection->find_property(parent, p.name);
        if (declared(field, p.name, "ObjectProperty", type) && !transient_reference(field)) return true;
    }
    return false;
}

bool owned_hit(const PackageData& pkg, const ExportEntry& exp, const TaggedProperty& root) {
    const auto version = pkg.summary.ue5_version;
    const bool legacy = version == 1009;
    if ((!legacy && version != 1013 && version != 1018) || exp.class_index <= 0 || size_t(exp.class_index) > pkg.exports.size() ||
        exp.outer_index || (exp.object_flags & ~8u) != 0x31 || exp.super_index || root.flags != (legacy ? 0 : 2) ||
        root.type_display != (legacy ? "StructProperty(HitResult)" : "StructProperty(HitResult(/Script/Engine))")) return false;
    const auto& cls = pkg.exports[exp.class_index - 1];
    if (cls.outer_index || cls.super_index >= 0 || cls.object_flags != 9 || exp.object_name != "Default__" + cls.object_name ||
        reflected_class_path(pkg, cls.class_index) != "/Script/Engine.BlueprintGeneratedClass" ||
        !reflected_class_path(pkg, cls.super_index).starts_with("/Script/")) return false;
    const ExportEntry* bp = nullptr;
    for (const auto& candidate : pkg.exports) {
        if (candidate.outer_index || candidate.object_name + "_C" != cls.object_name) continue;
        const auto type = reflected_class_path(pkg, candidate.class_index);
        if (bp || candidate.object_flags != 11 || (type != "/Script/Engine.Blueprint" && type != "/Script/Blutility.EditorUtilityBlueprint")) return false;
        bp = &candidate;
    }
    Block data;
    std::span<const u8> tail;
    std::string error;
    if (!bp || !read_export_properties(pkg, *bp, bp->raw_tail, data, tail, error)) return false;
    const auto* parent = find(data, "ParentClass", "ObjectProperty");
    const auto* generated = find(data, "GeneratedClass", "ObjectProperty");
    const auto* vars = find(data, "NewVariables", legacy ? "ArrayProperty(StructProperty)" :
                            "ArrayProperty(StructProperty(BPVariableDescription(/Script/Engine)))");
    std::vector<Block> entries;
    if (!parent || parent->raw_value != encode_object_property_bytes(cls.super_index) || !generated ||
        generated->raw_value != encode_object_property_bytes(exp.class_index) || !vars || !decode_struct_array(pkg, *vars, entries)) return false;
    bool matched = false;
    for (const auto& entry : entries) {
        const auto* name = find(entry, "VarName", "NameProperty");
        const auto* guid = find(entry, "VarGuid", legacy ? "StructProperty(Guid)" : "StructProperty(Guid(/Script/CoreUObject))", legacy ? 0 : 8);
        if (!name || !guid || guid->raw_value.size() != 16) return false;
        const auto same = !root.prop_guid.empty() && root.prop_guid == format_ue_guid_from_disk(guid->raw_value);
        if (detail::asset::folded(name->vsl_value) != detail::asset::folded(quote(root.name)) && !same) continue;
        const auto* pin = find(entry, "VarType", legacy ? "StructProperty(EdGraphPinType)" : "StructProperty(EdGraphPinType(/Script/Engine))", legacy ? 0 : 8);
        GraphPinType t;
        size_t used = 0;
        if (matched || !symbol(pkg, name, root.name) || zero(guid, 16) || ((!legacy || !root.prop_guid.empty()) && !same) ||
            !pin || !decode_graph_pin_type(pkg, pin->raw_value, t, used, error) || used != pin->raw_value.size() || t.category != "struct" ||
            t.subcategory != "None" || t.container || t.is_reference || t.is_weak_pointer || t.is_uobject_wrapper ||
            t.subcategory_object >= 0 || reflected_object_kind(pkg, t.subcategory_object) != 2 ||
            asset_object_path(pkg, t.subcategory_object) != "/Script/Engine.HitResult") return false;
        matched = true;
    }
    return matched;
}

bool hit_reference(const PackageData& pkg, ReferenceScope scope, const Block& block, std::string_view name, size_t ordinal,
                   bool restoring, const BootstrapProperty* field) {
    const auto& root = *scope.root;
    const bool component = name == "Component";
    const bool legacy = pkg.summary.ue5_version == 1009;
    const auto handle_type = legacy ? "StructProperty(ActorInstanceHandle)" : "StructProperty(ActorInstanceHandle(/Script/Engine))";
    if (component) {
        if (scope.structure != "/Script/Engine.HitResult" || scope.container != &root || !ordinal ||
            block.props[ordinal - 1].name != "HitObjectHandle" || ordinal + !restoring >= block.props.size() ||
            block.props[ordinal + !restoring].name != "BoneName" ||
            !declared(field, name, "WeakObjectProperty", "/Script/Engine.PrimitiveComponent")) return false;
    } else if (name != (legacy ? "Actor" : "ReferenceObject") || scope.structure != "/Script/Engine.ActorInstanceHandle" ||
               scope.container->name != "HitObjectHandle" || scope.container->type_display != handle_type || ordinal ||
               block.props.size() != size_t(!restoring) || (!legacy && !declared(field, name, "WeakObjectProperty", "/Script/CoreUObject.Object"))) return false;
    if (!owned_hit(pkg, scope.object, root)) return false;
    Block hit;
    std::string error;
    if (!read_fields(pkg, root.raw_value, hit, error) || hit.bytes_consumed != root.raw_value.size()) return false;
    const auto* handle = find(hit, "HitObjectHandle", handle_type);
    const auto* blocking = find(hit, "bBlockingHit", "BoolProperty");
    const auto* penetrating = find(hit, "bStartPenetrating", "BoolProperty");
    if (!handle || !blocking || blocking->bool_val || !penetrating || penetrating->bool_val ||
        !zero(find(hit, "PhysMaterial", "ObjectProperty"), 4) || !symbol(pkg, find(hit, "BoneName", "NameProperty"), "None") ||
        !symbol(pkg, find(hit, "MyBoneName", "NameProperty"), "None")) return false;
    if (!component) return handle->raw_value == scope.container->raw_value && zero(find(hit, "Component", "ObjectProperty"), 4);
    Block actor;
    return read_fields(pkg, handle->raw_value, actor, error) && actor.bytes_consumed == handle->raw_value.size() && actor.props.size() == 1 &&
           zero(find(actor, legacy ? "Actor" : "ReferenceObject", "ObjectProperty"), 4);
}

bool rig_cache(const PackageData& pkg, const ExportEntry& exp, const Block& block, std::string_view name, size_t ordinal,
               bool restoring, const BootstrapProperty* field) {
    if (name != "DynamicHierarchy" || pkg.summary.ue5_version != 1009 || exp.object_flags != 8 || exp.outer_index <= 0 ||
        size_t(exp.outer_index) > pkg.exports.size() || reflected_class_path(pkg, exp.class_index) != "/Script/ControlRig.FKControlRig" ||
        reflected_class_path(pkg, pkg.exports[exp.outer_index - 1].class_index) != "/Script/ControlRig.MovieSceneControlRigParameterTrack" ||
        !declared(field, name, "ObjectProperty", "/Script/ControlRig.RigHierarchy") || ordinal != 2 || block.props.size() != 4 - size_t(restoring) ||
        block.props[0].name != "IsControlActive" || block.props[1].name != "ApplyMode" || block.props.back().name != "VM" ||
        !zero(find(block, "VM", "ObjectProperty"), 4)) return false;
    return std::ranges::none_of(pkg.exports, [&](const auto& child) {
        return child.outer_index > 0 && size_t(child.outer_index) <= pkg.exports.size() && &pkg.exports[child.outer_index - 1] == &exp &&
               (child.object_name == name || reflected_class_path(pkg, child.class_index) == field->target);
    });
}

}

bool bind_hit_template(const PackageData& pkg, const ExportEntry& exp, TaggedProperty& root, i32 component, bool restoring) {
    const auto& s = pkg.summary;
    if (!pkg.reflection || s.ue4_version != 522 || s.licensee_version || (s.package_flags & 0x80002200u) ||
        exp.template_index || root.array_index || root.opaque_value || root.has_opaque_children) return false;
    const auto owner = std::ranges::find_if(pkg.exports, [&](const auto& e) { return &e == &exp; });
    if (owner == pkg.exports.end()) return false;
    const auto actor = i32(owner - pkg.exports.begin()) + 1;
    const auto* slot = pkg.reflection->find_property("/Script/Engine.HitResult", "Component");
    if (!declared(pkg.reflection->find_property("/Script/Engine.ActorInstanceHandle", "ReferenceObject"), "ReferenceObject",
                  "WeakObjectProperty", "/Script/CoreUObject.Object") ||
        !declared(pkg.reflection->find_property("/Script/Engine.HitResult", "HitObjectHandle"), "HitObjectHandle",
                  "StructProperty", "/Script/Engine.ActorInstanceHandle")) return false;
    Block hit, instance;
    std::string error;
    if (!read_fields(pkg, root.raw_value, hit, error) || hit.control_ext || hit.bytes_consumed != root.raw_value.size()) return false;
    const auto* part = find(hit, "Component", "ObjectProperty");
    if (!part || !part->value_offset || part == &hit.props.front()) return false;
    const size_t index = size_t(part - hit.props.data());
    const auto& handle = hit.props[index - 1];
    const bool legacy = s.ue5_version == 1009;
    const auto name = legacy && !restoring ? "Actor" : "ReferenceObject";
    const auto* field = pkg.reflection->find_property("/Script/Engine.ActorInstanceHandle", name);
    if (handle.name != "HitObjectHandle" || !read_fields(pkg, handle.raw_value, instance, error) || instance.control_ext ||
        instance.bytes_consumed != handle.raw_value.size() || instance.props.size() != 1) return false;
    const auto& ref = instance.props.front();
    if (restoring) {
        if (!legacy || component || object(instance, name) != actor || object(hit, "Component") <= 0) return false;
    } else if (!zero(part, 4) || !compatible_reference(pkg, slot, "ObjectProperty", component) ||
               !hit_reference(pkg, {exp, &root, &root, "/Script/Engine.HitResult"}, hit, "Component", index, false, slot) ||
               !hit_reference(pkg, {exp, &root, &handle, "/Script/Engine.ActorInstanceHandle"}, instance, name, 0, false, field) ||
               !local_component(pkg, exp, actor, component)) return false;
    if (legacy) {
        std::vector<u8> tag;
        if (!ref.is_legacy_tag || !encode_fname_bytes(pkg, restoring ? "Actor" : "ReferenceObject", tag, error) || tag.size() != 8) return false;
        std::memcpy(root.raw_value.data() + handle.value_offset + ref.tag_offset, tag.data(), 8);
    }
    const i32 reference = restoring ? 0 : actor;
    std::memcpy(root.raw_value.data() + handle.value_offset + ref.value_offset, &reference, 4);
    std::memcpy(root.raw_value.data() + part->value_offset, &component, 4);
    return true;
}

bool resolver_context(const PackageData& pkg, const ExportEntry& exp, const Block& block, bool omitted) {
    const auto version = pkg.summary.ue5_version;
    constexpr auto context = "/Script/ModelViewViewModelBlueprint.MVVMBlueprintViewModelContext";
    if (!pkg.reflection || pkg.summary.ue4_version != 522 || (version != 1011 && version != 1017 && version != 1013) ||
        reflected_class_path(pkg, exp.class_index) != "/Script/ModelViewViewModelBlueprint.MVVMBlueprintView" ||
        !declared(pkg.reflection->find_property(context, "CreationType"), "CreationType", "EnumProperty",
                  "/Script/ModelViewViewModelBlueprint.EMVVMBlueprintViewModelContextCreationType") ||
        !declared(pkg.reflection->find_property(context, "Resolver"),
                  "Resolver", "ObjectProperty", "/Script/ModelViewViewModel.MVVMViewModelContextResolver")) return false;
    for (const auto name : {"bOptional", "bCreateSetterFunction"}) {
        if (!declared(pkg.reflection->find_property(context, name), name, "BoolProperty", "") ||
            (!find(block, name, "BoolProperty") && !find(block, name, "BoolProperty", 16))) return false;
    }
    const auto* resolver = find(block, "Resolver", "ObjectProperty");
    const auto* mode = find(block, "CreationType", version == 1011 ? "EnumProperty(EMVVMBlueprintViewModelContextCreationType)" :
                            "EnumProperty(EMVVMBlueprintViewModelContextCreationType(/Script/ModelViewViewModelBlueprint), ByteProperty)");
    if (!resolver || resolver->raw_value.size() != 4 || !symbol(pkg, mode, "EMVVMBlueprintViewModelContextCreationType::Resolver") ||
        (!omitted && !zero(find(block, "InstancedViewModel", "ObjectProperty"), 4))) return false;
    i32 id;
    std::memcpy(&id, resolver->raw_value.data(), 4);
    if (id <= 0 || size_t(id) > pkg.exports.size()) return false;
    const auto& child = pkg.exports[id - 1];
    if (child.outer_index <= 0 || size_t(child.outer_index) > pkg.exports.size() || &pkg.exports[child.outer_index - 1] != &exp ||
        child.template_index || child.super_index || (child.object_flags & ~8u) || child.class_index >= 0 ||
        size_t(-i64(child.class_index)) > pkg.imports.size()) return false;
    const auto& type = pkg.imports[-(child.class_index + 1)];
    if (type.class_package != "/Script/Engine" || type.class_name != "BlueprintGeneratedClass" || !type.object_name.ends_with("_C") ||
        type.outer_index >= 0 || size_t(-i64(type.outer_index)) > pkg.imports.size()) return false;
    const auto& source = pkg.imports[-(type.outer_index + 1)];
    return !source.outer_index && source.class_package == "/Script/CoreUObject" && source.class_name == "Package" &&
           source.object_name.starts_with('/') && source.object_name.ends_with("/" + type.object_name.substr(0, type.object_name.size() - 2)) &&
           child.object_name.starts_with(type.object_name + "_") && asset_object_path(pkg, child.class_index) == source.object_name + "." + type.object_name;
}

bool default_reference(const PackageData& pkg, ReferenceScope scope, const Block& block, std::string_view name,
                       size_t ordinal, bool restoring, const BootstrapProperty* field, PropertyWriteSpec& spec) {
    const auto& s = pkg.summary;
    const auto& exp = scope.object;
    if (s.ue4_version != 522 || s.licensee_version || (s.package_flags & 0x80002200u) || exp.template_index || exp.super_index ||
        block.control_ext || ordinal > block.props.size()) return false;
    if (!scope.root) return rig_cache(pkg, exp, block, name, ordinal, restoring, field);
    const auto& root = *scope.root;
    if (!scope.container || root.array_index || scope.container->array_index || root.opaque_value) return false;
    if (exp.object_flags & 0x10u) return hit_reference(pkg, scope, block, name, ordinal, restoring, field);
    if (root.flags || scope.container->flags || exp.class_index >= 0 || (exp.object_flags & 0x60u)) return false;
    const auto cls = reflected_class_path(pkg, exp.class_index);
    const auto& tag = *scope.container;
    const auto version = s.ue5_version;
    const auto count = block.props.size() + size_t(restoring);
    if (name == "Function" && version == 1006 && cls == "/Script/AnimGraph.AnimBlueprintExtension_Base" &&
        root.name == "Subsystem" && root.type_display == "StructProperty(AnimSubsystem_Base)" &&
        tag.name == "ExposedValueHandlers" && tag.type_display == "ArrayProperty(StructProperty)" &&
        scope.structure == "/Script/Engine.ExposedValueHandler" && count == 3 && ordinal == 1 &&
        block.props.front().name == "CopyRecords" && block.props.back().name == "BoundFunction") {
        const auto* records = find(block, "CopyRecords", "ArrayProperty(StructProperty)");
        return records && records->raw_value.size() == 53 && std::ranges::all_of(std::span(records->raw_value).first(4), [](u8 b) { return !b; }) &&
               symbol(pkg, find(block, "BoundFunction", "NameProperty"), "None");
    }
    if (name == "InstanceStruct" && version == 1013 && scope.structure == "/Script/StateTreeModule.StateTreePropertyPathSegment" &&
        tag.name == "Segments" && tag.type_display == "ArrayProperty(StructProperty(StateTreePropertyPathSegment(/Script/StateTreeModule)))" &&
        count == 3 && ordinal == 2 && block.props[0].name == "Name" && block.props[1].name == "ArrayIndex") {
        const bool runtime = cls == "/Script/AvalancheTransition.AvaTransitionTree" && root.name == "PropertyBindings" &&
                             root.type_display == "StructProperty(StateTreePropertyBindings(/Script/StateTreeModule))";
        const bool editor = cls == "/Script/AvalancheTransitionEditor.AvaTransitionTreeEditorData" && root.name == "EditorBindings" &&
                            root.type_display == "StructProperty(StateTreeEditorPropertyBindings(/Script/StateTreeEditorModule))";
        const auto* current = pkg.reflection->find_property("/Script/PropertyBindingUtils.PropertyBindingPathSegment", name);
        const auto* index = find(block, "ArrayIndex", "IntProperty");
        return (runtime || editor) && declared(current, name, "ObjectProperty", "/Script/CoreUObject.Struct") &&
               find(block, "Name", "NameProperty") && index && index->raw_value == std::vector<u8>(4, 255);
    }
    if (name == "InstancedViewModel" && (version == 1011 || version == 1017) && cls == "/Script/ModelViewViewModelBlueprint.MVVMBlueprintView" &&
        scope.structure == "/Script/ModelViewViewModelBlueprint.MVVMBlueprintViewModelContext" && &tag == &root &&
        root.name == "AvailableViewModels" && root.type_display == (version == 1011 ? "ArrayProperty(StructProperty)" :
        "ArrayProperty(StructProperty(MVVMBlueprintViewModelContext(/Script/ModelViewViewModelBlueprint)))") && ordinal == 7 && count > 8 &&
        block.props[6].name == "Resolver" && block.props[ordinal + !restoring].name == "bCreateSetterFunction" &&
        declared(field, name, "ObjectProperty", "/Script/ModelViewViewModelBlueprint.MVVMBlueprintInstancedViewModelBase")) {
        return resolver_context(pkg, exp, block, restoring);
    }
    if (cls == "/Script/MovieSceneTracks.MovieSceneEventTriggerSection" && root.name == "EventChannel") {
        if (version == 1010 && root.type_display == "StructProperty(MovieSceneEventChannel)") {
            if (name == "Function" && scope.structure == "/Script/MovieSceneTracks.MovieSceneEventPtrs" && tag.name == "Ptrs")
                return count == 2 && ordinal == 0 && tag.type_display == "StructProperty(MovieSceneEventPtrs)" &&
                       declared(field, name, "ObjectProperty", "/Script/CoreUObject.Function") &&
                       zero(find(block, "BoundObjectProperty", "FieldPathProperty"), 8);
            if (name == "WeakEndpoint" && scope.structure == "/Script/MovieSceneTracks.MovieSceneEvent" && tag.name == "KeyValues" &&
                count == 4 && ordinal == 3 && declared(field, name, "WeakObjectProperty", "/Script/CoreUObject.Object") &&
                zero(find(block, "PayloadVariables", "MapProperty(NameProperty, StructProperty)"), 8)) {
                const auto* pointers = find(block, "Ptrs", "StructProperty(MovieSceneEventPtrs)");
                Block data;
                std::string error;
                return pointers && read_fields(pkg, pointers->raw_value, data, error) && data.bytes_consumed == pointers->raw_value.size() &&
                       data.props.size() == 2 && zero(find(data, "Function", "ObjectProperty"), 4) &&
                       zero(find(data, "BoundObjectProperty", "FieldPathProperty"), 8);
            }
        }
        if (version == 1017 && name == "BoundObjectPinName" && scope.structure == "/Script/MovieSceneTracks.MovieSceneEvent" &&
            tag.name == "KeyValues" && count == 4 && ordinal == 2 && declared(field, name, "NameProperty", "") &&
            root.type_display == "StructProperty(MovieSceneEventChannel(/Script/MovieSceneTracks))" &&
            block.props.back().name == "WeakEndpoint") {
            const auto* pointers = find(block, "Ptrs", "StructProperty(MovieSceneEventPtrs(/Script/MovieSceneTracks))");
            Block data;
            std::string error;
            spec.type_nodes = {{"NameProperty", 0}};
            spec.payload.clear();
            return pointers && read_fields(pkg, pointers->raw_value, data, error) && data.bytes_consumed == pointers->raw_value.size() &&
                   data.props.size() == 2 && zero(find(data, "BoundObjectProperty", "FieldPathProperty"), 8) &&
                   encode_fname_bytes(pkg, "None", spec.payload, error);
        }
    }
    if (scope.structure == "/Script/MovieScene.MovieSceneDynamicBinding" && tag.name == "DynamicBinding") {
        const bool scene = version == 1010 && cls == "/Script/MovieScene.MovieScene" && root.name == "Possessables" &&
                           root.type_display == "ArrayProperty(StructProperty)" && tag.type_display == "StructProperty(MovieSceneDynamicBinding)";
        const bool widget = version == 1013 && cls == "/Script/UMG.WidgetAnimation" && root.name == "AnimationBindings" &&
                            root.type_display == "ArrayProperty(StructProperty(WidgetAnimationBinding(/Script/UMG)))" &&
                            tag.type_display == "StructProperty(MovieSceneDynamicBinding(/Script/MovieScene))";
        if ((!scene && !widget) || count != 5 || !zero(find(block, "PayloadVariables", scene ? "MapProperty(NameProperty, StructProperty)" :
                "MapProperty(NameProperty, StructProperty(MovieSceneDynamicBindingPayloadVariable(/Script/MovieScene)))"), 8) ||
            (name != "Function" && !zero(find(block, "Function", "ObjectProperty"), 4)) ||
            (name != "WeakEndpoint" && !zero(find(block, "WeakEndpoint", "ObjectProperty"), 4)) ||
            !symbol(pkg, find(block, "ResolveParamsPinName", "NameProperty"), "None")) return false;
        if (name == "Function" || name == "WeakEndpoint") {
            if (!zero(find(block, "ResolveParamsProperty", "FieldPathProperty"), 8)) return false;
            return name == "Function" ? !ordinal && declared(field, name, "ObjectProperty", "/Script/CoreUObject.Function") :
                                       ordinal == 4 && declared(field, name, "WeakObjectProperty", "/Script/CoreUObject.Object");
        }
        if (name != "ResolveParamsProperty") return false;
    } else if (name == "BoundObjectProperty" && count == 2 && scope.structure == "/Script/MovieSceneTracks.MovieSceneEventPtrs" &&
               cls == "/Script/MovieSceneTracks.MovieSceneEventTriggerSection" && root.name == "EventChannel" && tag.name == "Ptrs") {
        if (version == 1010) {
            if (root.type_display != "StructProperty(MovieSceneEventChannel)" || tag.type_display != "StructProperty(MovieSceneEventPtrs)") return false;
        } else if (version != 1017 || root.type_display != "StructProperty(MovieSceneEventChannel(/Script/MovieSceneTracks))" ||
                   tag.type_display != "StructProperty(MovieSceneEventPtrs(/Script/MovieSceneTracks))") return false;
    } else return false;
    const auto* fn = find(block, "Function", "ObjectProperty");
    if (!declared(field, name, "FieldPathProperty", "") || ordinal != 1 || !fn || fn != &block.props.front() || fn->raw_value.size() != 4) return false;
    spec.type_nodes = {{"FieldPathProperty", 0}};
    spec.payload.resize(8);
    return true;
}

}
