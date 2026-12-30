#include "vsl/ext/ue_asset/package_edit.hpp"
#include "bootstrap/reflection_flags.hpp"
#include "layout_edit.hpp"
#include "package/asset_view.hpp"
#include "package/field_codec.hpp"
#include "package/local_export.hpp"
#include "package/projection.hpp"
#include "package/texture_node.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/native_layout.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"

#include <blake3.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {

std::string package_blake3(std::span<const u8> bytes) {
    std::array<u8, BLAKE3_OUT_LEN> hash{};
    blake3_hasher h;
    blake3_hasher_init(&h);
    blake3_hasher_update(&h, bytes.data(), bytes.size());
    blake3_hasher_finalize(&h, hash.data(), hash.size());
    return bytes_to_hex(hash);
}

static std::string native_type_path(const PackageData& pkg, i32 index);

const BootstrapType* field_detail::property_enum(const PackageData& pkg, const ExportEntry& exp, const TaggedProperty& p) {
    const auto& t = p.type_nodes;
    if (!pkg.reflection || p.opaque_value || p.array_index < 0 || t.size() < 2 || p.raw_value.size() != 8 ||
        (t[0].name != "ByteProperty" && t[0].name != "EnumProperty") || !exp.class_index) return nullptr;
    const bool legacy = p.is_legacy_tag && pkg.summary.ue5_version < 1012 && t.size() == 2 && !t[1].inner_count && t[0].inner_count == 1;
    if (!legacy && (t.size() < 3 || t[1].inner_count != 1 || !t[2].name.starts_with("/Script/"))) return nullptr;
    u32 index, number;
    std::memcpy(&index, p.raw_value.data(), 4);
    std::memcpy(&number, p.raw_value.data() + 4, 4);
    if (number || index >= pkg.names.size()) return nullptr;
    const auto& old = pkg.names[index];
    const auto* decl = property_declaration(pkg, exp, p.name, p.array_index);
    const auto& name = t[1].name;
    const auto* enumeration = pkg.reflection->find_type(decl ? decl->target : name);
    if (!enumeration || enumeration->kind != "Enum" || !enumeration->path.starts_with("/Script/") ||
        (decl && enumeration->path != decl->target)) return nullptr;
    const auto dot = enumeration->path.find('.');
    if (dot == std::string::npos) return nullptr;
    const auto module = enumeration->path.substr(0, dot), canonical = enumeration->path.substr(dot + 1);
    const auto owner = native_type_path(pkg, exp.class_index);
    const bool same_module = owner.starts_with(module + '.');
    const bool generated = exp.class_index > 0 && reflected_object_kind(pkg, exp.class_index) == 1;
    if (!legacy) {
        if (!decl || decl->kind != t.front().name || name != canonical || pkg.reflection->find_type(name) != enumeration ||
            !owner.starts_with(t[2].name + '.') || pkg.reflection->find_type(t[2].name + '.' + name)) return nullptr;
    } else if (!decl) {
        if (p.array_index || reflected_object_kind(pkg, exp.class_index) != 1 ||
            (!generated && !owner.empty() && !same_module && !old.starts_with(name + "::"))) return nullptr;
    }
    const bool upgrade = decl && decl->kind != t.front().name;
    if (upgrade && !(legacy && decl->kind == "EnumProperty" && t[0].name == "ByteProperty")) return nullptr;
    const auto previous = module + '.' + name;
    if (name != canonical && pkg.reflection->resolve("Enum", previous) != enumeration->path &&
        pkg.reflection->resolve("Enum", name) != enumeration->path) return nullptr;
    const auto mapped = name != canonical && old.starts_with(name + "::") ? canonical + old.substr(name.size()) : old;
    for (const auto& item : enumeration->values) {
        if (!item.selectable() && !generated && (!decl || !same_module || !item.hidden)) continue;
        if ((!upgrade && item.name == mapped) || (upgrade && (item.name == canonical + "::" + mapped ||
            (mapped.starts_with(canonical + "::") && item.name == mapped)))) return enumeration;
    }
    return nullptr;
}

namespace {

u32 member(const Model& m, u32 parent, std::string_view key) {
    u32 found = kNullId;
    for (auto id : m.container_entries(m.body_container_of(parent))) {
        if (m.format_ref(m.entries[id].head) != key) continue;
        if (found) return kNullId;
        found = id;
    }
    return found;
}

std::string_view text_member(const Model& m, u32 parent, std::string_view key) {
    auto id = m.value_of_entry(member(m, parent, key));
    if (!id || m.values[id].kind != ValueKind::String) return {};
    return m.str(static_cast<u32>(m.values[id].payload));
}

bool replace_value(std::vector<u8>& bytes, size_t start, const TaggedProperty& p,
                   std::span<const u8> value, std::string& error, bool typed = false) {
    if (p.is_layout_selector() && !(typed && field_detail::editable_layout(p))) {
        error = "layout selector requires a dedicated asset editor: " + p.name; return false;
    }
    if (p.type_nodes.empty() || (!p.is_legacy_tag && (p.flags & 0x20)) || start > bytes.size() ||
        p.value_offset > bytes.size() - start || p.value_size > bytes.size() - start - p.value_offset ||
        value.size() > static_cast<size_t>(INT32_MAX)) {
        error = "invalid or skipped property " + p.name; return false;
    }
    const size_t pos = start + p.value_offset;
    if (p.type_nodes.front().name == "BoolProperty") {
        if (value.size() != 1 || value[0] > 1 || p.value_size != 1) {
            error = "invalid bool edit"; return false;
        }
        bytes[pos] = p.is_legacy_tag ? value[0] : static_cast<u8>((bytes[pos] & ~0x10u) | (value[0] << 4));
        return true;
    }
    if (!p.has_size_field || p.size_field_offset + 4 > p.value_offset) {
        error = "missing property size field"; return false;
    }
    const i32 size = static_cast<i32>(value.size());
    std::memcpy(bytes.data() + start + p.size_field_offset, &size, sizeof(size));
    auto dst = bytes.begin() + static_cast<std::ptrdiff_t>(pos);
    if (p.value_size == value.size()) std::copy(value.begin(), value.end(), dst);
    else {
        dst = bytes.erase(dst, dst + static_cast<std::ptrdiff_t>(p.value_size));
        bytes.insert(dst, value.begin(), value.end());
    }
    return true;
}

bool check_reference(const PackageData& pkg, const ExportEntry* owner, const TaggedProperty& p,
                     const std::vector<u8>& bytes, std::string& error) {
    if (!p.is_object_reference() || bytes == p.raw_value) return true;
    if (!owner || bytes.size() != sizeof(i32)) {
        error = "cannot verify nested object assignment: " + p.name; return false;
    }
    i32 index;
    std::memcpy(&index, bytes.data(), sizeof(index));
    if (index && field_detail::transient_reference(field_detail::property_declaration(pkg, *owner, p.name, p.array_index))) {
        error = "transient reference cache"; return false;
    }
    if (index && (p.type_nodes.size() != 1 || p.type_nodes.front().name != "ObjectProperty")) {
        const auto* declaration = field_detail::property_declaration(pkg, *owner, p.name, p.array_index);
        if (field_detail::compatible_reference(pkg, declaration, p.type_nodes.front().name, index)) return true;
        error = "unsupported reference type for assignment: " + p.name; return false;
    }
    return validate_object_assignment(pkg, *owner, p.name, p.array_index, index, error);
}

bool encode_property(const PackageData& pkg, const ExportEntry* owner, const TaggedProperty& p, const Model& edited, u32 id,
                     std::vector<u8>& value, std::string& error, std::vector<std::string>& names,
                     ExportRewrite& plan, bool structural, bool keys, bool restoring) {
    const auto* enumeration = owner ? field_detail::property_enum(pkg, *owner, p) : nullptr;
    const auto* declaration = owner ? field_detail::property_declaration(pkg, *owner, p.name, p.array_index) : nullptr;
    field_detail::EditContext context{owner, declaration, structural || keys, restoring ? nullptr : &names, restoring,
                                      restoring ? nullptr : &plan.append_null_path};
    if (!enumeration) {
        field_detail::NotifyEdit notify;
        if (owner && p.name == "Notifies") context.notify = &notify;
        if (!field_detail::encode_edit_value(pkg, p, edited, id, value, error, structural, nullptr, context)) return false;
        if (notify.replacements && (notify.replacements != 2 || notify.attachment || plan.notify_object ||
                                    !detail::valid_notify_swap(pkg, *owner, p, value))) {
            error = "expected an exact exchange of two existing animation notifies"; return false;
        }
        if (const auto child = notify.attachment) {
            detail::NotifyListChange list;
            if (plan.notify_object || !detail::notify_list_change(pkg, *owner, p, value, child, restoring, list)) {
                error = "invalid animation notify owner, event, duration or end link"; return false;
            }
            plan.notify_object = child;
        }
        return true;
    }
    auto qualified = p;
    const auto dot = enumeration->path.find('.');
    qualified.type_nodes[1] = {enumeration->path.substr(dot + 1), 1};
    if (qualified.type_nodes.size() == 2) qualified.type_nodes.push_back({enumeration->path.substr(0, dot), 0});
    else qualified.type_nodes[2].name = enumeration->path.substr(0, dot);
    return field_detail::encode_edit_value(pkg, qualified, edited, id, value, error, structural, nullptr, context);
}

bool field_bytes(const PackageData& pkg, const ExportEntry& exp, const TaggedPropertyBlock& block, const FieldEdit& edit,
                  std::vector<u8>& bytes, size_t start, unsigned depth, std::string& error, ExportRewrite& plan) {
    const bool exact = edit.ordinal != std::string_view::npos;
    const auto dot = exact && edit.ordinal < block.props.size() && edit.path == block.props[edit.ordinal].name
        ? edit.path.npos : edit.path.find('.');
    const auto name = edit.path.substr(0, dot);
    if (depth > 16 || name.empty() || edit.path.back() == '.') { error = "invalid property path"; return false; }
    const TaggedProperty* found = nullptr;
    for (size_t i = 0; i < block.props.size(); ++i) {
        if (exact && i != edit.ordinal) continue;
        const auto& p = block.props[i];
        if (p.name != name || (edit.array_index >= 0 && p.array_index != edit.array_index)) continue;
        if (found) { error = "ambiguous property " + p.name + "; select an array index or tag ordinal"; return false; }
        found = &p;
    }
    if (!found || found->type_nodes.empty()) { error = "property not found: " + std::string(name); return false; }
    const auto& p = *found;
    const auto& type = p.type_nodes.front().name;
    if (p.array_index < 0 || (p.is_layout_selector() && (!field_detail::editable_layout(p) || dot != edit.path.npos || edit.layouts)) ||
        (p.opaque_value && !edit.layouts)) {
        error = "read-only property: " + p.name; return false;
    }
    std::vector<u8> value;
    if (dot != edit.path.npos) {
        TaggedPropertyBlock nested;
        if (p.type_display == "StructProperty(MaterialCachedParameters)" && edit.path.substr(dot + 1).starts_with("Scalar")) {
            error = "edit cached scalar parameters through their complete record"; return false;
        }
        if (type != "StructProperty" || p.opaque_value || (p.flags & 0x28) || field_detail::protected_struct(p.type_nodes) ||
            !decode_struct_fields(pkg, p.raw_value, nested, error) ||
            nested.bytes_consumed != p.raw_value.size()) {
            error = "not a fully tagged struct: " + p.name; return false;
        }
        value = p.raw_value;
        auto child = edit;
        child.path.remove_prefix(dot + 1);
        child.array_index = -1;
        child.ordinal = std::string_view::npos;
        if (!field_bytes(pkg, exp, nested, child, value, 0, depth + 1, error, plan)) return false;
    } else {
        if (!edit.expected_type.empty() && edit.expected_type != type) {
            error = "type mismatch for " + p.name + ": expected " + type + ", got " + std::string(edit.expected_type);
            return false;
        }
        if (edit.layouts) {
            const auto& t = p.type_nodes;
            if (p.is_legacy_tag || type != "StructProperty" || !(p.flags & 8) || t.size() != 3 ||
                t[0].inner_count != 1 || t[1].inner_count != 1 || t[2].name != "/Script/CoreUObject") {
                error = "expected a fully qualified native CoreUObject struct"; return false;
            }
            const auto target = t[2].name + "." + t[1].name;
            const auto hook = edit.layouts->make_hook(target);
            std::string verified;
            if (!hook.rewrite || edit.layouts->byte_size(target) != p.raw_value.size() ||
                !hook.rewrite(edit.values, edit.value_id, {}, p.raw_value, value) ||
                !edit.layouts->decode(target, value, verified, error)) {
                error = "missing or incompatible native layout or invalid patch: " + target; return false;
            }
        } else if (!encode_property(pkg, depth ? nullptr : &exp, p, edit.values, edit.value_id, value, error, plan.new_names, plan,
                                    edit.allow_container_changes, false, edit.undo != nullptr)) return false;
    }
    return (edit.undo || check_reference(pkg, depth ? nullptr : &exp, p, value, error)) && replace_value(bytes, start, p, value, error, true);
}

void adjust_script(const ExportEntry& exp, size_t tail_size, ExportRewrite& edit) {
    if (exp.script_end_offset && edit.bytes.size() != exp.raw_tail.size()) {
        edit.update_script_offsets = true;
        edit.script_start_offset = exp.script_start_offset;
        edit.script_end_offset = edit.bytes.size() - tail_size;
    }
}

bool native_bytes(const PackageData& pkg, const ExportEntry& exp, std::span<const u8> tail,
                  const CodecRegistry& codecs, const Model& edited, u32 id, ExportRewrite& edit, std::string& error) {
    Model native;
    const auto r = codecs.read_export_tail(pkg, exp, tail, &native);
    if (r.status != TailReadResult::Status::Decoded || native.root_entries.size() != 1 || !id) {
        error = "unavailable or missing NativeFields on " + exp.object_name; return false;
    }
    const auto* spec = codecs.find_for_class(r.target);
    if (!spec || (spec->object_guid_prefix && !skip_object_guid(tail))) {
        error = "invalid native payload prefix"; return false;
    }
    auto new_tail = native.clone_tail_from(edited, edited.entries[id].tail);
    native.entries[native.root_entries.front()].tail = new_tail;
    const auto ctx = r.context(pkg, exp);
    std::vector<u8> payload;
    if (!codecs.rewrite_tail(r.target, tail, native, ctx, payload, error)) return false;
    edit.bytes.resize(edit.bytes.size() - tail.size());
    edit.bytes.insert(edit.bytes.end(), payload.begin(), payload.end());
    return true;
}

bool apply_fields(const PackageData& pkg, const Model& base, const Model& edited, size_t root,
                   const CodecRegistry* codecs, ExportRewrite& edit, std::string& error,
                   std::vector<std::string>& names, const PackageEditReceipt* undo) {
    const bool restoring = undo != nullptr;
    const auto& exp = pkg.exports[edit.export_index];
    const auto old_id = base.root_entries[root], new_id = edited.root_entries[root];
    TaggedPropertyBlock block;
    std::span<const u8> tail;
    if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error)) return false;
    const auto before = base.container_entries(base.body_container_of(member(base, old_id, "Properties")));
    const auto after = edited.container_entries(edited.body_container_of(member(edited, new_id, "Properties")));
    if (before.size() == block.props.size() && before.size() + (restoring ? 0 : 1) == after.size() + (restoring ? 1 : 0) &&
        field_detail::reflected_class_path(pkg, exp.class_index) == "/Script/Paper2D.PaperSprite") {
        const auto body = std::ranges::find(block.props, "BodySetup", &TaggedProperty::name);
        const auto n = size_t(body - block.props.begin());
        if (body != block.props.end() && n < after.size()) {
            const FieldEdit request{"BodySetup", 0, "ObjectProperty", edited, edited.value_of_entry(after[n]), nullptr, true, n, undo};
            return prepare_field_edit(pkg, edit.export_index, request, edit, error);
        }
    }
    if (before.size() != after.size() || before.size() != block.props.size()) {
        error = "property insert/delete requires a dedicated operation"; return false;
    }
    const size_t start = exp.raw_tail.size() - tail.size() - block.bytes_consumed;
    edit.bytes = exp.raw_tail;
    for (size_t n = 0; n < before.size(); ++n) {
        const auto& p = block.props[n];
        if (!detail::linked_layout(pkg, exp, p.name) || hash_entry(base, before[n]) == hash_entry(edited, after[n])) continue;
        if (p.type_nodes.empty()) { error = "missing layout selector type"; return false; }
        return detail::edit_layout(pkg, block, tail, {p.name, p.array_index, p.type_nodes.front().name, edited,
                                   edited.value_of_entry(after[n]), nullptr, true, n, undo}, edit, error);
    }
    for (size_t n = before.size(); n-- > 0;) {
        const auto old_value = base.value_of_entry(before[n]);
        const auto new_value = edited.value_of_entry(after[n]);
        if (!old_value || !new_value) { error = "expected bound property value"; return false; }
        if (hash_value(base, old_value) == hash_value(edited, new_value)) continue;
        const auto& p = block.props[n];
        std::vector<u8> bytes;
        if (!encode_property(pkg, &exp, p, edited, new_value, bytes, error, names, edit, false, true, restoring) ||
            (!restoring && !check_reference(pkg, &exp, p, bytes, error)) ||
            !replace_value(edit.bytes, start, p, bytes, error, true)) {
            error = exp.object_name + "." + p.name + ": " + error; return false;
        }
    }
    adjust_script(exp, tail.size(), edit);
    auto a = member(base, old_id, "NativeFields"), b = member(edited, new_id, "NativeFields");
    if (a && b && hash_entry(base, a) != hash_entry(edited, b)) {
        if (!codecs) { error = "missing native codecs"; return false; }
        if (!native_bytes(pkg, exp, tail, *codecs, edited, b, edit, error)) return false;
    }
    return true;
}

bool apply_raw(const PackageData& pkg, const Model& edited, u32 id, ExportRewrite& edit, std::string& error) {
    const auto& exp = pkg.exports[edit.export_index];
    auto hex = text_member(edited, id, "TailHex");
    if (hex.size() != exp.raw_tail.size() * 2 || !hex_to_bytes(hex, edit.bytes)) {
        error = "expected same-length TailHex; use the field view for variable-size edits"; return false;
    }
    if (edit.bytes == exp.raw_tail) return true;
    TaggedPropertyBlock before, after;
    std::span<const u8> a, b;
    if (!read_export_properties(pkg, exp, exp.raw_tail, before, a, error) ||
        !read_export_properties(pkg, exp, edit.bytes, after, b, error) ||
        !std::ranges::equal(a, b) || before.bytes_consumed != after.bytes_consumed ||
        before.props.size() != after.props.size()) {
        error = "raw patch requires unchanged native tail and valid tagged property boundaries"; return false;
    }
    const auto start = exp.raw_tail.size() - a.size() - before.bytes_consumed;
    auto allowed = exp.raw_tail;
    for (size_t i = 0; i < before.props.size(); ++i) {
        const auto& p = before.props[i];
        const auto& q = after.props[i];
        if (p.name != q.name || p.type_display != q.type_display || p.array_index != q.array_index ||
            p.value_offset != q.value_offset || p.value_size != q.value_size) {
            error = "raw patch changed property identity or layout"; return false;
        }
        if (p.raw_value == q.raw_value && p.bool_val == q.bool_val) continue;
        if (!p.is_in_place_patchable || !q.is_in_place_patchable || p.opaque_value || q.opaque_value ||
            p.has_opaque_children || q.has_opaque_children || !p.reflected_type.empty() || !q.reflected_type.empty()) {
            error = "raw patch requires a decodable fixed-width property: " + p.name; return false;
        }
        const std::array<u8, 1> flag{static_cast<u8>(q.bool_val)};
        auto value = p.type_nodes.front().name == "BoolProperty" ? std::span<const u8>(flag) : std::span<const u8>(q.raw_value);
        if (!replace_value(allowed, start, p, value, error)) return false;
    }
    if (allowed != edit.bytes) { error = "raw patch modified a header, prefix or unsupported field"; return false; }
    return true;
}

}

int field_detail::reflected_object_kind(const PackageData& pkg, i32 index) {
    if (!index) return 0;
    if (index > 0) {
        if (size_t(index) > pkg.exports.size()) return -1;
        const auto type = pkg.exports[index - 1].class_index;
        if (type >= 0 || size_t(-i64(type)) > pkg.imports.size()) return -1;
        const auto& cls = pkg.imports[-(type + 1)];
        if (cls.class_package != "/Script/CoreUObject" || cls.class_name != "Class") return -1;
        const auto path = asset_object_path(pkg, type);
        if (!pkg.reflection) return -1;
        if (pkg.reflection->is_a(path, "/Script/CoreUObject.Class")) return 1;
        if (pkg.reflection->is_a(path, "/Script/CoreUObject.ScriptStruct")) return 2;
        if (pkg.reflection->is_a(path, "/Script/CoreUObject.Enum")) return 3;
        return -1;
    }
    if (size_t(-i64(index)) > pkg.imports.size()) return -1;
    const auto& it = pkg.imports[-(index + 1)];
    if (it.class_package == "/Script/CoreUObject") {
        if (it.class_name == "Class") return 1;
        if (it.class_name == "ScriptStruct") return 2;
        if (it.class_name == "Enum") return 3;
    }
    if (pkg.reflection && it.class_package.starts_with("/Script/")) {
        const auto type = it.class_package + '.' + it.class_name;
        if (pkg.reflection->is_a(type, "/Script/CoreUObject.Class")) return 1;
        if (pkg.reflection->is_a(type, "/Script/CoreUObject.ScriptStruct")) return 2;
        if (pkg.reflection->is_a(type, "/Script/CoreUObject.Enum")) return 3;
    }
    return -1;
}

static std::string native_type_path(const PackageData& pkg, i32 index) {
    for (size_t n = 0; index > 0 && n < pkg.exports.size(); ++n) {
        if (size_t(index) > pkg.exports.size()) return {};
        const auto& type = pkg.exports[index - 1];
        if (!type.super_index || field_detail::reflected_object_kind(pkg, index) != 1) return {};
        index = type.super_index;
    }
    if (index >= 0 || size_t(-i64(index)) > pkg.imports.size()) return {};
    const auto& type = pkg.imports[-(index + 1)];
    if (type.class_name != "Class" || type.class_package != "/Script/CoreUObject" || type.outer_index >= 0 ||
        size_t(-i64(type.outer_index)) > pkg.imports.size()) return {};
    const auto& module = pkg.imports[-(type.outer_index + 1)];
    if (module.class_package != "/Script/CoreUObject" || module.class_name != "Package" || module.outer_index) return {};
    const auto path = asset_object_path(pkg, index);
    return path.starts_with("/Script/") ? path : std::string{};
}

static bool generated_type(const BootstrapRegistry& registry, std::string_view path) {
    if (!path.starts_with('/') || path.starts_with("/Script/") || !path.ends_with("_C")) return false;
    const auto dot = path.find('.');
    const auto slash = path.rfind('/');
    if (dot == path.npos || dot <= slash + 1 || path.substr(slash + 1, dot - slash - 1) != path.substr(dot + 1, path.size() - dot - 3))
        return false;
    const auto* cls = registry.find_type(path);
    if (!cls || cls->kind != "Class" || cls->path != path || cls->super.empty()) return false;
    const auto bits = reflection_flags(cls->flags).value_or(0);
    return (bits & 0x40000) && !(bits & 0x80000080);
}

bool field_detail::matches_class_parent(const BootstrapRegistry& registry, std::string_view saved, std::string_view declared) {
    if (saved.empty() || declared.empty()) return false;
    if (saved == declared) return true;
    if (!saved.starts_with("/Script/") || !declared.starts_with("/Script/") || registry.resolve("Class", saved) != declared) return false;
    const auto* parent = registry.find_type(saved);
    return parent && parent->kind == "Class" && parent->path == declared && parent == registry.find_type(declared);
}

std::string field_detail::reflected_class_path(const PackageData& pkg, i32 index) {
    if (!index || !pkg.reflection) return {};
    if (index < 0) {
        if (size_t(-i64(index)) > pkg.imports.size()) return {};
        const auto& cls = pkg.imports[-(index + 1)];
        if (cls.class_name == "Class") return native_type_path(pkg, index);
        if (cls.is_optional || !cls.class_package.starts_with("/Script/") || cls.outer_index >= 0 ||
            size_t(-i64(cls.outer_index)) > pkg.imports.size() ||
            !pkg.reflection->is_a(cls.class_package + '.' + cls.class_name, "/Script/Engine.BlueprintGeneratedClass")) return {};
        const auto& package = pkg.imports[-(cls.outer_index + 1)];
        if (package.is_optional || package.outer_index || package.class_package != "/Script/CoreUObject" || package.class_name != "Package") return {};
        const auto path = asset_object_path(pkg, index);
        return generated_type(*pkg.reflection, path) ? path : std::string{};
    }
    if (size_t(index) > pkg.exports.size()) return {};
    const auto& cls = pkg.exports[index - 1];
    if (!cls.outer_index && (cls.object_flags & 1) && !(cls.object_flags & 0x50) && cls.class_index < 0 && cls.super_index < 0 &&
        pkg.reflection->is_a(native_type_path(pkg, cls.class_index), "/Script/Engine.BlueprintGeneratedClass")) {
        const auto path = asset_object_path(pkg, index, pkg.class_package());
        if (generated_type(*pkg.reflection, path)) {
            const auto super = reflected_class_path(pkg, cls.super_index);
            if (!matches_class_parent(*pkg.reflection, super, pkg.reflection->find_type(path)->super)) return {};
            return path;
        }
        if (const auto parent = reflected_class_path(pkg, cls.super_index); !parent.empty()) return parent;
    }
    return native_type_path(pkg, index);
}

const BootstrapProperty* field_detail::property_declaration(const PackageData& pkg, const ExportEntry& exp,
                                                             std::string_view name, i32 array_index) {
    if (!pkg.reflection || array_index < 0) return nullptr;
    const auto owner = reflected_class_path(pkg, exp.class_index);
    const auto* p = owner.empty() ? nullptr : pkg.reflection->find_serialized_property(owner, name);
    return p && p->name == name && u32(array_index) < p->array_dim ? p : nullptr;
}

bool field_detail::transient_reference(const BootstrapProperty* prop) {
    return prop && (reflection_flags(prop->flags).value_or(0) & 0x2000);
}

static bool created_class(const BootstrapProperty& prop) {
    return (prop.name == "DefaultPawnClass" && prop.target == "/Script/Engine.Pawn") ||
           (prop.name == "PlayerControllerClass" && prop.target == "/Script/Engine.PlayerController") ||
           (prop.name == "HUDClass" && prop.target == "/Script/Engine.HUD") ||
           (prop.name == "DefaultGameMode" && prop.target == "/Script/Engine.GameModeBase") ||
           (prop.name == "ComponentClass" && prop.target == "/Script/Engine.InstancedStaticMeshComponent");
}

static bool concrete_class(const PackageData& pkg, i32 index, const BootstrapType& type, bool native_only) {
    const auto bits = reflection_flags(type.flags).value_or(0);
    constexpr u64 abstract = 1, native = 0x80, blueprint = 0x40000, deprecated = 0x02000000, superseded = 0x80000000;
    if ((bits & (abstract | deprecated | superseded)) || type.path != asset_object_path(pkg, index, pkg.class_package())) return false;
    if (index > 0) return !native_only && generated_type(*pkg.reflection, type.path);
    const auto& cls = pkg.imports[-(index + 1)];
    if (cls.is_optional || cls.outer_index >= 0 || size_t(-i64(cls.outer_index)) > pkg.imports.size()) return false;
    const auto& outer = pkg.imports[-(cls.outer_index + 1)];
    if (outer.is_optional || (!outer.package_name.empty() && outer.package_name != "None") ||
        (!cls.package_name.empty() && cls.package_name != "None")) return false;
    return cls.class_name == "Class" ? (bits & (native | blueprint)) == native : !native_only && generated_type(*pkg.reflection, type.path);
}

bool field_detail::compatible_reference(const PackageData& pkg, const BootstrapProperty* prop, std::string_view kind, i32 index) {
    if (prop && !prop->flags.empty()) {
        const auto bits = reflection_flags(prop->flags);
        if (!bits || (*bits & (index ? 0x2000 : 0x1000))) return false;
    }
    if (!index) return true;
    const auto* reg = pkg.reflection.get();
    if (!reg || !prop || (!prop->target.starts_with("/Script/") && !generated_type(*reg, prop->target)) ||
        (index > 0 && size_t(index) > pkg.exports.size()) || (index < 0 && size_t(-i64(index)) > pkg.imports.size()) ||
        (prop->kind != kind && !(kind == "ObjectProperty" &&
         (prop->kind == "ClassProperty" || prop->kind == "WeakObjectProperty")))) return false;
    const auto* target = reg->find_type(prop->target);
    if (!target || target->kind != "Class") return false;
    std::string actual;
    if (prop->kind == "ClassProperty") actual = reflected_class_path(pkg, index);
    else if (index < 0) {
        const auto& object = pkg.imports[-(index + 1)];
        actual = object.class_package + "." + object.class_name;
    } else actual = reflected_class_path(pkg, pkg.exports[index - 1].class_index);
    const auto* type = actual.starts_with("/Script/") || generated_type(*reg, actual) ? reg->find_type(actual) : nullptr;
    if (!type || type->kind != "Class") return false;
    if (prop->kind == "ClassProperty") {
        const bool area = prop->target == "/Script/NavigationSystem.NavArea" || prop->target == "/Script/Engine.NavAreaBase";
        if (area && !reg->is_a(actual, "/Script/NavigationSystem.NavArea")) return false;
        if ((area || created_class(*prop)) && !concrete_class(pkg, index, *type, area)) return false;
    }
    if (prop->name == "Pipelines" && prop->kind == "ObjectProperty" && prop->target == "/Script/CoreUObject.Object")
        return reg->is_a(actual, "/Script/InterchangeCore.InterchangePipelineBase") ||
               reg->is_a(actual, "/Script/InterchangeEngine.InterchangePythonPipelineAsset");
    if (prop->kind != "InterfaceProperty") return reg->is_a(actual, target->path);
    for (; type; type = type->super.empty() ? nullptr : reg->find_type(type->super)) {
        for (const auto& path : type->interfaces) if (reg->is_a(path, target->path)) return true;
    }
    return false;
}

bool validate_object_assignment(const PackageData& pkg, const ExportEntry& exp, std::string_view name,
                                i32 array_index, i32 reference, std::string& error) {
    if (array_index < 0 || (reference > 0 && size_t(reference) > pkg.exports.size()) ||
        (reference < 0 && size_t(-i64(reference)) > pkg.imports.size())) {
        error = "invalid property or object index"; return false;
    }
    const auto* prop = field_detail::property_declaration(pkg, exp, name, array_index);
    if (!reference) {
        if (field_detail::compatible_reference(pkg, prop, "ObjectProperty", 0)) return true;
        error = "non-nullable object reference: " + std::string(name); return false;
    }
    if (name == "DynamicHierarchy" && field_detail::reflected_class_path(pkg, exp.class_index) == "/Script/ControlRig.FKControlRig" &&
        !(exp.object_flags & 0x10u)) {
        error = "instance control rig hierarchy is rebuilt by the engine"; return false;
    }
    if (!prop || (prop->kind != "ObjectProperty" && prop->kind != "ClassProperty" && prop->kind != "WeakObjectProperty") ||
        (!prop->target.starts_with("/Script/") && !generated_type(*pkg.reflection, prop->target))) {
        error = "object assignment requires a matching reflected declaration: " + std::string(name); return false;
    }
    if (!field_detail::compatible_reference(pkg, prop, "ObjectProperty", reference)) {
        error = "unverified or incompatible object type for " + std::string(name) + "; expected " + prop->target; return false;
    }
    return true;
}

bool select_export(const PackageData& pkg, std::string_view selector, size_t& index, std::string& error) {
    if (pkg.exports.empty()) { error = "package has no exports"; return false; }
    if (selector.empty()) {
        if (pkg.exports.size() != 1) { error = "multiple exports; specify --export by index or unique name"; return false; }
        index = 0;
        return true;
    }
    if (selector.find_first_not_of("0123456789") == selector.npos) {
        size_t pos = 0;
        auto result = std::from_chars(selector.data(), selector.data() + selector.size(), pos);
        if (result.ec != std::errc{} || pos >= pkg.exports.size()) { error = "export index out of range"; return false; }
        index = pos;
        return true;
    }
    size_t pos = pkg.exports.size();
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        if (pkg.exports[i].object_name != selector) continue;
        if (pos != pkg.exports.size()) { error = "ambiguous export name; specify a numeric --export index"; return false; }
        pos = i;
    }
    if (pos == pkg.exports.size()) { error = "export not found: " + std::string(selector); return false; }
    index = pos;
    return true;
}

bool prepare_field_edit(const PackageData& pkg, size_t index, const FieldEdit& field,
                        ExportRewrite& out, std::string& error) {
    if (index >= pkg.exports.size() || field.array_index < -1 || !field.value_id || field.value_id >= field.values.values.size()) {
        error = "invalid export, array or value index"; return false;
    }
    const auto& exp = pkg.exports[index];
    TaggedPropertyBlock block;
    std::span<const u8> tail;
    if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error)) return false;
    ExportRewrite edit{index, exp.raw_tail};
    const size_t start = exp.raw_tail.size() - tail.size() - block.bytes_consumed;
    const bool linked = detail::linked_layout(pkg, exp, field.path);
    if (field.prune_empty_cache) {
        const auto& v = field.values.values[field.value_id];
        const bool empty = v.kind == ValueKind::Null || (v.kind == ValueKind::Ref && v.payload &&
            v.payload < field.values.refs.size() && field.values.format_ref(u32(v.payload)) == "null");
        const auto* decl = field_detail::property_declaration(pkg, exp, field.path, 0);
        const auto raw = std::span(exp.raw_tail).subspan(start, block.bytes_consumed);
        std::vector<u8> props;
        size_t owner, slot;
        if (!empty || field.array_index != 0 || field.expected_type != "ObjectProperty" || field.layouts ||
            !field.allow_container_changes || (field.undo && (!field.undo->removed_property(owner, slot) ||
            owner != index || slot != field.ordinal)) || !field_detail::edit_empty_cache(pkg, decl, block, raw,
            field.path, field.ordinal, field.undo != nullptr, {exp}, props)) {
            error = "expected one verified empty reference at its exact ordinal"; return false;
        }
        if (!field.undo) edit.removed_ordinal = field.ordinal;
        edit.bytes.resize(start);
        edit.bytes.insert(edit.bytes.end(), props.begin(), props.end());
        edit.bytes.insert(edit.bytes.end(), tail.begin(), tail.end());
    } else if (field.path == "Argument" && detail::threshold_pin(pkg) == i32(index + 1)) {
        if (!detail::texture_node_edit(pkg, field, edit, error)) {
            error = "expected a complete texture threshold signature and matching connections"; return false;
        }
    } else if (linked) {
        if (!detail::edit_layout(pkg, block, tail, field, edit, error)) return false;
    } else if (!field_bytes(pkg, exp, block, field, edit.bytes, start, 0, error, edit)) return false;
    if (field.undo) {
        if (!field.undo->reverses(pkg, edit)) { error = "inverse field edit requires the recorded package and export"; return false; }
        edit.undo_source = pkg.undo_source;
        for (auto& linked : edit.linked_exports) {
            if (!field.undo->reverses(pkg, linked)) { error = "linked export does not match the recorded edit"; return false; }
            linked.undo_source = pkg.undo_source;
        }
    }
    if (!linked) adjust_script(exp, tail.size(), edit);
    out = std::move(edit);
    return true;
}

bool export_ue_edit_model(std::span<const u8> original, std::string_view path, PackageEditView view,
                          Model& out, std::string& error, const CodecRegistry* codecs, const PackageReadOptions& opts,
                          SerializationContext* context) {
    PackageData pkg;
    if (!read_ue_uasset(original, pkg, error, opts)) {
        if (context) context->reset(0);
        return false;
    }
    return detail::project_edit(pkg, path, package_blake3(original), view, codecs, out, error, context);
}

static bool rewrite_model(std::span<const u8> original, std::string_view path, const Model& edited,
                           std::vector<u8>& out, std::string& error, const CodecRegistry* codecs,
                           const PackageReadOptions& opts) {
    if (!validate(edited, &error, {.max_depth = 256, .max_nodes = ValidateLimits::offline_max_nodes})) return false;
    if (edited.package_mounts_cnt) return detail::rewrite_asset(original, path, edited, out, error, codecs, opts);
    if (path.empty()) path = "/game/asset";
    const auto digest = package_blake3(original);
    if (edited.root_entries.empty() || text_member(edited, edited.root_entries.front(), "SourceBlake3") != digest) {
        error = "missing or mismatched SourceBlake3; export an edit view from the exact base package"; return false;
    }
    const auto mode = text_member(edited, edited.root_entries.front(), "EditMode");
    if (mode != "Raw" && mode != "Fields") { error = "unknown or missing edit mode"; return false; }
    const auto view = mode == "Raw" ? PackageEditView::Raw : PackageEditView::Fields;
    PackageData pkg;
    Model base;
    if (!read_ue_uasset(original, pkg, error, opts) ||
        !detail::project_edit(pkg, path, digest, view, codecs, base, error)) return false;
    if (base.root_entries.size() != edited.root_entries.size() || !base.frame_equals(edited)) {
        error = "package path, imports or root structure changed"; return false;
    }
    std::vector<ExportRewrite> edits;
    std::vector<std::string> names;
    const auto texture = view == PackageEditView::Fields ? detail::threshold_pin(pkg) : 0;
    if (texture) {
        const auto root = pkg.imports.size() + texture;
        const auto argument = [root](const Model& m) {
            const auto props = member(m, m.root_entries[root], "Properties");
            const auto entries = m.container_entries(m.body_container_of(props));
            return entries.size() > 1 ? m.value_of_entry(entries[1]) : 0u;
        };
        const auto before = argument(base), after = argument(edited);
        if (before && after && hash_value(base, before) != hash_value(edited, after) &&
            !prepare_field_edit(pkg, texture - 1, {"Argument", 0, "StructProperty", edited, after, nullptr, true, 1, opts.undo},
                                edits.emplace_back(), error)) return false;
    }
    const bool atomic = !edits.empty();
    for (size_t i = 0; !atomic && i < pkg.exports.size(); ++i) {
        const auto root = i + 1 + pkg.imports.size();
        auto id = edited.root_entries[root];
        if (hash_entry(base, base.root_entries[root]) == hash_entry(edited, id)) continue;
        ExportRewrite edit;
        edit.export_index = i;
        if (view == PackageEditView::Raw) {
            if (!apply_raw(pkg, edited, id, edit, error)) return false;
        } else if (!apply_fields(pkg, base, edited, root, codecs, edit, error, names, opts.undo)) return false;
        if (edit.bytes != pkg.exports[i].raw_tail) edits.push_back(std::move(edit));
    }
    if (edits.empty()) {
        if (opts.undo) { error = "undo requires a matching inverse edit"; return false; }
        if (!base.structural_equals(edited)) { error = "unsupported or unconsumed package edit"; return false; }
        std::vector<u8> copy(original.begin(), original.end());
        out.swap(copy);
        return true;
    }
    base = {};
    if (!names.empty()) {
        if (!edits.front().new_names.empty()) { error = "conflicting layout and field name additions"; return false; }
        edits.front().new_names = std::move(names);
    }
    const auto saved_hash = pkg.summary.saved_hash_hex;
    pkg = {};
    std::vector<u8> candidate;
    if (!rewrite_ue_uasset_exports(original, edits, candidate, error, opts, &pkg)) return false;
    pkg.summary.saved_hash_hex = saved_hash;
    Model check;
    if (!detail::project_edit(pkg, path, digest, view, codecs, check, error)) return false;
    if (!check.structural_equals(edited)) { error = "unsupported or unconsumed edit after package re-read"; return false; }
    out.swap(candidate);
    return true;
}

bool rewrite_ue_edit_model(std::span<const u8> original, std::string_view path, const Model& edited,
                           std::vector<u8>& out, std::string& error, const CodecRegistry* codecs,
                           const PackageReadOptions& opts) {
    if (!opts.receipt) return rewrite_model(original, path, edited, out, error, codecs, opts);
    if (opts.undo) { error = "cannot record and undo in the same operation"; return false; }
    PackageEditReceipt record;
    auto capture = opts;
    capture.receipt = &record;
    if (!rewrite_model(original, path, edited, out, error, codecs, capture)) return false;
    *opts.receipt = std::move(record);
    return true;
}

}
