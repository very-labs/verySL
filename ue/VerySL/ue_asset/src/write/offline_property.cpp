#include "offline_steps.hpp"

#include "bootstrap/reflection_flags.hpp"
#include "package/field_codec.hpp"
#include "package/name_parts.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::offline {
namespace {

bool append_names(State& s, const std::vector<std::string>& names) {
    if (std::ranges::all_of(names, [&](const auto& n) { return std::ranges::find(s.pkg.names, n) != s.pkg.names.end(); })) return true;
    if (s.verify) return s.fail("requested name missing from result");
    std::vector<i32> indices;
    std::vector<u8> next;
    return append_ue_uasset_names(s.bytes, names, next, indices, s.error, s.options.read) && s.commit(std::move(next));
}

bool prepare_names(State& s, const TaggedProperty& p, const Model& m, u32 id) {
    const auto& t = p.type_nodes;
    std::vector<std::string> names;
    const auto name = [&](u32 value) {
        if (!value || m.values[value].kind != ValueKind::String) return s.fail("expected a quoted FName");
        const auto text = m.str(static_cast<u32>(m.values[value].payload));
        if (text.empty() || text.size() >= 1024 || text.find('\0') != text.npos) return s.fail("invalid FName");
        names.emplace_back(field_detail::split_name(text).base);
        return true;
    };
    const auto& kind = t.front().name;
    if (kind == "NameProperty") {
        if (!name(id)) return false;
    } else if (m.values[id].kind == ValueKind::Container &&
               ((t.size() == 2 && (kind == "ArrayProperty" || kind == "SetProperty")) ||
                (t.size() == 3 && kind == "MapProperty"))) {
        for (auto item : m.container_entries(static_cast<u32>(m.values[id].payload))) {
            if (kind == "MapProperty") {
                const auto pair = m.container_entries(m.body_container_of(item));
                if (pair.size() != 2) return s.fail("expected key/value pair");
                for (size_t j = 0; j < 2; ++j)
                    if (t[j + 1].name == "NameProperty" && !name(m.value_of_entry(pair[j]))) return false;
            } else if (t[1].name == "NameProperty" && !name(m.value_of_entry(item))) return false;
        }
    }
    return append_names(s, names);
}

bool editable(const BootstrapProperty* prop, bool is_template, bool clear = false) {
    if (!prop) return false;
    const auto bits = reflection_flags(prop->flags).value_or(0);
    constexpr u64 forbidden = 0x00820000200a2000ULL; // transient, const, deprecated, instanced or non-serialized
    return (bits & 1) && !(bits & (forbidden | (is_template ? 0x800 : 0x10000) | (clear ? 0x02001000 : 0)));
}

bool insert_default(State& s, size_t index, std::string_view name, i32 subscript) {
    const auto* registry = s.pkg.reflection.get();
    if (s.verify || !registry || s.pkg.summary.ue5_version < 1012)
        return s.fail("missing serialized field: " + std::string(name) + " (adding a native scalar requires --bootstrap)");
    const auto* prop = registry->find_property(s.class_path(index), name);
    const bool is_template = (s.pkg.exports[index].object_flags & 0x30) != 0;
    if (!editable(prop, is_template) || prop->name != name ||
        (subscript < 0 ? prop->array_dim != 1 : prop->array_dim <= 1 || u32(subscript) >= prop->array_dim))
        return s.fail("no matching editable declaration: " + std::string(name));
    PropertyWriteSpec spec;
    spec.name = name;
    spec.array_index = std::max<i32>(subscript, 0);
    if (!build_type_nodes_from_bootstrap(*prop, spec.type_nodes, s.error)) return false;
    const auto& type = prop->kind;
    if (type == "IntProperty" || type == "FloatProperty" || type == "StrProperty" || type == "ArrayProperty") spec.payload.resize(4);
    else if (type == "Int64Property" || type == "DoubleProperty" || type == "SetProperty" || type == "MapProperty") spec.payload.resize(8);
    else if (type != "BoolProperty" && type != "NameProperty") return s.fail("unsupported missing field type: " + type);
    const bool map = type == "MapProperty";
    if (map || type == "SetProperty" || type == "ArrayProperty") {
        if (spec.type_nodes.size() != (map ? 3 : 2) || subscript >= 0) return s.fail("unsupported missing container shape");
        for (size_t j = 1; j < spec.type_nodes.size(); ++j) {
            const auto& element = spec.type_nodes[j].name;
            if (element != "NameProperty" && element != "StrProperty" && element != "IntProperty" &&
                element != "BoolProperty" && element != "Int64Property") return s.fail("unsupported missing element type");
        }
    } else if (spec.type_nodes.size() != 1) return s.fail("unsupported missing property layout");
    std::vector<std::string> names;
    collect_required_names(spec, names);
    if (!append_names(s, names)) return false;
    if (type == "NameProperty" && !encode_fname_bytes(s.pkg, "None", spec.payload, s.error)) return false;
    const auto& exp = s.pkg.exports[index];
    TaggedPropertyBlock props;
    std::span<const u8> tail;
    if (!read_export_properties(s.pkg, exp, exp.raw_tail, props, tail, s.error)) return false;
    const size_t begin = exp.raw_tail.size() - tail.size() - props.bytes_consumed;
    const auto block = std::span<const u8>(exp.raw_tail).subspan(begin, props.bytes_consumed);
    std::vector<u8> updated;
    if (!add_or_replace_tagged_property(s.pkg, block, spec, updated, s.error)) return false;
    ExportRewrite edit{index, {exp.raw_tail.begin(), exp.raw_tail.begin() + std::ptrdiff_t(begin)}};
    edit.bytes.insert(edit.bytes.end(), updated.begin(), updated.end());
    edit.bytes.insert(edit.bytes.end(), tail.begin(), tail.end());
    if (exp.script_end_offset) {
        edit.update_script_offsets = true;
        edit.script_start_offset = exp.script_start_offset;
        edit.script_end_offset = begin + updated.size();
    }
    return s.rewrite(std::span(&edit, 1));
}

bool reference(State& s, size_t index, const TaggedProperty& p, std::string_view path) {
    if (p.type_nodes.size() != 1 || p.type_nodes[0].name != "ObjectProperty" || p.raw_value.size() != 4 || p.opaque_value)
        return s.fail("expected a serialized strong object reference");
    i32 old;
    std::memcpy(&old, p.raw_value.data(), 4);
    const bool clear = path == "None";
    if (clear ? !old : asset_object_path(s.pkg, old, s.plan.package) == path) return true;
    if (s.verify) return s.fail("reference does not match the requested path");
    const auto* reflected = s.pkg.reflection ? s.pkg.reflection->find_property(s.class_path(index), p.name) : nullptr;
    if (!editable(reflected, (s.pkg.exports[index].object_flags & 0x30) != 0, clear) || reflected->kind != "ObjectProperty")
        return s.fail("changing a reference requires a compatible editable --bootstrap property");
    i32 target = 0;
    if (!clear) {
        if (!s.options.read_dependency) return s.fail("use --mount for the referenced package");
        std::vector<u8> dependency, next;
        if (!s.options.read_dependency(path, dependency, s.error) ||
            !ensure_ue_uasset_import(s.bytes, index, old, path, dependency, next, target, s.error) || !s.commit(std::move(next))) return false;
        if (!target || asset_object_path(s.pkg, target, s.plan.package) != path) return s.fail("invalid resolved import path");
    }
    auto parsed = text::parse_text("Object = " + field_detail::object_ref(s.pkg, target));
    if (parsed.diags.has_errors() || parsed.model.root_entries.size() != 1) return s.fail("invalid object literal");
    return s.set(index, p.name, parsed.model, parsed.model.value_of_entry(parsed.model.root_entries[0]), p.array_index);
}

bool modify(State& s, size_t index, const ApplyStep& step, const TaggedProperty& p, i32 subscript) {
    const auto& type = p.type_nodes.front().name;
    if (step.kind == "Reference") return reference(s, index, p, step.get("Path"));
    if (std::ranges::any_of(p.type_nodes, [](const auto& t) {
            return t.name.ends_with("ObjectProperty") || t.name.ends_with("ClassProperty") || t.name == "InterfaceProperty";
        })) return s.fail("object references require a dedicated operation");
    const auto& source = s.plan.values;
    u32 id = step.value_id;
    if (!id || id >= source.values.size() || p.is_object_reference() || p.opaque_value || p.has_opaque_children)
        return s.fail("expected an editable non-object field; use Reference for strong references");
    Model scratch;
    const Model* model = &source;
    const bool element = type == "ArrayProperty" && subscript >= 0;
    if (element || type == "TextProperty") {
        auto parsed = text::parse_text("Old = " + p.vsl_value);
        if (parsed.diags.has_errors() || parsed.model.root_entries.size() != 1) return s.fail("cannot project the previous field");
        scratch = std::move(parsed.model);
        const auto root = scratch.root_entries[0];
        const auto entries = scratch.container_entries(scratch.body_container_of(root));
        u32 replace = 0;
        if (element) {
            if (size_t(subscript) >= entries.size()) return s.fail("array index out of range");
            replace = entries[subscript];
        } else {
            if (source.values[id].kind != ValueKind::String) return s.fail("expected an FText source string");
            for (auto child : entries) {
                const auto key = scratch.format_ref(scratch.entries[child].head);
                if (key == "Source" || key == "Invariant") replace = child;
            }
            if (!replace) return s.fail("only Base and invariant FText are editable");
            if (scratch.format_ref(scratch.entries[replace].head) == "Source") {
                const auto& old = scratch.values[scratch.value_of_entry(replace)];
                if (old.kind != ValueKind::String) return s.fail("missing FText source");
                if (scratch.str(u32(old.payload)) != source.str(u32(source.values[id].payload))) s.text_changed = true;
            }
        }
        const auto replacement = scratch.clone_value_from(source, id);
        scratch.tails[scratch.entries[replace].tail].a = replacement;
        id = scratch.value_of_entry(root);
        model = &scratch;
    } else if (type == "MapProperty" && source.values[id].kind == ValueKind::Container) {
        auto pair = text::parse_text("Pair = { key = 0, val = 0 }");
        scratch = std::move(pair.model);
        id = scratch.clone_value_from(source, id);
        const auto keys = scratch.container_entries(scratch.body_container_of(scratch.root_entries[0]));
        for (auto item : scratch.container_entries(static_cast<u32>(scratch.values[id].payload))) {
            const auto cid = scratch.body_container_of(item);
            auto fields = scratch.container_entries(cid);
            if (!cid || fields.size() != 2 || scratch.containers[cid].kind != ContainerKind::Bracket)
                return s.fail("expected a list of [key, value] pairs");
            scratch.containers[cid].kind = ContainerKind::Brace;
            scratch.containers[cid].role = ContainerRole::Object;
            for (size_t j = 0; j < 2; ++j) {
                auto& field = scratch.entries[fields[j]];
                field.head = scratch.entries[keys[j]].head;
                scratch.tails[field.tail].kind = TailKind::Bind;
            }
        }
        model = &scratch;
    }
    return prepare_names(s, p, *model, id) && s.set(index, p.name, *model, id, p.array_index);
}

}

bool property(State& s, const ApplyStep& step) {
    const auto name = step.get("Field");
    static constexpr std::string_view protected_fields[]{
        "ClassGeneratedBy", "GeneratedClass", "ParentClass", "Parent", "Slot", "Content", "Slots", "RootWidget", "WidgetTree",
        "SimpleConstructionScript", "StateId", "ParameterStateId", "BlueprintSystemVersion", "BlueprintType", "SkeletonGeneratedClass",
        "RowStruct", "RowStructPathName", "FunctionReference", "CustomFunctionName", "VariableReference", "NodePosX", "NodePosY",
        "ScalarParameterValues", "VectorParameterValues", "TextureParameterValues", "CachedExpressionData", "CachedReferencedTextures",
        "ExpressionCollection", "EditorOnlyData", "NewVariables", "UbergraphPages", "FunctionGraphs", "Nodes", "ChildNodes"
    };
    if (name.empty() || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != name.npos ||
        name.ends_with("Guid") || name.ends_with("GUID") || std::ranges::find(protected_fields, name) != std::end(protected_fields))
        return s.fail("protected or invalid field name");
    i32 subscript = -1;
    if (const auto arg = step.get("Index"); !arg.empty()) {
        const auto r = std::from_chars(arg.data(), arg.data() + arg.size(), subscript);
        if (r.ec != std::errc{} || r.ptr != arg.data() + arg.size() || subscript < 0) return s.fail("invalid array index");
    }
    const auto* targets = s.find(step.get("Target"));
    if (!targets || targets->empty()) return s.fail("missing target binding");
    for (const auto index : *targets) {
        const auto path = s.class_path(index);
        const auto* registry = s.pkg.reflection.get();
        const auto* prop = registry ? registry->find_property(path, name) : nullptr;
        const bool structural = path.ends_with("Blueprint") || path == "/Script/Engine.DataTable" ||
                                path == "/Script/Engine.MaterialInstanceConstant" || path.starts_with("/Script/BlueprintGraph.K2Node_");
        if ((structural || (registry && registry->find_type(path))) &&
            (!editable(prop, (s.pkg.exports[index].object_flags & 0x30) != 0) || prop->name != name))
            return s.fail("requires an editable declaration in --bootstrap: " + std::string(name));
        TaggedPropertyBlock block;
        if (!s.properties(index, block)) return false;
        const auto select = [&]() -> const TaggedProperty* {
            const TaggedProperty* found = nullptr;
            for (const auto& p : block.props) {
                if (p.name != name || p.type_nodes.empty()) continue;
                if (subscript >= 0 && p.type_nodes.front().name != "ArrayProperty" && subscript != p.array_index) continue;
                if (found) return nullptr;
                found = &p;
            }
            return found;
        };
        const auto* field = select();
        if (!field && step.kind == "Set" && std::ranges::none_of(block.props, [&](const auto& p) { return p.name == name; })) {
            if (!insert_default(s, index, name, subscript)) return false;
            block = {};
            if (!s.properties(index, block)) return false;
            field = select();
        }
        if (!field || field->is_layout_selector()) return s.fail("missing, ambiguous or protected field: " + std::string(name));
        const bool dynamic = field->type_nodes.front().name == "ArrayProperty";
        if (prop && prop->kind != field->type_nodes.front().name) return s.fail("property declaration differs from saved type");
        if (subscript >= 0 && !dynamic && (!prop || prop->array_dim <= 1 || u32(subscript) >= prop->array_dim))
            return s.fail("Index requires an array or a reflected fixed array element");
        if ((subscript < 0 || dynamic) && (field->array_index || (prop && prop->array_dim != 1)))
            return s.fail("fixed arrays require an explicit Index");
        if (!modify(s, index, step, *field, subscript)) return false;
    }
    return true;
}

}
