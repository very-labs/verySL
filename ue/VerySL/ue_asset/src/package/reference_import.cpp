#include "reference_import.hpp"
#include "asset_names.hpp"
#include "bootstrap/reflection_flags.hpp"
#include "field_codec.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::detail {

namespace {

bool symbol(std::string_view name) {
    constexpr std::string_view allowed = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_";
    if (name.empty() || name.size() >= 1024 || name.find_first_not_of(allowed) != name.npos || asset::folded(name) == "none") return false;
    const auto split = name.rfind('_');
    return split == name.npos || split + 1 == name.size() || name.find_first_not_of("0123456789", split + 1) != name.npos;
}

bool package_path(std::string_view name) {
    if (name.size() >= 1024 || !name.starts_with('/') || name.find('/', 1) == name.npos ||
        name.find("//") != name.npos || name.ends_with('/')) return false;
    return name.find_first_not_of("/ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == name.npos;
}

bool same_name(std::string_view a, std::string_view b) {
    return a.size() == b.size() && asset::folded(a) == asset::folded(b);
}

bool identifies_leaf(std::span<const u8> bytes, const PackageData& target, const RealPackageLayout& layout,
                     const ExportEntry& asset, std::string_view package) {
    const auto& s = target.summary;
    if (s.folder_name != "None" || s.licensee_version || (asset.object_flags & 3) != 3 || asset.super_index ||
        std::ranges::count(target.names, package) != 1 || std::ranges::any_of(target.names, [&](const auto& name) {
            return name.starts_with('/') && !name.starts_with("/Script/") && name != package;
        })) return false;
    for (const auto& it : target.imports) {
        if (it.is_optional || it.class_package != "/Script/CoreUObject" || (!it.package_name.empty() && it.package_name != "None")) return false;
        if (it.class_name == "Package") {
            if (it.outer_index || !it.object_name.starts_with("/Script/")) return false;
        } else if (it.class_name != "Class" || it.outer_index >= 0 || size_t(-i64(it.outer_index)) > target.imports.size() ||
                   target.imports[-(it.outer_index + 1)].class_name != "Package") return false;
    }
    for (const auto& other : target.exports) if (&other != &asset && !other.outer_index && (other.object_flags & 1)) return false;
    const auto cls = asset_object_path(target, asset.class_index);
    const bool curve = cls == "/Script/Engine.CurveFloat" && s.ue4_version >= 517 && s.ue4_version <= 520 && !s.ue5_version;
    const bool action = cls == "/Script/EnhancedInput.InputAction" && s.ue4_version == 522 && (s.ue5_version == 1006 || s.ue5_version == 1007);
    if (!curve && !action) return false;
    const std::string_view type = s.ue5_version >= 1007 ? std::string_view(cls) : std::string_view(cls).substr(cls.find('.') + 1);
    return single_asset_registration(bytes, target, layout, size_t(&asset - target.exports.data()), type);
}

bool identifies_skeleton(const PackageData& target, std::string_view package) {
    if (target.summary.folder_name != "None" || target.summary.ue5_version != 1006 ||
        std::ranges::count(target.names, package) != 1) return false;
    const auto leaf = package.substr(package.rfind('/'));
    for (const auto& name : target.names) {
        if (name != package && name.starts_with('/') && name.ends_with(leaf)) return false;
    }
    return std::ranges::none_of(target.imports, [&](const auto& item) {
        return same_name(package, item.object_name) || same_name(package, item.package_name);
    });
}

bool direct_import(const ImportEntry& entry) {
    return !entry.is_optional && (entry.package_name.empty() || entry.package_name == "None");
}

const ExportEntry* public_export(const PackageData& pkg, std::string_view name, i32 outer) {
    const ExportEntry* found = nullptr;
    for (const auto& exp : pkg.exports) {
        if (exp.outer_index != outer || !same_name(exp.object_name, name)) continue;
        if (found || name != exp.object_name || !(exp.object_flags & 1) || (exp.object_flags & 0x50) ||
            exp.raw_tail.empty() || exp.class_index >= 0 || size_t(-i64(exp.class_index)) > pkg.imports.size()) return nullptr;
        const auto& type = pkg.imports[-(exp.class_index + 1)];
        if (!direct_import(type) || type.class_name != "Class" || type.class_package != "/Script/CoreUObject" || type.outer_index >= 0 ||
            size_t(-i64(type.outer_index)) > pkg.imports.size()) return nullptr;
        const auto& module = pkg.imports[-(type.outer_index + 1)];
        if (!direct_import(module) || module.class_name != "Package" || module.class_package != "/Script/CoreUObject" ||
            module.outer_index || !module.object_name.starts_with("/Script/")) return nullptr;
        found = &exp;
    }
    return found;
}

const TaggedProperty* unique(const TaggedPropertyBlock& block, std::string_view name, std::string_view type) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : block.props) {
        if (p.name != name) continue;
        if (result || p.array_index || p.type_display != type || (p.flags & 0x20)) return nullptr;
        result = &p;
    }
    return result;
}

bool generated_class(const PackageData& pkg, const ExportEntry& cls, std::string_view path, std::string_view name) {
    const auto index = i32(&cls - pkg.exports.data()) + 1;
    if (field_detail::reflected_class_path(pkg, index) != path) return false;
    const auto* type = pkg.reflection->find_type(path);
    const auto* bp = public_export(pkg, name, 0);
    if (!type || !bp || !pkg.reflection->is_a(asset_object_path(pkg, bp->class_index), "/Script/Engine.Blueprint")) return false;
    const auto owner = i32(bp - pkg.exports.data()) + 1;
    std::string error;
    std::span<const u8> tail;
    TaggedPropertyBlock fields;
    if (!read_export_properties(pkg, *bp, bp->raw_tail, fields, tail, error)) return false;
    const auto* generated = unique(fields, "GeneratedClass", "ObjectProperty");
    if (!generated || generated->raw_value.size() != 4 || std::memcmp(generated->raw_value.data(), &index, 4)) return false;
    std::map<std::string, std::string> expected;
    for (const auto& fn : type->functions) if (!fn.member_guid.empty()) {
        const auto* signature = public_export(pkg, fn.name, index);
        if (!signature || asset_object_path(pkg, signature->class_index) != "/Script/CoreUObject.Function") return false;
        expected.emplace(fn.name.substr(0, fn.name.size() - std::string_view("__DelegateSignature").size()), fn.member_guid);
    }
    if (expected.empty()) return true;
    const auto* graphs = unique(fields, "DelegateSignatureGraphs", "ArrayProperty(ObjectProperty)");
    if (!graphs || graphs->raw_value.size() < 4) return false;
    i32 count;
    std::memcpy(&count, graphs->raw_value.data(), 4);
    if (count <= 0 || size_t(count) > pkg.exports.size() || size_t(count) * 4 + 4 != graphs->raw_value.size()) return false;
    for (size_t n = 1; n <= size_t(count); ++n) {
        i32 ref;
        std::memcpy(&ref, graphs->raw_value.data() + 4 * n, 4);
        if (ref <= 0 || size_t(ref) > pkg.exports.size()) return false;
        const auto& graph = pkg.exports[ref - 1];
        const auto match = expected.find(graph.object_name);
        TaggedPropertyBlock tags;
        if (match == expected.end() || graph.outer_index != owner || asset_object_path(pkg, graph.class_index) != "/Script/Engine.EdGraph" ||
            !read_export_properties(pkg, graph, graph.raw_tail, tags, tail, error)) return false;
        const auto* guid = unique(tags, "GraphGuid", "StructProperty(Guid(/Script/CoreUObject))");
        if (!guid || guid->raw_value.size() != 16 || format_ue_guid_from_disk(guid->raw_value) != match->second) return false;
        expected.erase(match);
    }
    return expected.empty();
}

}

std::string registered_blueprint_package(const PackageData& pkg, const BlueprintRegistration& record) {
    const bool full = pkg.summary.ue5_version >= 1006;
    const bool widget = record.type == (full ? "/Script/UMGEditor.WidgetBlueprint" : "WidgetBlueprint");
    if (!pkg.reflection || (!widget && record.type != (full ? "/Script/Engine.Blueprint" : "Blueprint"))) return {};
    const std::string cls_type = widget ? "/Script/UMG.WidgetBlueprintGeneratedClass" : "/Script/Engine.BlueprintGeneratedClass";
    const auto prefix = (full ? cls_type : record.type + "GeneratedClass") + "'";
    if (!record.generated.starts_with(prefix) || !record.generated.ends_with('\'') || record.generated.size() <= prefix.size() + 1) return {};
    const auto path = record.generated.substr(prefix.size(), record.generated.size() - prefix.size() - 1);
    const auto package = path.substr(0, path.find('.'));
    const auto cls_name = record.name + "_C";
    if (!package_path(package) || package.starts_with("/Script/") || package.substr(package.rfind('/') + 1) != record.name ||
        path != package + '.' + cls_name || std::ranges::count(pkg.names, package) != 1 ||
        std::ranges::any_of(pkg.names, [&](const auto& name) { return name != package && same_name(name, package); }) ||
        std::ranges::any_of(pkg.imports, [&](const auto& x) {
            return same_name(x.object_name, package) || same_name(x.package_name, package);
        })) return {};
    const auto* type = pkg.reflection->find_type(path);
    if (!type || type->path != path || type->kind != "Class" || type->super.empty() ||
        (reflection_flags(type->flags).value_or(0) & 0x82040081) != 0x40000) return {};
    const auto* bp = public_export(pkg, record.name, 0);
    const auto* cls = public_export(pkg, cls_name, 0);
    if (!bp || !cls || bp->object_flags != 11 || bp->super_index || cls->object_flags != 9 || cls->super_index >= 0 ||
        size_t(-i64(cls->super_index)) > pkg.imports.size() || bp->template_index || cls->template_index ||
        asset_object_path(pkg, bp->class_index) != (widget ? "/Script/UMGEditor.WidgetBlueprint" : "/Script/Engine.Blueprint") ||
        asset_object_path(pkg, cls->class_index) != cls_type || !pkg.reflection->is_a(cls_type, "/Script/Engine.BlueprintGeneratedClass")) return {};
    const auto saved_parent = field_detail::reflected_class_path(pkg, cls->super_index);
    if (!field_detail::matches_class_parent(*pkg.reflection, saved_parent, type->super)) return {};
    const auto& base = pkg.imports[-(cls->super_index + 1)];
    const auto class_name = [&](std::string_view name) {
        return (full ? "/Script/CoreUObject.Class'" : "Class'") + std::string(name) + "'";
    };
    if (!direct_import(base) || base.outer_index >= 0 || size_t(-i64(base.outer_index)) > pkg.imports.size() ||
        !direct_import(pkg.imports[-(base.outer_index + 1)])) return {};
    const auto parent = base.class_name == "Class" ? class_name(saved_parent) :
        (full ? base.class_package + '.' + base.class_name : base.class_name) + "'" + saved_parent + "'";
    auto native = type->super;
    for (unsigned i = 0; !native.starts_with("/Script/"); ++i) {
        const auto* p = pkg.reflection->find_type(native);
        if (i >= 64 || !p || p->kind != "Class" || p->path != native || p->super.empty() ||
            (reflection_flags(p->flags).value_or(0) & 0x80040080) != 0x40000) return {};
        native = p->super;
    }
    const auto* root = pkg.reflection->find_type(native);
    if (!root || root->path != native || root->kind != "Class" || record.parent != parent ||
        record.native_parent != (base.class_name == "Class" ? parent : class_name(native))) return {};
    const auto index = i32(cls - pkg.exports.data()) + 1;
    const auto cdo = "Default__" + cls_name;
    bool defaults = false;
    for (const auto& entry : pkg.exports) {
        if (entry.outer_index || &entry == bp || &entry == cls) continue;
        if (!(entry.object_flags & 1) && !same_name(entry.object_name, cdo)) continue;
        if (defaults || entry.class_index != index || entry.super_index || entry.template_index || entry.raw_tail.empty() ||
            (entry.object_flags & ~8u) != 0x31 || entry.object_name != cdo) return {};
        defaults = true;
    }
    TaggedPropertyBlock fields;
    std::span<const u8> tail;
    std::string error;
    if (!defaults || !read_export_properties(pkg, *bp, bp->raw_tail, fields, tail, error)) return {};
    const auto* generated = unique(fields, "GeneratedClass", "ObjectProperty");
    const auto* super = unique(fields, "ParentClass", "ObjectProperty");
    if (!generated || !super || generated->raw_value != encode_object_property_bytes(index) ||
        super->raw_value != encode_object_property_bytes(cls->super_index)) return {};
    return package;
}

std::string engine_asset_import(const PackageData& pkg, i32 index, std::string_view type) {
    if (index >= 0 || size_t(-i64(index)) > pkg.imports.size()) return {};
    const auto& entry = pkg.imports[-(index + 1)];
    if (entry.is_optional || entry.class_package != "/Script/Engine" || entry.class_name != type ||
        (!entry.package_name.empty() && entry.package_name != "None") ||
        entry.outer_index >= 0 || size_t(-i64(entry.outer_index)) > pkg.imports.size()) return {};
    const auto& parent = pkg.imports[-(entry.outer_index + 1)];
    if (parent.outer_index || parent.is_optional || parent.class_name != "Package" || parent.class_package != "/Script/CoreUObject" ||
        (!parent.package_name.empty() && parent.package_name != "None") || !package_path(parent.object_name)) return {};
    return asset_object_path(pkg, index);
}

namespace {

std::string skeleton_path(const PackageData& pkg, const ExportEntry& exp) {
    TaggedPropertyBlock tags;
    std::span<const u8> tail;
    std::string error;
    if (!read_export_properties(pkg, exp, exp.raw_tail, tags, tail, error)) return {};
    const auto* ref = unique(tags, "Skeleton", "ObjectProperty");
    i32 index;
    if (!ref || ref->raw_value.size() != 4) return {};
    std::memcpy(&index, ref->raw_value.data(), 4);
    return engine_asset_import(pkg, index, "Skeleton");
}

bool registered_profile(const PackageData& pkg, const ExportEntry& skeleton, const ExportEntry& profile) {
    const auto owner = i32(&skeleton - pkg.exports.data()) + 1;
    const auto wanted = i32(&profile - pkg.exports.data()) + 1;
    TaggedPropertyBlock tags;
    std::span<const u8> tail;
    std::string error;
    if (profile.outer_index != owner || !read_export_properties(pkg, skeleton, skeleton.raw_tail, tags, tail, error)) return false;
    const auto* list = unique(tags, "BlendProfiles", "ArrayProperty(ObjectProperty)");
    if (!list || list->raw_value.size() < 8) return false;
    i32 n;
    std::memcpy(&n, list->raw_value.data(), 4);
    if (n < 1 || size_t(n) > pkg.exports.size() || list->raw_value.size() != 4 + 4 * size_t(n)) return false;
    bool found = false;
    for (size_t pos = 4; pos < list->raw_value.size(); pos += 4) {
        i32 index;
        std::memcpy(&index, list->raw_value.data() + pos, 4);
        if (index <= 0 || size_t(index) > pkg.exports.size() || pkg.exports[index - 1].outer_index != owner ||
            asset_object_path(pkg, pkg.exports[index - 1].class_index) != "/Script/Engine.BlendProfile") return false;
        if (index != wanted) continue;
        if (found) return false;
        found = true;
    }
    if (!found || !read_export_properties(pkg, profile, profile.raw_tail, tags, tail, error) || !skip_object_guid(tail) || !tail.empty()) return false;
    const auto* ref = unique(tags, "OwningSkeleton", "ObjectProperty");
    if (!ref || ref->raw_value != encode_object_property_bytes(owner)) return false;
    if (std::ranges::none_of(tags.props, [](const auto& tag) { return tag.name == "Mode"; })) return true;
    const auto* mode = unique(tags, "Mode", pkg.summary.ue5_version < 1012 ? "EnumProperty(EBlendProfileMode)" :
                              "EnumProperty(EBlendProfileMode(/Script/Engine), ByteProperty)");
    return mode && mode->raw_value.size() == 8 && (mode->vsl_value == "\"EBlendProfileMode::TimeFactor\"" ||
                                                   mode->vsl_value == "\"EBlendProfileMode::WeightFactor\"");
}

bool excludes_unknown_class(const BootstrapRegistry& registry, const BootstrapType& type, std::string_view excluded) {
    const auto dot = excluded.find('.');
    if (dot == excluded.npos || !symbol(excluded.substr(8, dot - 8)) || !symbol(excluded.substr(dot + 1))) return false;
    const auto unrelated = [&](const BootstrapType* t) {
        for (; t; t = registry.find_type(t->super)) {
            if (same_name(t->path, excluded)) return false;
            if (t->path == "/Script/CoreUObject.Object") return true;
        }
        return false;
    };
    if (!unrelated(&type)) return false;
    for (auto* cur = &type; cur; cur = registry.find_type(cur->super))
        for (const auto& interface : cur->interfaces) if (!unrelated(registry.find_type(interface))) return false;
    return true;
}

bool soft_class_filter(const BootstrapRegistry& registry, const BootstrapType& type, const BootstrapMetadata& metadata) {
    for (const auto* key : {"GetAllowedClasses", "GetDisallowedClasses", "RequiredAssetDataTags", "DisallowedAssetDataTags"})
        if (metadata.contains(key)) return false;
    const auto exact = metadata.find("ExactClass");
    const auto flag = exact == metadata.end() ? "false" : asset::folded(exact->second);
    if (flag != "true" && flag != "false" && !flag.empty()) return false;
    for (const auto* key : {"AllowedClasses", "DisallowedClasses", "MustImplement"}) {
        const auto it = metadata.find(key);
        if (it == metadata.end()) continue;
        bool matched = false;
        std::string_view list = it->second;
        for (;;) {
            const auto comma = list.find(',');
            auto item = list.substr(0, comma);
            while (item.starts_with(' ')) item.remove_prefix(1);
            while (item.ends_with(' ')) item.remove_suffix(1);
            const auto* cls = registry.find_type(item);
            if (!item.starts_with("/Script/") || item == "/Script/CoreUObject.Object") return false;
            if (!cls) {
                if (it->first != "DisallowedClasses" || !excludes_unknown_class(registry, type, item)) return false;
            } else if (cls->path != item || cls->kind != "Class") return false;
            else if (registry.is_a(item, "/Script/CoreUObject.Interface")) {
                for (auto* cur = &type; cur; cur = registry.find_type(cur->super))
                    for (const auto& interface : cur->interfaces) matched |= registry.is_a(interface, item);
            } else if (it->first == "MustImplement") return false;
            else matched |= flag == "false" ? registry.is_a(type.path, item) : type.path == item;
            if (comma == list.npos) break;
            list.remove_prefix(comma + 1);
        }
        if (matched == (it->first == "DisallowedClasses")) return false;
    }
    return true;
}

}

bool valid_soft_target(const PackageData& source, const SoftAssetPath& path, std::string& error) {
    const auto fail = [&](std::string_view reason) { error = reason; return false; };
    const auto dot = path.target.find('.');
    const auto package = path.target.substr(0, dot);
    if (dot == path.target.npos || !package_path(package) || package.starts_with("/Script/") ||
        !package_path(source.summary.folder_name) || same_name(package, source.summary.folder_name) ||
        path.export_index >= source.exports.size() || !source.reflection || path.current.find(':') != path.current.npos ||
        !package_path(path.current.substr(0, path.current.find('.'))) || path.current.find('.') == path.current.npos ||
        std::ranges::count(source.soft_object_paths, path.current) != 1) return fail("expected a unique top-level soft asset path");
    const auto name = path.target.substr(dot + 1);
    PackageData target;
    RealPackageLayout layout;
    if (!symbol(name) || package.substr(package.rfind('/') + 1) != name || path.target_package.empty() ||
        !read_ue_uasset(path.target_package, target, error) || !inspect_writable_package_layout(path.target_package, layout, error) ||
        target.summary.folder_name != package || (target.summary.package_flags & 0x24840))
        return fail("expected the matching public soft asset package");
    const auto* asset = public_export(target, name, 0);
    if (!asset) return fail("missing or ambiguous public soft asset");
    const auto actual = asset_object_path(target, asset->class_index);
    const auto* cls = source.reflection->find_type(actual);
    if (!cls || cls->kind != "Class" || cls->path != actual || !actual.starts_with("/Script/") ||
        actual == "/Script/CoreUObject.ObjectRedirector") return fail("unverified soft asset class");
    const auto& exp = source.exports[path.export_index];
    TaggedPropertyBlock fields;
    std::span<const u8> tail;
    if (!read_export_properties(source, exp, exp.raw_tail, fields, tail, error) || path.ordinal >= fields.props.size())
        return fail("missing soft reference property");
    const auto& p = fields.props[path.ordinal];
    const auto* decl = field_detail::property_declaration(source, exp, p.name, p.array_index);
    if (!decl || field_detail::transient_reference(decl) || p.opaque_value || p.has_opaque_children || p.is_layout_selector() || (p.flags & 0x20))
        return fail("unsupported soft reference layout");
    auto parsed = text::parse_text("V = " + p.vsl_value);
    const auto& m = parsed.model;
    if (parsed.diags.has_errors() || m.root_entries.size() != 1) return fail("invalid soft reference projection");
    const auto root = m.value_of_entry(m.root_entries.front());
    const auto owner = field_detail::reflected_class_path(source, exp.class_index);
    const BootstrapProperty* slot_type = nullptr;
    unsigned matches = 0;
    field_detail::TagVisitor visit;
    visit.soft_object = [&](u32 id, u32 slot, std::string_view kind, const BootstrapProperty* prop) {
        if (source.soft_object_paths[slot] != path.current) return;
        ++matches;
        if (!prop || field_detail::transient_reference(prop)) return;
        if ((kind == "SoftObjectProperty" && prop->kind == kind) || (kind == "SoftObjectPath" && prop->kind == "StructProperty" &&
            prop->target == "/Script/CoreUObject.SoftObjectPath")) slot_type = prop;
        else if (id == root && prop == decl && p.is_legacy_tag && source.summary.ue5_version == 1009 &&
                 p.type_display == "SoftObjectProperty" && prop->kind == "ObjectProperty" &&
                 ((owner == "/Script/WorldPartitionHLODUtilities.HLODBuilderMeshMergeSettings" && p.name == "HLODMaterial" &&
                   prop->target == "/Script/Engine.MaterialInterface") ||
                  (owner == "/Script/Engine.HLODLayer" && p.name == "ParentLayer" && prop->target == owner) ||
                  (owner == "/Script/IKRig.IKRetargeter" && (p.name == "SourceIKRigAsset" || p.name == "TargetIKRigAsset") &&
                   prop->target == "/Script/IKRig.IKRigDefinition"))) slot_type = prop;
    };
    std::vector<u8> encoded;
    if (!field_detail::encode_edit_value(source, p, m, root, encoded, error, false, &visit, {&exp, decl}) ||
        encoded != p.raw_value || matches != 1 || !slot_type || !soft_class_filter(*source.reflection, *cls, slot_type->metadata) ||
        (slot_type != decl && !soft_class_filter(*source.reflection, *cls, decl->metadata)))
        return fail("soft asset does not match a unique reflected object slot");
    const auto& expected = slot_type->target;
    const auto* type = source.reflection->find_type(expected);
    if (expected == "/Script/CoreUObject.Object" || expected == "/Script/CoreUObject.SoftObjectPath") {
        if (!slot_type->metadata.contains("AllowedClasses") || !type || type->path != expected ||
            type->kind != (expected == "/Script/CoreUObject.Object" ? "Class" : "Struct")) return fail("expected a constrained soft asset class");
    } else if (!expected.starts_with("/Script/") || !type || type->kind != "Class" || !source.reflection->is_a(actual, expected))
        return fail("incompatible soft asset class");
    if (actual == "/Script/Engine.SkeletalMesh" && owner == "/Script/Engine.PoseAsset") {
        const auto skeleton = skeleton_path(source, exp);
        if (skeleton.empty() || skeleton != skeleton_path(target, *asset)) return fail("pose and mesh must reference the same skeleton");
    }
    if (actual == "/Script/Engine.HLODLayer" && (!read_export_properties(target, *asset, asset->raw_tail, fields, tail, error) ||
        std::ranges::any_of(fields.props, [](const auto& field) { return field.name == "ParentLayer"; })))
        return fail("expected a terminal HLOD layer");
    return true;
}

bool reference_imports(const PackageData& source, size_t owner, std::string_view path, std::span<const u8> target_package,
                       std::vector<ImportEntry>& additions, std::string& error) {
    auto fail = [&](std::string_view message) { error = message; return false; };
    const auto dot = path.find('.'), colon = path.find(':');
    if (!source.reflection || owner >= source.exports.size() || source.imports.size() >= size_t(std::numeric_limits<i32>::max()) - 3 ||
        dot == path.npos || dot >= colon) return fail("expected reflection and a qualified reference path");
    const std::string package(path.substr(0, dot)), asset_name(path.substr(dot + 1, colon - dot - 1));
    const std::string name(colon == path.npos ? asset_name : path.substr(colon + 1));
    if (!package_path(package) || !symbol(name) || !symbol(asset_name) || same_name(package, source.class_package()))
        return fail("invalid or local reference path");
    std::string module = "/Script/CoreUObject", kind;
    if (path == "/Script/Niagara.Default__NiagaraStatelessEmitterDefault") {
        const auto* cls = source.reflection->find_type("/Script/Niagara.NiagaraStatelessEmitterDefault");
        if (!target_package.empty() || !cls || cls->kind != "Class" || cls->path != "/Script/Niagara.NiagaraStatelessEmitterDefault" ||
            cls->super != "/Script/Niagara.NiagaraStatelessEmitterTemplate" || source.summary.ue5_version != 1011 ||
            field_detail::reflected_class_path(source, source.exports[owner].class_index) != "/Script/Niagara.NiagaraStatelessEmitter")
            return fail("invalid stateless emitter template or owner");
        module = package;
        kind = "NiagaraStatelessEmitterDefault";
    } else if (package.starts_with("/Script/")) {
        const auto* type = source.reflection->find_type(path);
        if (!target_package.empty() || colon != path.npos || !type || type->path != path || !symbol(std::string_view(package).substr(8)))
            return fail("unresolved native reference");
        if (type->kind == "Class") kind = "Class";
        else if (type->kind == "Struct") kind = "ScriptStruct";
        else if (type->kind == "Enum" && std::ranges::any_of(type->values, &BootstrapEnumValue::selectable)) kind = "Enum";
        else return fail("unsupported native reference kind");
    } else {
        PackageData target;
        RealPackageLayout layout;
        const auto leaf = package.substr(package.rfind('/') + 1);
        const bool generated = colon == path.npos && asset_name == leaf + "_C";
        PackageReadOptions options;
        if (generated) options.reflection = source.reflection;
        if (target_package.empty() || !read_ue_uasset(target_package, target, error, options) ||
            !inspect_writable_package_layout(target_package, layout, error) ||
            (target.summary.package_flags & 0x24840) || (!generated && leaf != asset_name))
            return fail("reference requires the matching public editor package");
        const auto* exp = public_export(target, asset_name, 0);
        if (!exp) return fail("missing or ambiguous public asset");
        if ((generated ? target.class_package() : target.summary.folder_name) != package && !(colon != path.npos ? identifies_skeleton(target, package) :
                !generated && identifies_leaf(target_package, target, layout, *exp, package)))
            return fail("reference package identity mismatch");
        if (generated && !generated_class(target, *exp, path, leaf)) return fail("generated class or delegate graph does not match reflection");
        if (colon != path.npos) {
            if (asset_object_path(target, exp->class_index) != "/Script/Engine.Skeleton") return fail("unsupported asset subobject");
            const auto* skeleton = exp;
            exp = public_export(target, name, i32(exp - target.exports.data()) + 1);
            if (!exp || asset_object_path(target, exp->class_index) != "/Script/Engine.BlendProfile" || !registered_profile(target, *skeleton, *exp))
                return fail("expected a public registered blend profile on the referenced skeleton");
        }
        auto cls = asset_object_path(target, exp->class_index);
        const auto& user = source.exports[owner];
        if (cls == "/Script/Engine.AnimSequence" && asset_object_path(source, user.class_index) == "/Script/Engine.SkeletalMesh") {
            const auto skeleton = skeleton_path(source, user);
            if (skeleton.empty() || skeleton != skeleton_path(target, *exp)) return fail("mesh and animation must reference the same skeleton");
        }
        if (cls == "/Script/UAFAnimGraph.AnimNextAnimationGraph" || cls == "/Script/AnimNextAnimGraph.AnimNextAnimationGraph") {
            const auto redirect = source.reflection->resolve("Class", cls);
            if (target.summary.ue5_version != 1017 || redirect != "/Script/UAFAnimGraph.UAFAnimGraph" ||
                source.reflection->find_type(cls) != source.reflection->find_type(redirect)) return fail("unconfirmed UAF animation graph redirect");
            cls = redirect;
        }
        const auto* type = source.reflection->find_type(cls);
        const auto split = cls.find('.');
        if (!type || type->path != cls || type->kind != "Class" || split == cls.npos || !cls.starts_with("/Script/") ||
            cls == "/Script/CoreUObject.ObjectRedirector") return fail("asset class lacks a native declaration");
        module = cls.substr(0, split);
        kind = cls.substr(split + 1);
        if (!symbol(kind) || !symbol(std::string_view(module).substr(8))) return fail("unsupported asset class name");
    }
    auto lookup = [&](i32 outer, const std::string& object, std::string_view owner, std::string_view type) {
        i32 result = 0;
        for (size_t i = 0; i < source.imports.size(); ++i) {
            const auto& item = source.imports[i];
            if (item.outer_index != outer || !same_name(item.object_name, object)) continue;
            if (result || item.object_name != object || item.class_package != owner || item.class_name != type || !direct_import(item)) return i32(1);
            result = -i32(i) - 1;
        }
        return result;
    };
    auto parent = lookup(0, package, "/Script/CoreUObject", "Package");
    if (parent > 0) return fail("conflicting reference package import");
    if (colon != path.npos) {
        if (!parent || (parent = lookup(parent, asset_name, "/Script/Engine", "Skeleton")) >= 0)
            return fail("profile skeleton is not already referenced");
    } else if (!parent) {
        additions.push_back({"/Script/CoreUObject", "Package", 0, package, "None", false});
        parent = -i32(source.imports.size()) - 1;
    }
    if (lookup(parent, name, module, kind)) return fail("object is already imported or conflicts with a reference");
    additions.push_back({std::move(module), std::move(kind), parent, name, "None", false});
    return true;
}

}

namespace vsl::ext::ue_asset {

std::shared_ptr<const CurveAtlasRow> CurveAtlasRow::read(std::span<const u8> atlas, std::span<const u8> curve, std::string& error) {
    auto row = std::shared_ptr<CurveAtlasRow>(new CurveAtlasRow);
    auto open = [&](std::span<const u8> bytes, PackageData& pkg, std::string_view cls, std::string& path) -> const ExportEntry* {
        RealPackageLayout layout;
        if (!read_ue_uasset(bytes, pkg, error) || !inspect_writable_package_layout(bytes, layout, error) ||
            (pkg.summary.package_flags & 0x24840) || !detail::package_path(pkg.summary.folder_name)) return nullptr;
        const auto& package = pkg.summary.folder_name;
        const auto name = package.substr(package.rfind('/') + 1);
        const auto* obj = detail::public_export(pkg, name, 0);
        if (!obj || !detail::symbol(name) || asset_object_path(pkg, obj->class_index) != cls) return nullptr;
        path = package + '.' + name;
        return obj;
    };
    PackageData a, c;
    TaggedPropertyBlock tags;
    std::span<const u8> tail;
    const auto* exp = open(atlas, a, "/Script/Engine.CurveLinearColorAtlas", row->atlas);
    if (!exp || !open(curve, c, "/Script/Engine.CurveLinearColor", row->curve) ||
        !read_export_properties(a, *exp, exp->raw_tail, tags, tail, error)) {
        error = "expected public curve atlas and linear color curve assets"; return {};
    }
    const auto* list = detail::unique(tags, "GradientCurves", "ArrayProperty(ObjectProperty)");
    i32 count = 0;
    if (list && list->raw_value.size() >= 4) std::memcpy(&count, list->raw_value.data(), 4);
    if (count < 1 || count > 65536 || list->raw_value.size() != 4 + 4 * size_t(count)) {
        error = "missing or invalid atlas GradientCurves"; return {};
    }
    for (i32 i = 0; i < count; ++i) {
        i32 id;
        std::memcpy(&id, list->raw_value.data() + 4 + i * 4, 4);
        if (!id) continue;
        const auto path = detail::engine_asset_import(a, id, "CurveLinearColor");
        if (path.empty()) { error = "unresolved atlas curve"; return {}; }
        if (!detail::same_name(path, row->curve)) continue;
        if (row->slot >= 0 || path != row->curve) { error = "ambiguous atlas curve"; return {}; }
        row->slot = i;
    }
    if (row->slot < 0) { error = "curve is not a member of the supplied atlas"; return {}; }
    return row;
}

}
