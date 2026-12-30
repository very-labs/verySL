#include "layout_edit.hpp"
#include "package/asset_names.hpp"
#include "package/field_codec.hpp"
#include "package/local_export.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/physics_codec.hpp"
#include "vsl/ext/ue_asset/table_codec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::detail {
namespace {

using Bytes = std::span<const u8>;
constexpr std::string_view permutation = "bHasStaticPermutationResource";

const TaggedProperty* unique_tag(const TaggedPropertyBlock& block, std::string_view name) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : block.props) {
        if (p.name != name) continue;
        if (result || p.array_index || p.type_nodes.empty() || p.opaque_value || p.has_opaque_children ||
            (p.flags & 0x20) || !p.prop_guid.empty() || p.value_offset > block.bytes_consumed ||
            p.value_size > block.bytes_consumed - p.value_offset) return nullptr;
        result = &p;
    }
    return result;
}

bool material(const PackageData& pkg, const ExportEntry& exp, const TaggedProperty& p, Bytes tail,
              const FieldEdit& edit, ExportRewrite& plan) {
    const auto& s = pkg.summary;
    const auto owner = field_detail::reflected_class_path(pkg, exp.class_index);
    if ((owner != "/Script/Engine.MaterialInstanceConstant" && owner != "/Script/Landscape.LandscapeMaterialInstanceConstant") ||
        s.ue4_version != 522 || s.ue5_version < 1012 || s.find_custom_version("UE5ReleaseStream") < 14 ||
        s.find_custom_version("UE5MainStream") < 36 || s.find_custom_version("RenderingObject") < 21 ||
        p.is_legacy_tag || p.type_display != "BoolProperty" || p.value_size != 1 || p.flags != (p.bool_val ? 16 : 0) ||
        !skip_object_guid(tail) || tail.size() != (p.bool_val ? 12 : 8) || std::ranges::any_of(tail, [](u8 v) { return v != 0; }))
        return false;
    const auto& m = edit.values;
    const auto& v = m.values[edit.value_id];
    if (v.kind != ValueKind::Ref || !v.payload || v.payload >= m.refs.size() ||
        m.format_ref(u32(v.payload)) != (p.bool_val ? "false" : "true")) return false;
    plan.bytes[p.value_offset] ^= 0x10;
    plan.bytes.resize(exp.raw_tail.size() - tail.size() + (p.bool_val ? 8 : 12), 0);
    return true;
}

std::string row_type(const PackageData& pkg, i32 index) {
    if (!pkg.reflection || index >= 0 || size_t(-i64(index)) > pkg.imports.size()) return {};
    const auto& type = pkg.imports[-(index + 1)];
    if (type.is_optional || type.class_package != "/Script/CoreUObject" || type.class_name != "ScriptStruct" ||
        type.outer_index >= 0 || size_t(-i64(type.outer_index)) > pkg.imports.size()) return {};
    const auto& module = pkg.imports[-(type.outer_index + 1)];
    if (module.is_optional || module.outer_index || module.class_package != "/Script/CoreUObject" ||
        module.class_name != "Package" || !module.object_name.starts_with("/Script/")) return {};
    const auto path = module.object_name + '.' + type.object_name;
    const auto* decl = pkg.reflection->find_type(path);
    constexpr auto base = "/Script/Engine.TableRowBase";
    return decl && decl->kind == "Struct" && decl->path == path && path != base && pkg.reflection->is_a(path, base) ? path : std::string{};
}

bool row_path_value(const Model& m, u32 id, std::string& path) {
    const auto& v = m.values[id];
    if (v.kind != ValueKind::Container || !v.payload || v.payload >= m.containers.size() ||
        m.containers[v.payload].kind != ContainerKind::Brace) return false;
    const auto entries = m.container_entries(u32(v.payload));
    if (entries.size() != 2) return false;
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto entry = entries[i];
        if (!entry || entry >= m.entries.size()) return false;
        const auto& e = m.entries[entry];
        if (!e.head || e.head >= m.refs.size() || m.format_ref(e.head) != (i == 0 ? "PackageName" : "AssetName") ||
            e.params || e.mounts_cnt || e.typeargs_cnt || !e.tail || e.tail >= m.tails.size() || m.tails[e.tail].kind != TailKind::Bind) return false;
        const auto value = m.value_of_entry(entry);
        if (!value || value >= m.values.size() || m.values[value].kind != ValueKind::String) return false;
        const auto name = m.str(u32(m.values[value].payload));
        if (name.empty() || name.find('.') != name.npos) return false;
        if (!path.empty()) path += '.';
        path += name;
    }
    return true;
}

bool table(const PackageData& pkg, const ExportEntry& exp, const TaggedPropertyBlock& block, const FieldEdit& edit,
           ExportRewrite& plan) {
    if (exp.outer_index || field_detail::reflected_class_path(pkg, exp.class_index) != "/Script/Engine.DataTable" ||
        std::ranges::any_of(block.props, [](const auto& p) { return p.name == "RowStructName" || p.name == "RowStructName_DEPRECATED"; }))
        return false;
    const auto* ref = unique_tag(block, "RowStruct");
    const auto* path = unique_tag(block, "RowStructPathName");
    const auto* rd = field_detail::property_declaration(pkg, exp, "RowStruct", 0);
    const auto* pd = field_detail::property_declaration(pkg, exp, "RowStructPathName", 0);
    if (!ref || !path || !rd || !pd || rd->kind != "ObjectProperty" || rd->target != "/Script/CoreUObject.ScriptStruct" ||
        pd->kind != "StructProperty" || pd->target != "/Script/CoreUObject.TopLevelAssetPath" || ref->flags || path->flags ||
        ref->type_display != "ObjectProperty" || ref->value_size != 4 || path->is_legacy_tag != ref->is_legacy_tag ||
        path->type_display != (path->is_legacy_tag ? "StructProperty(TopLevelAssetPath)" : "StructProperty(TopLevelAssetPath(/Script/CoreUObject))"))
        return false;
    DataTablePage page;
    TaggedPropertyBlock names;
    std::string error;
    if (!read_data_table_page(pkg, exp, 0, 0, page, error) || !decode_struct_fields(pkg, path->raw_value, names, error) ||
        names.bytes_consumed != path->value_size || names.props.size() != 2 || names.props[0].name != "PackageName" ||
        names.props[1].name != "AssetName") return false;
    const auto old = row_type(pkg, page.row_struct_index);
    if (old.empty()) return false;
    constexpr std::string_view empty = "None.None";
    const auto& m = edit.values;
    const auto& v = m.values[edit.value_id];
    std::string next;
    const bool object = edit.path == "RowStruct";
    if (object ? v.kind != ValueKind::String : !row_path_value(m, edit.value_id, next)) return false;
    i32 to = 0;
    if (next == empty) to = page.row_struct_index;
    else for (size_t i = 0; i < pkg.imports.size(); ++i) {
        const auto idx = -i32(i + 1);
        if (pkg.imports[i].class_name != "ScriptStruct") continue;
        if (object ? field_detail::quote(m.str(u32(v.payload))) != field_detail::object_ref(pkg, idx) :
                     asset_object_path(pkg, idx) != next) continue;
        if (to) return false;
        to = idx;
    }
    const auto target = row_type(pkg, to);
    if (target.empty()) return false;
    if (object) next = target;
    const bool change_type = page.row_struct_index != to;
    if (change_type && (page.total_rows || target == old || path->is_legacy_tag || next != target)) return false;
    if (!change_type && (object || (next != old && next != empty))) return false;
    const auto expected = !change_type && next == old ? empty : std::string_view(old);
    auto part = [](std::string_view s, bool first) { return first ? s.substr(0, s.find('.')) : s.substr(s.find('.') + 1); };
    for (const auto& name : names.props) {
        const bool first = name.name == "PackageName";
        std::vector<u8> bytes;
        if (name.type_display != "NameProperty" || name.array_index || name.flags || name.value_size != 8 ||
            !name.prop_guid.empty() || !encode_fname_bytes(pkg, part(expected, first), bytes, error) || bytes != name.raw_value ||
            !encode_fname_bytes(pkg, part(next, first), bytes, error) || bytes.size() != 8) return false;
        std::memcpy(plan.bytes.data() + path->value_offset + name.value_offset, bytes.data(), 8);
    }
    if (change_type) {
        std::memcpy(plan.bytes.data() + ref->value_offset, &to, 4);
        plan.row_structure = to;
    }
    return true;
}

bool zero(Bytes bytes) {
    return std::ranges::all_of(bytes, [](u8 v) { return v == 0; });
}

bool owned_body(const PackageData& pkg, size_t owner, bool skeletal, i32& id, Bytes& guid) {
    constexpr std::string_view rigid = "/Script/Engine.BodySetup", bone = "/Script/Engine.SkeletalBodySetup";
    id = 0;
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        const auto& exp = pkg.exports[i];
        if (exp.outer_index != i32(owner + 1)) continue;
        const auto name = field_detail::reflected_class_path(pkg, exp.class_index);
        if (name != rigid && name != bone) continue;
        if (id || name != (skeletal ? bone : rigid) || exp.class_index >= 0 || exp.super_index || (exp.object_flags & 0x73))
            return false;
        id = i32(i + 1);
        TaggedPropertyBlock block;
        Bytes tail;
        std::string error;
        const auto& s = pkg.summary;
        const CodecVersionContext ctx{s.ue4_version, s.ue5_version, s.package_flags, s.legacy_file_version, &s.custom_versions, &pkg, {}, &exp};
        if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) || !skip_object_guid(tail) || tail.size() != 20 ||
            !physics_tail_allows_relocation(skeletal ? "SkeletalBodySetup" : "BodySetup", tail, ctx) || zero(tail.first(16))) return false;
        if (skeletal) {
            const auto* name_tag = unique_tag(block, "BoneName");
            if (!name_tag || name_tag->type_display != "NameProperty" || name_tag->vsl_value == "\"None\"" ||
                std::ranges::any_of(block.props, [](const auto& p) { return p.name == "bConsiderForBounds" && !p.bool_val; })) return false;
        }
        guid = tail.first(16);
    }
    return id != 0;
}

bool body_value(const PackageData& pkg, const FieldEdit& edit, u32 id, i32 body) {
    const auto& m = edit.values;
    if (!id || id >= m.values.size()) return false;
    const auto& v = m.values[id];
    if (!body) return v.kind == ValueKind::Null || (v.kind == ValueKind::Ref && v.payload && v.payload < m.refs.size() &&
                                                   m.format_ref(u32(v.payload)) == "null");
    return v.kind == ValueKind::String && field_detail::quote(m.str(u32(v.payload))) == field_detail::object_ref(pkg, body);
}

bool navigation(const PackageData& pkg, const ExportEntry& exp, const TaggedProperty& p, const BootstrapProperty& decl,
                Bytes tail, const FieldEdit& edit, ExportRewrite& plan, std::string& error) {
    if (field_detail::reflected_class_path(pkg, exp.class_index) != "/Script/NavigationSystem.NavCollision" ||
        decl.kind != "ClassProperty" || decl.target != "/Script/NavigationSystem.NavArea" || field_detail::transient_reference(&decl) ||
        p.type_display != "ObjectProperty" || p.flags || p.value_size != 4 || p.raw_value.size() != 4 ||
        !skip_object_guid(tail) || tail.size() != 32 || !std::ranges::equal(tail.last(4), p.raw_value) ||
        !physics_tail_allows_relocation("NavCollision", tail, TailReadResult{}.context(pkg, exp))) return false;
    std::vector<u8> encoded;
    if (!field_detail::encode_edit_value(pkg, p, edit.values, edit.value_id, encoded, error, false, nullptr, {&exp, &decl}) ||
        encoded.size() != 4) return false;
    i32 old, next;
    std::memcpy(&old, p.raw_value.data(), 4);
    std::memcpy(&next, encoded.data(), 4);
    if (!field_detail::compatible_reference(pkg, &decl, "ClassProperty", old) ||
        !field_detail::compatible_reference(pkg, &decl, "ClassProperty", next)) return false;
    std::memcpy(plan.bytes.data() + p.value_offset, encoded.data(), 4);
    std::memcpy(plan.bytes.data() + plan.bytes.size() - 4, encoded.data(), 4);
    return true;
}

bool spline(const PackageData& pkg, const ExportEntry& exp, const TaggedPropertyBlock& block, Bytes tail,
            const FieldEdit& edit, ExportRewrite& plan) {
    if (pkg.summary.ue5_version < 1012 || !skip_object_guid(tail) ||
        field_detail::reflected_class_path(pkg, exp.class_index) != "/Script/Engine.SplineMeshComponent") return false;
    const auto* body = unique_tag(block, "BodySetup"), *guid = unique_tag(block, "CachedMeshBodySetupGuid");
    const auto* gd = field_detail::property_declaration(pkg, exp, "CachedMeshBodySetupGuid", 0);
    const auto* bd = field_detail::property_declaration(pkg, exp, "BodySetup", 0);
    if (!guid || !body || !gd || gd->target != "/Script/CoreUObject.Guid" || !bd || bd->target != "/Script/Engine.BodySetup" ||
        guid->type_display != "StructProperty(Guid(/Script/CoreUObject))" || guid->flags != 8 || guid->value_size != 16 ||
        body->type_display != "ObjectProperty" || body->flags || body->value_size != 4) return false;
    Bytes stored;
    i32 index;
    if (!owned_body(pkg, plan.export_index, false, index, stored) ||
        body->raw_value != encode_object_property_bytes(edit.undo ? 0 : index) ||
        !body_value(pkg, edit, edit.value_id, edit.undo ? index : 0) ||
        (edit.undo ? !zero(guid->raw_value) : !std::ranges::equal(stored, guid->raw_value))) return false;
    const i32 target = edit.undo ? index : 0;
    std::memcpy(plan.bytes.data() + body->value_offset, &target, 4);
    if (edit.undo) std::memcpy(plan.bytes.data() + guid->value_offset, stored.data(), 16);
    else std::memset(plan.bytes.data() + guid->value_offset, 0, 16);
    return true;
}

bool sprite(const PackageData& pkg, const ExportEntry& exp, const TaggedPropertyBlock& block, Bytes tail,
            const FieldEdit& edit, ExportRewrite& plan) {
    constexpr auto domain = "SpriteCollisionDomain", mode = "ESpriteCollisionMode", off = "ESpriteCollisionMode::None";
    const auto& s = pkg.summary;
    if (!pkg.reflection || s.legacy_file_version != -7 || s.ue4_version != 514 || s.ue5_version ||
        s.find_custom_version("11310AED2E554D61AF679AA3C5A1082C") != 17 || exp.outer_index || exp.super_index ||
        exp.template_index || exp.script_end_offset || !skip_object_guid(tail) || !tail.empty() ||
        field_detail::reflected_class_path(pkg, exp.class_index) != "/Script/Paper2D.PaperSprite") return false;
    const auto* prop = field_detail::property_declaration(pkg, exp, domain, 0);
    const auto* type = pkg.reflection->find_type("/Script/Paper2D.ESpriteCollisionMode");
    const auto* body = unique_tag(block, "BodySetup");
    const auto* decl = field_detail::property_declaration(pkg, exp, "BodySetup", 0);
    if (!prop || prop->kind != "ByteProperty" || prop->array_dim != 1 || !type || type->kind != "Enum" || prop->target != type->path ||
        !decl || decl->target != "/Script/Engine.BodySetup" || !body || body->type_display != "ObjectProperty" || body->flags ||
        body->value_size != 4 || !body->is_legacy_tag || std::ranges::count(block.props, domain, &TaggedProperty::name) != (edit.undo ? 1 : 0) ||
        !std::ranges::any_of(type->values, [=](const auto& v) { return v.name == off && v.value == "0" && v.selectable(); })) return false;
    Bytes guid;
    i32 index;
    if (!owned_body(pkg, plan.export_index, false, index, guid) || body->raw_value != encode_object_property_bytes(edit.undo ? 0 : index) ||
        !body_value(pkg, edit, edit.value_id, edit.undo ? index : 0)) return false;
    PackageData expanded;
    expanded.summary = s;
    expanded.names = pkg.names;
    for (const auto* name : {domain, "ByteProperty", mode, off}) {
        const auto key = asset::folded(name);
        const auto count = std::ranges::count_if(pkg.names, [&](const auto& n) { return asset::folded(n) == key; });
        if (count == 1 && std::ranges::find(pkg.names, name) != pkg.names.end()) continue;
        if (count || edit.undo) return false;
        plan.new_names.emplace_back(name);
        expanded.names.emplace_back(name);
    }
    PropertyWriteSpec spec;
    spec.name = domain;
    spec.type_nodes = {{"ByteProperty", 1}, {mode, 0}};
    std::string error;
    std::vector<u8> tag;
    if (!encode_fname_bytes(expanded, off, spec.payload, error) || !encode_tagged_property(expanded, spec, tag, error)) return false;
    const auto end = block.terminator_offset;
    if (end + 8 != block.bytes_consumed || end < body->total_end_offset) return false;
    if (edit.undo) {
        const auto& last = block.props.back();
        if (last.name != domain || last.tag_offset + tag.size() != end || last.total_end_offset != end ||
            !std::ranges::equal(Bytes(plan.bytes).subspan(last.tag_offset, tag.size()), tag)) return false;
        plan.bytes.erase(plan.bytes.begin() + last.tag_offset, plan.bytes.begin() + end);
    } else plan.bytes.insert(plan.bytes.begin() + end, tag.begin(), tag.end());
    const i32 target = edit.undo ? index : 0;
    std::memcpy(plan.bytes.data() + body->value_offset, &target, 4);
    return true;
}

bool physics(const PackageData& pkg, const ExportEntry& exp, const TaggedPropertyBlock& block, Bytes tail,
             const FieldEdit& edit, ExportRewrite& plan) {
    if (exp.outer_index || pkg.summary.ue5_version < 1012 || pkg.summary.find_custom_version("FrameworkObject") < 11 ||
        field_detail::reflected_class_path(pkg, exp.class_index) != "/Script/Engine.PhysicsAsset" || !skip_object_guid(tail) ||
        tail.size() != 4 || !zero(tail) || !exp.script_end_offset ||
        std::ranges::any_of(block.props, [](const auto& p) {
            return p.name != "SkeletalBodySetups" && p.name != "BoundsBodies" && p.name != "EditorBodyFlags" &&
                   p.name != "PreviewSkeletalMesh";
        })) return false;
    const auto& m = edit.values;
    const auto& v = m.values[edit.value_id];
    if (v.kind != ValueKind::Container || !v.payload || v.payload >= m.containers.size() ||
        m.containers[v.payload].kind != ContainerKind::Bracket) return false;
    const auto list = m.container_entries(u32(v.payload));
    Bytes guid;
    i32 index;
    if (!owned_body(pkg, plan.export_index, true, index, guid) || list.size() != (edit.undo ? 1u : 0u)) return false;
    if (edit.undo) {
        const auto id = list.front();
        if (!id || id >= m.entries.size() || m.entries[id].head || m.entries[id].params || m.entries[id].mounts_cnt ||
            m.entries[id].typeargs_cnt || !m.entries[id].tail || m.entries[id].tail >= m.tails.size() ||
            m.tails[m.entries[id].tail].kind != TailKind::Bare || !body_value(pkg, edit, m.value_of_entry(id), index)) return false;
    }
    std::array<const TaggedProperty*, 3> tags{unique_tag(block, "SkeletalBodySetups"), unique_tag(block, "BoundsBodies"),
                                              unique_tag(block, "EditorBodyFlags")};
    for (auto* p : tags) {
        if (!p || p->is_legacy_tag || p->flags || !p->has_size_field || p->size_field_offset + 4 > p->value_offset ||
            p->value_size != (edit.undo ? 4 : 8)) return false;
        const bool bodies = p == tags.front();
        const auto* d = field_detail::property_declaration(pkg, exp, p->name, 0);
        if (!d || d->kind != "ArrayProperty" || !d->element ||
            (bodies ? d->element->kind != "ObjectProperty" || d->element->target != "/Script/Engine.SkeletalBodySetup" :
                      d->element->kind != "IntProperty") ||
            p->type_display != (bodies ? "ArrayProperty(ObjectProperty)" : "ArrayProperty(IntProperty)")) return false;
        const i32 expected[]{edit.undo ? 0 : 1, bodies ? index : 0};
        if (std::memcmp(p->raw_value.data(), expected, p->value_size)) return false;
    }
    std::ranges::sort(tags, [](auto* a, auto* b) { return a->tag_offset > b->tag_offset; });
    for (auto* p : tags) {
        const i32 size = edit.undo ? 8 : 4, count = edit.undo ? 1 : 0;
        std::memcpy(plan.bytes.data() + p->size_field_offset, &size, 4);
        std::memcpy(plan.bytes.data() + p->value_offset, &count, 4);
        const auto entry = plan.bytes.begin() + p->value_offset + 4;
        if (edit.undo) {
            const auto bytes = encode_object_property_bytes(p->name == "SkeletalBodySetups" ? index : 0);
            plan.bytes.insert(entry, bytes.begin(), bytes.end());
        } else plan.bytes.erase(entry, entry + 4);
    }
    plan.update_script_offsets = true;
    plan.script_start_offset = exp.script_start_offset;
    plan.script_end_offset = plan.bytes.size() - (exp.raw_tail.size() - exp.script_end_offset);
    plan.physics_body_count = edit.undo ? 1 : 0;
    return true;
}

}

bool linked_layout(const PackageData& pkg, const ExportEntry& exp, std::string_view name) {
    if (name == "AreaClass") {
        const auto owner = field_detail::reflected_class_path(pkg, exp.class_index);
        return owner.empty() || owner == "/Script/NavigationSystem.NavCollision" || !pkg.reflection->is_a(owner, "/Script/Engine.ShapeComponent");
    }
    return name == permutation || name == "RowStruct" || name == "RowStructPathName" || name == "BodySetup" || name == "SkeletalBodySetups";
}

bool edit_layout(const PackageData& pkg, const TaggedPropertyBlock& block, Bytes tail, const FieldEdit& edit,
                 ExportRewrite& plan, std::string& error) {
    const auto& exp = pkg.exports[plan.export_index];
    const auto* p = unique_tag(block, edit.path);
    const auto* decl = field_detail::property_declaration(pkg, exp, edit.path, 0);
    i32 old_body = 0;
    const bool destruction = edit.path == "BodySetup" && DestructionBody::validate(pkg, plan.export_index, true, old_body);
    if (destruction && !decl) decl = pkg.reflection->find_property("/Script/Engine.SkeletalMesh", "BodySetup");
    if (!p || !decl || decl->array_dim != 1 || edit.expected_type != p->type_nodes.front().name ||
        (decl->kind != edit.expected_type && edit.path != "AreaClass") ||
        edit.layouts || !edit.allow_container_changes || edit.array_index > 0 || !edit.value_id || edit.value_id >= edit.values.values.size() ||
        (edit.ordinal != std::string_view::npos && (edit.ordinal >= block.props.size() || &block.props[edit.ordinal] != p)) ||
        (pkg.summary.package_flags & 0x80002200u) || (exp.object_flags & 0x70u) || exp.class_index >= 0 ||
        size_t(-i64(exp.class_index)) > pkg.imports.size() ||
        pkg.imports[-(exp.class_index + 1)].is_optional || block.control_ext || exp.script_start_offset ||
        exp.raw_tail.size() - tail.size() != block.bytes_consumed || plan.bytes.size() != exp.raw_tail.size()) {
        error = "expected a unique declared layout selector and explicit structural edit: " + std::string(edit.path);
        return false;
    }
    if (p->name == "AreaClass" && navigation(pkg, exp, *p, *decl, tail, edit, plan, error)) return true;
    if (p->name == permutation && material(pkg, exp, *p, tail, edit, plan)) return true;
    if ((p->name == "RowStruct" || p->name == "RowStructPathName") && table(pkg, exp, block, edit, plan)) return true;
    if (destruction && decl->target == "/Script/Engine.BodySetup") {
        const i32 fresh = i32(pkg.exports.size());
        const i32 target = edit.undo ? old_body : fresh;
        if (p->raw_value == encode_object_property_bytes(edit.undo ? fresh : old_body) &&
            body_value(pkg, edit, edit.value_id, target)) {
            std::memcpy(plan.bytes.data() + p->value_offset, &target, 4);
            return true;
        }
    }
    if (p->name == "BodySetup" && (spline(pkg, exp, block, tail, edit, plan) || sprite(pkg, exp, block, tail, edit, plan))) return true;
    if (p->name == "SkeletalBodySetups" && physics(pkg, exp, block, tail, edit, plan)) return true;
    error = "unsupported or inconsistent layout change: " + p->name;
    return false;
}

}
