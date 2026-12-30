#include "property_cli.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/atomic_write.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/dirty_manifest.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::ext::ue_asset;

struct Literal {
    Model model;
    u32 id = kNullId;
    std::string kind;
    std::vector<u8> wire;
    i32 reference = 0;

    template<class T> bool number(std::string_view input, std::string_view type) {
        T value{};
        const auto last = input.data() + input.size();
        const auto result = std::from_chars(input.data(), last, value);
        if (result.ec != std::errc{} || result.ptr != last) return false;
        if constexpr (std::is_floating_point_v<T>) {
            if (!std::isfinite(value)) return false;
            id = model.add_value({std::bit_cast<u64>(static_cast<double>(value)), 0, ValueKind::Float});
        } else if constexpr (std::is_same_v<T, u64>) {
            if (value > INT64_MAX) id = model.add_value({model.intern_string(input), 0, ValueKind::String});
            else id = model.add_value({value, 0, ValueKind::Int});
        } else id = model.add_value({static_cast<u64>(value), 0, ValueKind::Int});
        wire.resize(sizeof(T));
        std::memcpy(wire.data(), &value, sizeof(T));
        kind = type;
        return true;
    }

    bool parse(const PropertyCommand& args, const PackageData& pkg) {
        const auto& key = args.type;
        const auto& text = args.value;
        if (!args.has_value) return false;
        if (key == "i8") return number<std::int8_t>(text, "Int8Property");
        if (key == "i16") return number<std::int16_t>(text, "Int16Property");
        if (key == "i32") return number<i32>(text, "IntProperty");
        if (key == "i64") return number<i64>(text, "Int64Property");
        if (key == "u8") return number<u8>(text, "ByteProperty");
        if (key == "u16") return number<u16>(text, "UInt16Property");
        if (key == "u32") return number<u32>(text, "UInt32Property");
        if (key == "u64") return number<u64>(text, "UInt64Property");
        if (key == "f32") return number<float>(text, "FloatProperty");
        if (key == "f64") return number<double>(text, "DoubleProperty");
        if (key == "obj") {
            if (!number<i32>(text, "ObjectProperty")) return false;
            const auto ref = std::bit_cast<i64>(model.values[id].payload);
            if (ref < -static_cast<i64>(pkg.imports.size()) || ref > static_cast<i64>(pkg.exports.size())) return false;
            reference = static_cast<i32>(ref);
            if (!ref) id = model.add_value({});
            else {
                const auto& name = ref > 0 ? pkg.exports[ref - 1].object_name : pkg.imports[-ref - 1].object_name;
                const auto label = (ref > 0 ? "Export:" : "Import:") + std::to_string(ref) + ":" + name;
                id = model.add_value({model.intern_string(label), 0, ValueKind::String});
            }
            return true;
        }
        if (key == "str" || key == "name" || key == "enum") {
            kind = key == "str" ? "StrProperty" : key == "name" ? "NameProperty" : "EnumProperty";
            id = model.add_value({model.intern_string(text), 0, ValueKind::String});
            if (key == "str") wire = encode_fstring_bytes(text);
            return key == "str" || !text.empty();
        }
        if (key != "vsl" && key != "bool" && key != "layout") return false;
        if (key == "layout") kind = "StructProperty";
        std::string value = text;
        if (key == "bool") {
            kind = "BoolProperty";
            if (text == "true" || text == "1") value = "true";
            else if (text == "false" || text == "0") value = "false";
            else return false;
        }
        auto parsed = vsl::text::parse_text("Value = " + value + "\n");
        if (parsed.diags.has_errors() || parsed.model.root_entries.size() != 1 || !parsed.model.metadata_decls.empty()) return false;
        model = std::move(parsed.model);
        const auto& entry = model.entries[model.root_entries.front()];
        if (entry.mounts_cnt || entry.params || entry.typeargs_cnt || !entry.tail || model.tails[entry.tail].kind != TailKind::Bind) return false;
        id = model.value_of_entry(entry);
        return id != kNullId;
    }
};

bool insert_or_remove(const PropertyCommand& args, const BootstrapRegistry& reflection, size_t index,
                      std::vector<u8>& bytes, PackageData& pkg, Literal& literal, ExportRewrite& edit,
                      const PackageReadOptions& opts, std::string& error) {
    const bool add = args.command == "add-prop";
    const i32 subscript = std::max<i32>(args.array_index, 0);
    PropertyWriteSpec spec;
    spec.name = args.property;
    spec.array_index = subscript;
    TaggedProperty selection;
    selection.name = spec.name;
    if (selection.is_layout_selector() || spec.name == "Argument") {
        error = "layout selector requires a dedicated asset editor"; return false;
    }
    if (add) {
        if (args.type == "vsl" || args.type == "layout") { error = "add-prop requires a concrete scalar type"; return false; }
        const auto cls = asset_object_path(pkg, pkg.exports[index].class_index);
        const auto* prop = reflection.find_property(cls, spec.name);
        if (!prop || (!args.class_path.empty() && cls != args.class_path) ||
            static_cast<u32>(subscript) >= prop->array_dim || prop->kind != literal.kind) {
            error = "add-prop requires --bootstrap and a declared field with matching class, type and index";
            return false;
        }
        if (!build_type_nodes_from_bootstrap(*prop, spec.type_nodes, error)) return false;
        if (args.type == "obj" && !validate_object_assignment(pkg, pkg.exports[index], spec.name, subscript,
                                                               literal.reference, error)) return false;
        if (args.type == "enum") {
            const auto* enumeration = reflection.find_type(prop->target);
            if (!enumeration || enumeration->kind != "Enum" || std::ranges::none_of(enumeration->values, [&](const auto& item) {
                    return !item.hidden && item.name == args.value;
                }) ||
                pkg.summary.ue5_version >= 1012) {
                error = "adding enum requires a verified legacy enum and enumerator; modern tags require the underlying type";
                return false;
            }
        }
        if (args.type == "u8" && !prop->target.empty()) { error = "byte enum is not a numeric byte"; return false; }
        spec.payload = literal.wire;
        spec.bool_val = args.type == "bool" && (args.value == "true" || args.value == "1");
        std::vector<std::string> names;
        collect_required_names(spec, names);
        if (args.type == "name" || args.type == "enum") names.push_back(args.value);
        std::vector<i32> indices;
        if (!append_ue_uasset_names(bytes, names, bytes, indices, error, opts) ||
            !read_ue_uasset(bytes, pkg, error, opts) || index >= pkg.exports.size()) return false;
        if (args.type == "name" && !encode_fname_bytes(pkg, args.value, spec.payload, error)) return false;
        if (args.type == "enum" && !encode_enum_property_bytes(pkg, args.value, spec.payload, error)) return false;
    }
    const auto& exp = pkg.exports[index];
    TaggedPropertyBlock block;
    std::span<const u8> tail;
    if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error)) return false;
    auto matches = std::count_if(block.props.begin(), block.props.end(), [&](const auto& p) {
        return p.name == args.property && (args.array_index < 0 || p.array_index == subscript);
    });
    if ((add && matches != 0) || (!add && matches != 1)) {
        error = add ? "field already exists; use patch-prop" : "field missing or ambiguous; specify --array-index";
        return false;
    }
    size_t start = exp.raw_tail.size() - tail.size() - block.bytes_consumed;
    const auto slice = std::span<const u8>(exp.raw_tail).subspan(start, block.bytes_consumed);
    std::vector<u8> updated;
    if (add) {
        if (!add_or_replace_tagged_property(pkg, slice, spec, updated, error)) return false;
    } else {
        const auto selected = std::ranges::find_if(block.props, [&](const auto& p) {
            return p.name == args.property && (args.array_index < 0 || p.array_index == subscript);
        });
        if (!selected->can_remove()) { error = "cannot remove a protected or incompletely decoded property"; return false; }
        if (!remove_tagged_property(pkg, slice, args.property, updated, error, selected->array_index)) return false;
    }
    edit.export_index = index;
    edit.bytes.assign(exp.raw_tail.begin(), exp.raw_tail.begin() + static_cast<std::ptrdiff_t>(start));
    edit.bytes.insert(edit.bytes.end(), updated.begin(), updated.end());
    edit.bytes.insert(edit.bytes.end(), tail.begin(), tail.end());
    if (exp.script_end_offset) {
        edit.update_script_offsets = true;
        edit.script_start_offset = exp.script_start_offset;
        edit.script_end_offset = start + updated.size();
    }
    return true;
}

bool append_field_name(const PropertyCommand& args, size_t index, std::vector<u8>& bytes, PackageData& pkg,
                       const PackageReadOptions& opts, std::string& error) {
    const auto& exp = pkg.exports[index];
    TaggedPropertyBlock block;
    std::span<const u8> tail;
    if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error)) return false;
    std::string_view path = args.property;
    auto subscript = args.array_index;
    for (unsigned depth = 0; depth <= 16; ++depth) {
        const bool exact = !depth && args.ordinal != std::string_view::npos;
        const auto dot = exact && args.ordinal < block.props.size() && block.props[args.ordinal].name == path ? path.npos : path.find('.');
        const TaggedProperty* found = nullptr;
        for (size_t i = 0; i < block.props.size(); ++i) {
            if (exact && i != args.ordinal) continue;
            const auto& p = block.props[i];
            if (p.name != path.substr(0, dot) || (subscript >= 0 && p.array_index != subscript)) continue;
            if (found) { error = "ambiguous name property"; return false; }
            found = &p;
        }
        if (!found || found->type_nodes.empty() || (found->flags & 0x20)) { error = "missing name property"; return false; }
        if (dot != path.npos) {
            TaggedPropertyBlock child;
            if (found->type_nodes[0].name != "StructProperty" || (found->flags & 8) ||
                !decode_struct_fields(pkg, found->raw_value, child, error) || child.bytes_consumed != found->raw_value.size()) {
                error = "not a tagged structure"; return false;
            }
            block = std::move(child);
            path.remove_prefix(dot + 1);
            subscript = -1;
            continue;
        }
        if (found->type_display != "NameProperty" || found->raw_value.size() != 8 || found->opaque_value) {
            error = "expected a valid NameProperty"; return false;
        }
        u32 number;
        std::memcpy(&number, found->raw_value.data() + 4, 4);
        const auto suffix = number ? "_" + std::to_string(number - 1) : "";
        if (!args.value.ends_with(suffix)) { error = "FName edits must preserve the numeric suffix " + suffix; return false; }
        const auto name = args.value.substr(0, args.value.size() - suffix.size());
        if (std::ranges::find(pkg.names, name) != pkg.names.end()) return true;
        std::vector<i32> indices;
        return append_ue_uasset_names(bytes, std::span(&name, 1), bytes, indices, error, opts) && read_ue_uasset(bytes, pkg, error, opts);
    }
    error = "name property path too deep"; return false;
}

bool change(const PropertyCommand& args, const UeAssetExtension& extension,
            const PackageReadOptions& opts, std::string& error) {
    std::ifstream input(args.input, std::ios::binary);
    if (!input) { error = "cannot open input package"; return false; }
    std::vector<u8> bytes(std::istreambuf_iterator<char>(input), {});
    input.close();
    PackageData pkg;
    size_t index = 0;
    if (!read_ue_uasset(bytes, pkg, error, opts) || !select_export(pkg, args.selector, index, error)) return false;
    Literal literal;
    if (args.command != "rm-prop" && !literal.parse(args, pkg)) {
        error = "invalid --type or --value for " + args.type; return false;
    }
    ExportRewrite edit;
    FieldEdit field{args.property, args.array_index, literal.kind, literal.model, literal.id,
                    args.type == "layout" ? &extension.layouts() : nullptr, args.allow_container_changes, args.ordinal};
    if (args.command == "patch-prop") {
        if (args.type == "name" && !append_field_name(args, index, bytes, pkg, opts, error)) return false;
        if (!prepare_field_edit(pkg, index, field, edit, error)) return false;
    } else if (!insert_or_remove(args, extension.reflection(), index, bytes, pkg, literal, edit, opts, error)) return false;
    std::vector<u8> candidate;
    PackageData verify;
    if (!rewrite_ue_uasset_exports(bytes, std::span(&edit, 1), candidate, error, opts, &verify)) return false;
    const bool has_ar = pkg.summary.asset_registry_offset > 0;
    if (args.mark_dirty && !set_ue_uasset_custom_version(candidate, kVerySLCustomVersionGuidHex,
            has_ar ? kVerySLDirtyRescanAssetRegistry : kVerySLDirtyResavePackage, candidate, error, opts)) return false;
    if ((args.mark_dirty && !read_ue_uasset(candidate, verify, error, opts)) || verify.exports.size() != pkg.exports.size() ||
        verify.exports[index].raw_tail != edit.bytes) { error = "package re-read did not reproduce edit"; return false; }
    TaggedPropertyBlock block;
    std::span<const u8> tail;
    const auto& exp = verify.exports[index];
    if (!read_export_properties(verify, exp, exp.raw_tail, block, tail, error)) return false;
    if (args.command == "patch-prop") {
        ExportRewrite second;
        if (!prepare_field_edit(verify, index, field, second, error) || second.bytes != edit.bytes) {
            error = "edited value did not survive re-read"; return false;
        }
    } else {
        auto found = std::find_if(block.props.begin(), block.props.end(), [&](const auto& p) {
            return p.name == args.property && (args.array_index < 0 || p.array_index == args.array_index);
        });
        if ((args.command == "add-prop") != (found != block.props.end()) ||
            (found != block.props.end() && (found->type_nodes.empty() || found->type_nodes.front().name != literal.kind || found->opaque_value))) {
            error = "field presence or type did not survive re-read"; return false;
        }
        if (found != block.props.end()) {
            ExportRewrite check;
            if (!prepare_field_edit(verify, index, field, check, error) || check.bytes != edit.bytes) {
                error = "inserted value did not survive re-read"; return false;
            }
        }
    }
    DirtyManifest manifest;
    if (!args.dirty_manifest.empty()) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto status = fs::symlink_status(args.dirty_manifest, ec);
        if (status.type() != fs::file_type::not_found &&
            (!fs::is_regular_file(status) || !load_dirty_manifest(args.dirty_manifest, manifest, error))) {
            if (error.empty()) error = "invalid dirty manifest path";
            return false;
        }
        DirtyEntry entry;
        entry.package_path = args.output;
        entry.action = has_ar ? DirtyAction::RescanAssetRegistry : DirtyAction::ResavePackage;
        entry.reason = args.command + " " + exp.object_name + "." + args.property;
        entry.saved_hash_hex = verify.summary.saved_hash_hex;
        upsert_dirty_entry(manifest, std::move(entry));
    }
    AtomicWriteOptions write;
    write.history_dir = args.history_dir;
    write.max_history_per_asset = args.history_keep;
    std::vector<AtomicBatchItem> batch{{args.output, candidate}};
    std::string manifest_text;
    if (!args.dirty_manifest.empty()) {
        manifest_text = serialize_dirty_manifest(manifest);
        if (manifest_text.empty()) { error = "invalid dirty manifest; no files written"; return false; }
        batch.push_back({args.dirty_manifest, {reinterpret_cast<const u8*>(manifest_text.data()), manifest_text.size()}, false});
    }
    if (!atomic_write_batch(batch, error, write)) return false;
    if (has_ar) std::cerr << "warning: resave in editor if indexed tags changed\n";
    std::cout << (args.command == "patch-prop" ? "Patched " : args.command == "add-prop" ? "Added " : "Removed ")
              << exp.object_name << '.' << args.property << " (" << candidate.size() << " bytes)\n";
    return true;
}
}

int run_property_cli(const PropertyCommand& args, const UeAssetExtension& extension, const PackageReadOptions& opts) {
    std::string error;
    if (change(args, extension, opts, error)) return 0;
    std::cerr << "error: " << (error.empty() ? "unsupported property operation" : error) << '\n';
    return 1;
}
