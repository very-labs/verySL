#include "instanced_struct.hpp"
#include "field_codec.hpp"
#include "asset_names.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {
namespace {

constexpr auto version_guid = "E21E1CAAAF47425E89BF6AD44C44A8BB";
constexpr u32 cooked = 0x200, unversioned = 0x2000, filter_editor_only = 0x80000000;
constexpr std::string_view metadata = "/Script/DataHierarchyEditor.DataHierarchyElementMetaData";
constexpr std::string_view section = "/Script/DataHierarchyEditor.DataHierarchyElementMetaData_SectionAssociation";
constexpr std::string_view mesh = "/Script/MeshPartitionEditor.StaticMeshTransformer";
constexpr std::string_view sun = "/Script/DaySequence.SunPositionSequence";
constexpr std::string_view defaults[] = {
    metadata,
    "/Script/Mover.LayeredMove_MultiJump",
    "/Script/DaySequence.SunAngleSequence",
    "/Script/IKRig.IKRigBodyMoverSolver"
};
constexpr std::string_view tagged_types[] = {
    section, mesh, sun,
    "/Script/MeshPartitionEditor.CollisionTransformer",
    "/Script/UAF.UAFRigVMComponent",
    "/Script/UAF.AnimNextSkeletalMeshComponentReferenceComponent",
    "/Script/UAFAnimGraph.AnimNextModuleInjectionComponent",
    "/Script/Mover.LayeredMove_LinearVelocity",
    "/Script/IKRig.IKRetargetPelvisMotionOp",
    "/Script/IKRig.IKRetargetFKChainsOp",
    "/Script/IKRig.IKRetargetIKChainsOp",
    "/Script/IKRig.IKRetargetStrideWarpingOp",
    "/Script/IKRig.IKRetargetSpeedPlantingOp",
    "/Script/IKRig.IKRetargetRunIKRigOp",
    "/Script/IKRig.IKRetargetAlignPoleVectorOp",
    "/Script/IKRig.IKRetargetCurveRemapOp",
    "/Script/IKRig.IKRigFullBodyIKSolver"
};

std::string import_path(const PackageData& pkg, i32 ref, std::string_view kind) {
    if (ref >= 0 || size_t(-(ref + 1)) >= pkg.imports.size()) return {};
    const auto& type = pkg.imports[-(ref + 1)];
    if (type.is_optional || type.class_package != "/Script/CoreUObject" || type.class_name != kind || type.outer_index >= 0 ||
        size_t(-(type.outer_index + 1)) >= pkg.imports.size()) return {};
    const auto& module = pkg.imports[-(type.outer_index + 1)];
    if (module.is_optional || module.class_package != "/Script/CoreUObject" || module.class_name != "Package" || module.outer_index ||
        !module.object_name.starts_with("/Script/") || module.object_name.find('.') != std::string::npos) return {};
    return module.object_name + "." + type.object_name;
}

i32 integer(const u8* ptr) {
    static_assert(std::endian::native == std::endian::little);
    i32 value;
    std::memcpy(&value, ptr, sizeof(value));
    return value;
}

bool valid_section(const PackageData& pkg, const TaggedPropertyBlock& block) {
    if (block.props.empty()) return true;
    const auto& p = block.props.front();
    if (block.props.size() != 1 || p.name != "Section" || p.type_display != "ObjectProperty" ||
        p.array_index || (p.flags & ~8u) || p.raw_value.size() != 4) return false;
    const auto index = integer(p.raw_value.data());
    if (!index) return true;
    if (index < 0 || size_t(index) > pkg.exports.size()) return false;
    const auto cls = import_path(pkg, pkg.exports[index - 1].class_index, "Class");
    return cls == "/Script/DataHierarchyEditor.HierarchySection" || cls == "/Script/UserAssetTagsEditor.TaggedAssetBrowserSection";
}

u32 fields_value(const Model& m, u32 value_id, i32 index, std::string_view path) {
    if (!value_id || value_id >= m.values.size()) return 0;
    const auto& root = m.values[value_id];
    if (root.kind != ValueKind::Container || !root.payload || root.payload >= m.containers.size() ||
        m.containers[root.payload].kind != ContainerKind::Brace) return 0;
    const auto entries = m.container_entries(u32(root.payload));
    if (entries.size() != 3) return 0;
    constexpr std::string_view keys[] = {"ScriptStruct", "Type", "Fields"};
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i] || entries[i] >= m.entries.size()) return 0;
        const auto& e = m.entries[entries[i]];
        if (!e.head || e.head >= m.refs.size() || m.format_ref(e.head) != keys[i] || e.params || e.mounts_cnt ||
            e.typeargs_cnt || !e.tail || e.tail >= m.tails.size()) return 0;
        const auto& t = m.tails[e.tail];
        if (t.kind != TailKind::Bind || !t.a || t.a >= m.values.size()) return 0;
        const auto& value = m.values[t.a];
        if (!i && (value.kind != ValueKind::Int || std::bit_cast<i64>(value.payload) != index)) return 0;
        if (i == 1 && (value.kind != ValueKind::String || value.payload >= m.strings.size() ||
                       m.str(u32(value.payload)) != path)) return 0;
        if (i == 2) return t.a;
    }
    return 0;
}

bool instance_id(const Model& m, u32 id, i32& ref) {
    if (!id || id >= m.values.size()) return false;
    const auto& row = m.values[id];
    if (row.kind != ValueKind::Container || !row.payload || row.payload >= m.containers.size() ||
        m.containers[row.payload].kind != ContainerKind::Brace) return false;
    const auto body = m.container_entries(u32(row.payload));
    if (body.size() != 3 || !body.front() || body.front() >= m.entries.size()) return false;
    const auto tail = m.entries[body.front()].tail;
    if (!tail || tail >= m.tails.size() || m.tails[tail].kind != TailKind::Bind) return false;
    const auto index = m.tails[tail].a;
    if (!index || index >= m.values.size() || m.values[index].kind != ValueKind::Int) return false;
    const auto n = std::bit_cast<i64>(m.values[index].payload);
    if (n >= 0 || n < std::numeric_limits<i32>::min()) return false;
    ref = i32(n);
    return true;
}

u32 bare_item(const Model& m, u32 entry) {
    if (!entry || entry >= m.entries.size()) return 0;
    const auto& item = m.entries[entry];
    if (item.head || item.params || item.mounts_cnt || item.typeargs_cnt || !item.tail || item.tail >= m.tails.size() ||
        m.tails[item.tail].kind != TailKind::Bare) return 0;
    return m.value_of_entry(entry);
}

std::string_view instance_base(std::string_view owner, std::string_view field) {
    if (owner == "/Script/ChaosMover.ChaosLayeredMoveSource" && field == "LayeredMove") return "/Script/Mover.LayeredMoveBase";
    if (owner == "/Script/DaySequence.DaySequenceCollectionAsset" && field == "ProceduralDaySequences") return "/Script/DaySequence.ProceduralDaySequence";
    if (owner == "/Script/IKRig.IKRigDefinition" && field == "SolverStack") return "/Script/IKRig.IKRigSolverBase";
    if (owner == "/Script/MeshPartition.TransformerPipeline" && field == "Transformers") return "/Script/MeshPartition.Transformer";
    return {};
}

u32 metadata_value(const Model& model, u32 pair, u32& key) {
    if (!pair || pair >= model.values.size()) return 0;
    const auto& value = model.values[pair];
    if (value.kind != ValueKind::Container || !value.payload || value.payload >= model.containers.size() ||
        model.containers[value.payload].kind != ContainerKind::Brace) return 0;
    const auto entries = model.container_entries(u32(value.payload));
    if (entries.size() != 2) return 0;
    auto member = [&](u32 id, std::string_view name) -> u32 {
        if (!id || id >= model.entries.size()) return 0;
        const auto& e = model.entries[id];
        if (!e.head || e.head >= model.refs.size() || model.format_ref(e.head) != name || e.params || e.mounts_cnt ||
            e.typeargs_cnt || !e.tail || e.tail >= model.tails.size() || model.tails[e.tail].kind != TailKind::Bind) return 0;
        const auto v = model.value_of_entry(id);
        return v < model.values.size() ? v : 0;
    };
    key = member(entries[0], "key");
    return key ? member(entries[1], "val") : 0;
}

}

bool instanced_struct(const PackageData& pkg, std::span<const u8> bytes, size_t& pos, const Model* model, u32 value_id,
                      std::string& text, std::vector<u8>& encoded, int depth, ReferenceProjection* refs, const TagVisitor* visit,
                      EditContext context) {
    const auto& summary = pkg.summary;
    if (depth < 0 || depth >= 16 || pos > bytes.size() || bytes.size() - pos < 8 || summary.ue4_version != 522 ||
        summary.ue5_version < 1013 || summary.ue5_version > 1018 || summary.find_custom_version(version_guid) != 0 ||
        (summary.package_flags & (cooked | unversioned | filter_editor_only))) return false;
    const i32 index = integer(bytes.data() + pos), size = integer(bytes.data() + pos + 4);
    if (size < 8 || size_t(size) > bytes.size() - pos - 8) return false;
    const auto path = import_path(pkg, index, "ScriptStruct");
    if (std::ranges::find(tagged_types, path) == std::end(tagged_types) &&
        (size != 8 || std::ranges::find(defaults, path) == std::end(defaults))) return false;
    const auto payload = bytes.subspan(pos + 8, size);
    TaggedPropertyBlock block;
    std::string error, fields;
    std::vector<u8> result;
    if (!read_fields(pkg, payload, block, error) || block.bytes_consumed != payload.size() ||
        (path == section && !valid_section(pkg, block)) ||
        !instanced_fields(pkg, payload, nullptr, 0, fields, result, depth + 1, model ? nullptr : refs)) return false;
    if (model) {
        const auto id = fields_value(*model, value_id, index, path);
        TaggedPropertyBlock verified;
        if (!id || !instanced_fields(pkg, payload, model, id, fields, result, depth + 1, nullptr, visit, context, path) ||
            result.size() != payload.size() || !read_fields(pkg, result, verified, error) ||
            verified.bytes_consumed != result.size() || verified.props.size() != block.props.size() ||
            (path == section && !valid_section(pkg, verified))) return false;
        encoded.insert(encoded.end(), bytes.begin() + pos, bytes.begin() + pos + 8);
        encoded.insert(encoded.end(), result.begin(), result.end());
    } else {
        const auto type = refs ? refs->render(index) : std::to_string(index);
        if (type.empty()) return false;
        text += "{ ScriptStruct = " + type + ", Type = " + quote(path) + ", Fields = " + fields + " }";
    }
    pos += 8 + size_t(size);
    return true;
}

bool reset_instance(const PackageData& pkg, const TaggedProperty& p, const Model& model, u32 id, std::vector<u8>& out,
                    EditContext context) {
    const auto* decl = context.declaration;
    if (!context.allow_keys || !context.owner || !pkg.reflection || !decl || decl->name != p.name || decl->array_dim != 1 ||
        p.flags != 8 || p.array_index || p.is_legacy_tag || p.is_layout_selector() || !p.reflected_type.empty() ||
        p.opaque_value || p.has_opaque_children || !id || id >= model.values.size()) return false;
    const auto owner = import_path(pkg, context.owner->class_index, "Class");
    const bool association = p.name == "MetaData" && pkg.reflection->is_a(owner, "/Script/DataHierarchyEditor.HierarchyElement");
    const auto base = association ? metadata : instance_base(owner, p.name);
    if (base.empty()) return false;
    const bool array = p.name != "LayeredMove";
    const std::span<const u8> raw(p.raw_value);
    size_t pos = 0;
    u32 key = 0;
    if (array) {
        if (association) {
            if (decl->kind != "MapProperty" || !decl->key || decl->key->kind != "ObjectProperty" ||
                decl->key->target != "/Script/CoreUObject.Struct" || !decl->value || raw.size() < 20 || integer(raw.data()) ||
                integer(raw.data() + 4) != 1 || integer(raw.data() + 8) != integer(raw.data() + 12) ||
                p.type_display != "MapProperty(ObjectProperty, StructProperty(InstancedStruct(/Script/CoreUObject)))") return false;
            decl = decl->value.get();
            pos = 12;
        } else {
            if (decl->kind != "ArrayProperty" || !decl->element || raw.size() < 4 || integer(raw.data()) != 1 ||
                p.type_display != "ArrayProperty(StructProperty(InstancedStruct(/Script/CoreUObject)))") return false;
            decl = decl->element.get();
            pos = 4;
        }
        const auto& list = model.values[id];
        if (list.kind != ValueKind::Container || !list.payload || list.payload >= model.containers.size() ||
            model.containers[list.payload].kind != ContainerKind::Bracket) return false;
        const auto entries = model.container_entries(u32(list.payload));
        if (entries.size() != 1) return false;
        id = bare_item(model, entries.front());
        if (association) id = metadata_value(model, id, key);
    } else if (p.type_display != "StructProperty(InstancedStruct(/Script/CoreUObject))") return false;
    if (decl->kind != "StructProperty" || decl->target != "/Script/CoreUObject.InstancedStruct") return false;
    const auto start = pos;
    std::string text;
    std::vector<u8> payload;
    i32 index;
    if (!instance_id(model, id, index) || !instanced_struct(pkg, raw, pos, nullptr, 0, text, payload, 1) || pos != raw.size()) return false;
    const auto old = integer(raw.data() + start);
    const auto from = import_path(pkg, old, "ScriptStruct"), to = import_path(pkg, index, "ScriptStruct");
    if (from == to) return false;
    if (association) {
        const auto& entry = model.values[key];
        if (from != (context.restoring ? metadata : section) || to != (context.restoring ? section : metadata) ||
            entry.kind != ValueKind::String || entry.payload >= model.strings.size() ||
            quote(model.str(u32(entry.payload))) != object_ref(pkg, index)) return false;
    }
    for (const auto& path : {from, to}) {
        const auto* type = pkg.reflection->find_type(path);
        if (!type || type->path != path || type->kind != "Struct" || !pkg.reflection->is_a(path, base)) return false;
    }
    const auto fields = fields_value(model, id, index, to);
    if (!fields) return false;
    if (!context.restoring) {
        auto parsed = text::parse_text("package /instance\nValue = " + text + "\n");
        const auto& m = parsed.model;
        if (parsed.diags.has_errors() || m.root_entries.size() != 1 ||
            !rebuild_instance_fields(pkg, from, m, fields_value(m, m.value_of_entry(m.root_entries.front()), old, from), payload) ||
            !std::ranges::equal(raw.subspan(start + 8), payload)) return false;
    }
    if (!rebuild_instance_fields(pkg, to, model, fields, payload) || (!context.restoring && payload.size() != 8) ||
        payload.size() > size_t(std::numeric_limits<i32>::max())) return false;
    std::vector<u8> result(raw.begin(), raw.begin() + start);
    if (association) std::memcpy(result.data() + 8, &index, 4);
    const auto size = i32(payload.size());
    result.resize(start + 8);
    std::memcpy(result.data() + start, &index, 4);
    std::memcpy(result.data() + start + 4, &size, 4);
    result.insert(result.end(), payload.begin(), payload.end());
    pos = start;
    std::vector<u8> check;
    if (!instanced_struct(pkg, result, pos, &model, id, text, check, 1) || pos != result.size() ||
        !std::ranges::equal(std::span(result).subspan(start), check)) return false;
    out.swap(result);
    return true;
}

bool reorder_instances(const PackageData& pkg, const TaggedProperty& p, const Model& model, u32 id, std::vector<u8>& out,
                       EditContext context) {
    const auto* declaration = context.declaration;
    if (!context.allow_keys || !context.owner || !pkg.reflection || !declaration || declaration->name != p.name ||
        declaration->kind != "ArrayProperty" || !declaration->element || declaration->element->kind != "StructProperty" ||
        declaration->element->target != "/Script/CoreUObject.InstancedStruct" || !p.reflected_type.empty() ||
        p.type_display != "ArrayProperty(StructProperty(InstancedStruct(/Script/CoreUObject)))" || p.is_layout_selector() ||
        p.opaque_value || p.has_opaque_children || p.array_index || p.flags != 8 || p.is_legacy_tag || p.raw_value.size() < 4 ||
        !id || id >= model.values.size()) return false;
    const bool retarget = p.name == "RetargetOps";
    const auto base = retarget ? "/Script/IKRig.IKRetargetOpBase" : "/Script/UAF.UAFAssetInstanceComponent";
    const auto owner = import_path(pkg, context.owner->class_index, "Class");
    if (retarget ? owner != "/Script/IKRig.IKRetargeter" : p.name != "Components" ||
        (owner != "/Script/UAF.UAFSystem" && owner != "/Script/UAFUncookedOnly.UAFSystem_EditorData")) return false;
    const auto& list = model.values[id];
    if (list.kind != ValueKind::Container || !list.payload || list.payload >= model.containers.size() ||
        model.containers[list.payload].kind != ContainerKind::Bracket) return false;
    const auto entries = model.container_entries(u32(list.payload));
    const std::span<const u8> raw(p.raw_value);
    if (entries.size() < 2 || entries.size() > 256 || integer(raw.data()) != i32(entries.size())) return false;
    std::map<i32, std::span<const u8>> records;
    size_t pos = 4;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (raw.size() - pos < 8) return false;
        const auto ref = integer(raw.data() + pos), size = integer(raw.data() + pos + 4);
        const auto path = import_path(pkg, ref, "ScriptStruct");
        const auto* type = pkg.reflection->find_type(path);
        if (!type || type->path != path || type->kind != "Struct" || !pkg.reflection->is_a(path, base) ||
            size < 8 || size_t(size) > raw.size() - pos - 8 || !records.emplace(ref, raw.subspan(pos, 8 + size_t(size))).second) return false;
        pos += 8 + size_t(size);
    }
    if (pos != raw.size()) return false;
    std::vector<u8> result(raw.begin(), raw.begin() + 4);
    std::set<std::string> unique;
    std::string pending;
    for (auto entry : entries) {
        const auto value = bare_item(model, entry);
        i32 ref;
        if (!instance_id(model, value, ref)) return false;
        const auto it = records.find(ref);
        if (it == records.end()) return false;
        size_t used = 0;
        std::string text;
        const auto start = result.size();
        if (!instanced_struct(pkg, it->second, used, &model, value, text, result, 1) || used != it->second.size() ||
            !std::ranges::equal(it->second, std::span(result).subspan(start))) return false;
        if (retarget) {
            const auto fields = fields_value(model, value, ref, import_path(pkg, ref, "ScriptStruct"));
            if (!fields || model.values[fields].kind != ValueKind::Container || model.values[fields].payload >= model.containers.size()) return false;
            std::string name, parent;
            for (auto key : model.container_entries(u32(model.values[fields].payload))) {
                const auto head = model.ref_simple_name(model.entries[key].head);
                if (head != "Name" && head != "ParentOpName") continue;
                const auto& v = model.values[model.value_of_entry(key)];
                if (v.kind != ValueKind::String || v.payload >= model.strings.size()) return false;
                (head == "Name" ? name : parent) = detail::asset::folded(model.str(u32(v.payload)));
            }
            if (name.empty() || name == "none" || parent.empty() || !unique.insert(name).second) return false;
            if (parent == "none") {
                if (!pending.empty() && pending != name) return false;
                pending.clear();
            } else {
                if ((!pending.empty() && parent != pending) || unique.contains(parent)) return false;
                pending = parent;
            }
        }
        records.erase(it);
    }
    if (!pending.empty() || !records.empty() || result == p.raw_value) return false;
    out.swap(result);
    return true;
}

}
