#include "offline_steps.hpp"

#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/table_codec.hpp"
#include "vsl/model/validate.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::offline {

bool State::fail(std::string reason) {
    error = std::move(reason);
    return false;
}

bool State::bind(const ApplyStep& step, Targets indices) {
    if (indices.empty() || std::ranges::any_of(indices, [&](auto i) { return i >= pkg.exports.size(); }) ||
        !bindings.emplace(step.id, std::move(indices)).second) return fail("invalid or duplicate binding: " + step.id);
    return true;
}

const Targets* State::find(std::string_view id) const {
    const auto it = bindings.find(id.empty() ? "Asset" : id);
    return it == bindings.end() ? nullptr : &it->second;
}

std::string State::class_path(size_t index) const {
    if (index >= pkg.exports.size()) return {};
    return asset_object_path(pkg, pkg.exports[index].class_index, plan.package);
}

bool State::properties(size_t index, TaggedPropertyBlock& out) {
    if (index >= pkg.exports.size()) return fail("export index out of range");
    const auto& exp = pkg.exports[index];
    std::span<const u8> tail;
    return read_export_properties(pkg, exp, exp.raw_tail, out, tail, error);
}

bool State::commit(std::vector<u8> next) {
    if (next == bytes) return true;
    if (verify) return fail("serialized result does not satisfy the plan");
    PackageData parsed;
    if (!read_ue_uasset(next, parsed, error, options.read)) return false;
    if (parsed.summary.folder_name != plan.package || parsed.exports.size() != pkg.exports.size() ||
        parsed.imports.size() < pkg.imports.size() || parsed.names.size() < pkg.names.size() ||
        !std::equal(pkg.names.begin(), pkg.names.end(), parsed.names.begin())) return fail("name or object table identity changed");
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        const auto& a = pkg.exports[i];
        const auto& b = parsed.exports[i];
        if (a.class_index != b.class_index || a.object_name != b.object_name || a.outer_index != b.outer_index ||
            a.object_flags != b.object_flags || a.template_index != b.template_index || a.super_index != b.super_index)
            return fail("existing export identity changed");
    }
    for (size_t i = 0; i < pkg.imports.size(); ++i) {
        const auto& a = pkg.imports[i];
        const auto& b = parsed.imports[i];
        if (a.class_name != b.class_name || a.class_package != b.class_package || a.object_name != b.object_name ||
            a.outer_index != b.outer_index || a.package_name != b.package_name || a.is_optional != b.is_optional)
            return fail("existing import identity changed");
    }
    bytes = std::move(next);
    pkg = std::move(parsed);
    return true;
}

bool State::rewrite(std::span<const ExportRewrite> edits) {
    if (std::ranges::all_of(edits, [&](const auto& e) {
            return e.export_index < pkg.exports.size() && pkg.exports[e.export_index].raw_tail == e.bytes && !e.update_script_offsets;
        })) return true;
    if (verify) return fail("field value differs after reloading the edited package");
    std::vector<u8> next;
    return rewrite_ue_uasset_exports(bytes, edits, next, error, options.read) && commit(std::move(next));
}

bool State::set(size_t index, std::string_view field, const Model& model, u32 id, i32 subscript) {
    ExportRewrite edit;
    const FieldEdit spec{field, subscript, {}, model, id, nullptr, true};
    return prepare_field_edit(pkg, index, spec, edit, error) && rewrite(std::span(&edit, 1));
}

namespace {

bool invalidate_text_cache(State& s) {
    RealPackageLayout layout;
    if (!inspect_writable_package_layout(s.bytes, layout, s.error, s.options.read)) return false;
    const auto pos = layout.gatherable_text_count_pos;
    const auto offset = layout.gatherable_text_offset;
    if (!pos || !layout.package_flags_pos || pos + 8 > layout.total_header_size || layout.package_flags_pos + 4 > pos ||
        layout.gatherable_text_count < 0 || offset < 0 || u64(offset) > layout.total_header_size ||
        (layout.gatherable_text_count && (!offset || u64(offset) < layout.name_map_end || u64(offset) == layout.total_header_size)))
        return s.fail("unsupported localization cache layout");
    const u32 flags = s.pkg.summary.package_flags | 0x00040000u;
    std::memcpy(s.bytes.data() + layout.package_flags_pos, &flags, sizeof(flags));
    std::memset(s.bytes.data() + pos, 0, 8);
    if (!update_package_saved_hash(s.bytes, layout)) return s.fail("failed to invalidate localization cache");
    return true;
}

bool setup(State& s) {
    if (!read_ue_uasset(s.bytes, s.pkg, s.error, s.options.read)) return false;
    const auto& path = s.plan.package;
    if (!path.starts_with("/Game/") || s.pkg.summary.folder_name != path)
        return s.fail("offline plans require the exact package name in the source summary");
    const auto name = path.substr(path.rfind('/') + 1);
    bool found = false;
    for (size_t i = 0; i < s.pkg.exports.size(); ++i) {
        const auto& e = s.pkg.exports[i];
        if (e.outer_index || e.object_name != name) continue;
        if (found || !(e.object_flags & 1) || s.class_path(i) != s.plan.asset_class)
            return s.fail("ambiguous primary asset or unexpected class");
        found = true;
        s.asset = i;
    }
    if (!found) return s.fail("missing primary asset");
    s.bindings.clear();
    s.bindings["Asset"] = {s.asset};
    if (!s.plan.row_struct.empty()) {
        DataTablePage page;
        if (!read_data_table_page(s.pkg, s.pkg.exports[s.asset], 0, 0, page, s.error)) return false;
        if (asset_object_path(s.pkg, page.row_struct_index, path) != s.plan.row_struct)
            return s.fail("DataTable RowStruct mismatch");
    }
    if (s.plan.asset_class == "/Script/Engine.Blueprint" || s.plan.asset_class == "/Script/UMGEditor.WidgetBlueprint") {
        TaggedPropertyBlock props;
        if (!s.properties(s.asset, props)) return false;
        auto reference = [&](const char* field) {
            i32 ref = 0;
            for (const auto& p : props.props) if (p.name == field) {
                if (ref || !p.is_object_reference() || p.raw_value.size() != sizeof(ref)) return i32(0);
                std::memcpy(&ref, p.raw_value.data(), sizeof(ref));
            }
            return ref;
        };
        if (!s.plan.parent.empty() && asset_object_path(s.pkg, reference("ParentClass"), path) != s.plan.parent)
            return s.fail("unexpected blueprint parent");
        const i32 generated = reference("GeneratedClass");
        if (generated > 0 && size_t(generated) <= s.pkg.exports.size() && s.pkg.exports[generated - 1].object_name == name + "_C") {
            for (size_t i = 0; i < s.pkg.exports.size(); ++i) {
                const auto& e = s.pkg.exports[i];
                if (!e.outer_index && e.class_index == generated && (e.object_flags & 0x10) && e.object_name == "Default__" + name + "_C" &&
                    !s.bindings.emplace("CDO", Targets{i}).second) return s.fail("ambiguous class default object");
            }
        }
    }
    return true;
}

bool run(State& s, const ApplyStep& step) {
    const auto& k = step.kind;
    if (k == "Set" || k == "Reference") return property(s, step);
    if (k == "NativeSet") return native(s, step);
    if (k == "Widget" || k == "Slot" || k == "Component" || k == "Subobject") return objects(s, step);
    if (k == "Expression" || k == "Connect" || k == "Reconnect" || k == "Parent" || k == "Parameter") return material(s, step);
    if (k == "Event" || k == "Call" || k == "Variable" || k == "Link" || k == "Disconnect") return graph(s, step);
    return s.fail("unsupported offline operation: " + k);
}

}
}

namespace vsl::ext::ue_asset {

bool apply_offline(std::span<const u8> source, const ApplyPlan& plan, std::vector<u8>& output,
                   std::string& error, const OfflineOptions& options) {
    error.clear();
    if (source.empty() || plan.steps.empty() || plan.source_blake3 != package_blake3(source)) {
        error = "a nonempty plan bound to this exact source package is required";
        return false;
    }
    if (!validate(plan.values, &error, {.max_depth = 128})) return false;
    RealPackageLayout layout;
    if (!inspect_writable_package_layout(source, layout, error, options.read)) return false;
    offline::State state{plan, options, error, {source.begin(), source.end()}, {}, 0, false, {}};
    if (!offline::setup(state)) return false;
    if (plan.asset_class == "/Script/Engine.DataTable" && std::ranges::any_of(plan.steps, [](const auto& step) {
            return step.kind == "Row" || step.kind == "RemoveRow";
        })) {
        std::vector<u8> result;
        if (!rewrite_data_table_rows(source, plan, result, error, options.read) || !state.commit(std::move(result))) return false;
    } else {
        for (int pass = 0; pass < 2; ++pass) {
            state.verify = pass != 0;
            if (state.verify) {
                if (state.text_changed && !offline::invalidate_text_cache(state)) return false;
                if (!offline::setup(state)) return false;
            }
            for (size_t i = 0; i < plan.steps.size();) {
                const auto& step = plan.steps[i];
                const auto start = i;
                while (i < plan.steps.size() && (plan.steps[i].kind == "StringEntry" || plan.steps[i].kind == "RemoveString")) ++i;
                const bool ok = i == start ? offline::run(state, plan.steps[i++])
                                          : offline::string_entries(state, std::span(plan.steps).subspan(start, i - start));
                if (!ok) {
                    error = step.id + " (" + step.kind + (state.verify ? ", verify" : "") + "): " + error;
                    return false;
                }
            }
        }
    }
    if (!inspect_writable_package_layout(state.bytes, layout, error, options.read)) return false;
    if (state.text_changed && (layout.gatherable_text_count || layout.gatherable_text_offset ||
        !(state.pkg.summary.package_flags & 0x00040000u))) return state.fail("localization cache still active after text change");
    output = std::move(state.bytes);
    return true;
}

}
