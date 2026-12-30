#pragma once

#include "offline_mutation.hpp"
#include "../src/package/asset_view.hpp"
#include "../src/package/material_input.hpp"
#include "../src/package/name_parts.hpp"
#include "../src/package/pcg_selector.hpp"
#include "../src/package/projection.hpp"
#include "../src/package/reference_import.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/local_export.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <iostream>
#include <istream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace offline {

struct FieldKey {
    std::string owner, name, type;
    auto operator<=>(const FieldKey&) const = default;
};

struct PathKey {
    std::string path, signature, operation;
    auto operator<=>(const PathKey&) const = default;
};

struct Evidence {
    std::string status, reason, source, last_attempt;
    std::string target, target_source, curve_source;
    std::string effect, preparation, result_digest, expected_digest;
    size_t object = 0, property = 0;
    u32 value = 0;
    u64 seen = 0, attempts = 0, refused = 0, batch = 1;
    size_t names_added = 0;
    bool structural = false, receipt = false, relocated = false;

    bool existing_object() const { return target.starts_with("Import:") || target.starts_with("Export:"); }
};

struct FieldPaths {
    u64 count = 0;
    std::map<PathKey, Evidence> paths;
};

inline Model parse_value(const std::string& value) {
    auto result = text::parse_text("V = " + value);
    if (result.diags.has_errors() || result.model.root_entries.size() != 1)
        throw std::runtime_error("invalid projected field text");
    return std::move(result.model);
}

inline u32 root_value(const Model& m) { return m.value_of_entry(m.root_entries.at(0)); }

inline std::string path_component(const TaggedProperty& p) {
    std::string name;
    for (char c : p.name) {
        if (c == '.' || c == '[' || c == ']' || c == '\\') name += '\\';
        name += c;
    }
    if (p.array_index) name += '[' + std::to_string(p.array_index) + ']';
    return name;
}

inline std::string type_signature(const TaggedProperty& p) {
    auto type = p.type_display;
    if (!p.struct_guid.empty() && p.struct_guid.find_first_not_of('0') != std::string::npos) type += '#' + p.struct_guid;
    return type;
}

inline std::string protected_reason(const TaggedProperty& p) {
    if (p.flags & 0x20) return "skipped value";
    if (p.opaque_value) return "opaque value";
    if (p.is_layout_selector() && !field_detail::editable_layout(p)) return "layout selector";
    return {};
}

struct AssetReplay {
    const CodecRegistry& codecs;
    bool fields_only = false;
    bool solo = false;
    bool relocated_import = false;
    bool records = false;
    bool prune = false;
    std::map<std::string, std::vector<u8>> targets;
    i32 imported = 0;
    i32 curve = 0;
    const PackageImportReceipt* import_receipt = nullptr;
    const PackageImportReceipt* curve_receipt = nullptr;
    const LocalExportReceipt* local_receipt = nullptr;
    const PackageSoftPathReceipt* soft_receipt = nullptr;
    Bytes initial;
    std::map<std::string, std::set<std::pair<size_t, size_t>>> selected;
    std::string source, digest;
    Model base;
    struct Patch {
        Evidence* row;
        u32 replacement;
        size_t offset;
        std::vector<u8> bytes;
    };
    std::vector<Patch> patches;
    Model replacements;

    explicit AssetReplay(const CodecRegistry& c) : codecs(c) {}

    bool restore_import(Bytes prepared, std::string& error) const {
        if (!import_receipt && !local_receipt && !soft_receipt) return true;
        std::vector<u8> restored;
        if (soft_receipt) {
            if (!soft_receipt->restore(prepared, restored, error)) return false;
        } else if (local_receipt) {
            if (!local_receipt->restore(prepared, restored, error)) return false;
        } else if (!import_receipt->restore(prepared, restored, error)) return false;
        if (curve_receipt) {
            std::vector<u8> source_bytes;
            if (!curve_receipt->restore(restored, source_bytes, error)) return false;
            restored.swap(source_bytes);
        }
        if (std::ranges::equal(restored, initial)) return true;
        error = "import inverse changed the source package";
        return false;
    }

    void add(Evidence& row, const Model& edited, Bytes before, Bytes after) {
        size_t first = 0, last = before.size();
        while (first < last && before[first] == after[first]) ++first;
        while (last > first && before[last - 1] == after[last - 1]) --last;
        patches.push_back({&row, replacements.clone_value_from(edited, row.value), first, {after.begin() + first, after.begin() + last}});
    }

    std::string check(const std::string& file, const PackageReadOptions& opts, const PackageData& pkg, Bytes bytes,
                      const PackageData& fresh, Bytes output, std::string& error, bool recorded = false) {
        if (file != source) {
            digest = package_blake3(bytes);
            if (!detail::project_asset(pkg, {}, digest, &codecs, base, error)) return "failed";
            source = file;
        }
        Model edited;
        if (!detail::project_asset(fresh, {}, digest, &codecs, edited, error)) return "unprojectable";
        if (base.structural_equals(edited)) { error = "no visible change"; return "hidden"; }
        PackageEditReceipt receipt;
        auto apply = [&](Bytes input, const Model& model, Bytes expected, bool inverse) -> std::string {
            auto parsed = text::parse_text(text::print_model(model));
            if (parsed.diags.has_errors() || !parsed.model.structural_equals(model)) {
                error = "asset text mismatch"; return "failed";
            }
            const auto decoded = wire::decode(wire::encode(parsed.model), {.max_nodes = ValidateLimits::offline_max_nodes});
            if (!decoded.structural_equals(model)) { error = "asset binary mismatch"; return "failed"; }
            std::vector<u8> result{42};
            auto options = opts;
            if (recorded && inverse) options.undo = &receipt;
            else if (recorded) options.receipt = &receipt;
            if (!rewrite_ue_edit_model(input, {}, decoded, result, error, &codecs, options)) {
                if (!error.empty() && result == std::vector<u8>{42}) return "rejected";
                error = "non-atomic asset rejection"; return "failed";
            }
            if (!std::ranges::equal(result, expected)) { error = "asset and field rewrite differ"; return "failed"; }
            if (inverse && !restore_import(result, error)) return "failed";
            return "verified";
        };
        auto status = apply(bytes, edited, output, false);
        if (status != "verified") return status;
        edited = {};
        if (!detail::project_asset(pkg, {}, package_blake3(output), &codecs, edited, error) || apply(output, edited, bytes, true) != "verified") {
            error = "asset inverse: " + error; return "failed";
        }
        error = recorded ? "asset and field bytes match with receipt" : "asset and field bytes match";
        return "verified";
    }

    bool matches(const TaggedPropertyBlock& before, const PackageData& fresh, size_t index, std::span<const Patch> group) const {
        TaggedPropertyBlock after;
        const auto& e = fresh.exports.at(index);
        Bytes tail;
        std::string error;
        if (!read_export_properties(fresh, e, e.raw_tail, after, tail, error) || after.props.size() != before.props.size()) return false;
        while (!group.empty()) {
            const auto ordinal = group.front().row->property;
            const auto& p = after.props.at(ordinal);
            if (p.opaque_value || p.name != before.props.at(ordinal).name) return false;
            auto expected = parse_value(before.props[ordinal].vsl_value);
            do {
                const auto& patch = group.front();
                const auto replacement = expected.clone_value_from(replacements, patch.replacement);
                expected.values.at(patch.row->value) = expected.values.at(replacement);
                group = group.subspan(1);
            } while (!group.empty() && group.front().row->property == ordinal);
            if (!expected.structural_equals(parse_value(p.vsl_value))) return false;
        }
        return true;
    }

    void flush(const PackageReadOptions& opts, const PackageData& pkg, Bytes bytes, size_t index,
               const TaggedPropertyBlock& block, Counts& issues) {
        if (patches.empty()) return;
        const auto verify = [&](const auto& self, std::span<const Patch> group) -> void {
            const auto split = [&] {
                const auto mid = group.size() / 2;
                self(self, group.first(mid));
                self(self, group.subspan(mid));
            };
            ExportRewrite edit{index, pkg.exports[index].raw_tail};
            size_t end = 0;
            for (const auto& patch : group) {
                if (patch.bytes.empty()) throw std::runtime_error("empty asset edit");
                if (patch.offset < end) return split();
                std::copy(patch.bytes.begin(), patch.bytes.end(), edit.bytes.begin() + patch.offset);
                end = patch.offset + patch.bytes.size();
            }
            std::vector<u8> output;
            PackageData fresh;
            std::string error;
            if (!rewrite_ue_uasset_exports(bytes, std::span(&edit, 1), output, error, opts) ||
                !read_ue_uasset(output, fresh, error, opts) || fresh.exports.at(index).raw_tail != edit.bytes ||
                !matches(block, fresh, index, group)) {
                if (group.size() > 1) return split();
                throw std::runtime_error("asset batch: " + error);
            }
            auto result = check(group.front().row->source, opts, pkg, bytes, fresh, output, error);
            if (result != "verified" && group.size() > 1 && error != "non-atomic asset rejection") return split();
            if (result == "failed") ++issues[error];
            for (const auto& patch : group) {
                patch.row->status = result;
                patch.row->reason = error;
                patch.row->refused = result == "rejected";
                patch.row->batch = group.size();
            }
        };
        std::ranges::sort(patches, {}, &Patch::offset);
        verify(verify, patches);
        patches.clear();
        replacements = {};
    }
};

struct FieldProbe {
    const PackageData& pkg;
    Bytes bytes;
    const PackageReadOptions& opts;
    const std::string& source;
    size_t index, ordinal;
    const TaggedPropertyBlock& block;
    const TaggedProperty& p;
    Counts& issues;
    FieldPaths& field;
    Model original;
    struct Tag {
        std::string name, signature, guard;
        std::vector<PropertyTypeNode> type;
    };
    std::map<u32, Tag> tags;
    std::map<u32, std::string> elements;
    u32 current = 0;
    AssetReplay* replay = nullptr;
    std::map<u32, const BootstrapProperty*> references{};
    bool use_receipt = false;
    bool remap_format = false;
    std::string_view permutation{};

    Evidence& observe(const PathKey& key) {
        auto& row = field.paths[key];
        ++row.seen;
        return row;
    }

    bool pending(const Evidence& row) const {
        return row.status != "verified" && row.status != "failed" && row.status != "guarded" &&
               row.last_attempt != source && (row.status != "rejected" || row.attempts < 8);
    }

    void record(Evidence& row, std::string status, std::string reason = {}) const {
        if (row.status == "failed" || (row.status == "verified" && status != "failed")) return;
        if (status == "rejected" || status == "blocked") ++row.refused;
        if (status == "failed") {
            if (++issues[reason] <= 3) std::cerr << source << ':' << index << ':' << p.name << ": " << reason << '\n';
        } else if (!row.status.empty() && (status == row.status || status == "unavailable" || status == "protected")) return;
        row.status = std::move(status);
        row.reason = std::move(reason);
        row.source = source;
        row.object = index;
        row.property = ordinal;
        row.value = current;
    }

    bool pruning_root() const { return replay && replay->prune && current == root_value(original); }

    bool texture_group(const ExportRewrite& edit, const PackageData& fresh, Bytes result) const {
        std::string error;
        auto rejects = [&](const ExportRewrite& incomplete) {
            std::vector<u8> copy{42};
            error.clear();
            return !rewrite_ue_uasset_exports(bytes, std::span(&incomplete, 1), copy, error, opts) && !error.empty() && copy == std::vector<u8>{42};
        };
        auto partial = edit;
        partial.linked_exports.clear();
        if (!rejects(partial)) return false;
        Model base, next;
        auto updated = fresh;
        updated.summary.saved_hash_hex = pkg.summary.saved_hash_hex;
        const auto digest = package_blake3(bytes);
        constexpr std::string_view path = "/ue/fields";
        auto project = [&](const PackageData& package, Model& model) {
            return detail::project_edit(package, path, digest, PackageEditView::Fields, &replay->codecs, model, error);
        };
        std::vector<u8> output;
        if (!project(pkg, base) || !project(updated, next) ||
            !rewrite_ue_edit_model(bytes, path, next, output, error, &replay->codecs, opts) || !std::ranges::equal(result, output)) return false;
        for (size_t i = 0; i <= edit.linked_exports.size(); ++i) {
            const auto& change = i ? edit.linked_exports[i - 1] : edit;
            if (i) {
                partial = edit;
                partial.linked_exports.erase(partial.linked_exports.begin() + i - 1);
                if (!rejects(partial) || !rejects(change)) return false;
            }
            auto incomplete = next;
            const size_t root = pkg.imports.size() + change.export_index + 1;
            incomplete.root_entries.at(root) = incomplete.clone_entry_from(base, base.root_entries.at(root));
            output = {42};
            error.clear();
            if (rewrite_ue_edit_model(bytes, path, incomplete, output, error, &replay->codecs, opts) || error.empty() || output != std::vector<u8>{42}) return false;
        }
        return true;
    }

    bool table_schema(const TaggedPropertyBlock& after, Bytes a, Bytes b) const {
        if (!replay || !replay->imported || a.size() != b.size()) return false;
        const auto path = asset_object_path(pkg, replay->imported);
        const auto dot = path.find('.');
        if (dot == path.npos) return false;
        std::vector<u8> restored(b.begin(), b.end());
        auto revert = [&](size_t pos) {
            if (pos > a.size() || a.size() - pos < 4) return false;
            std::memcpy(restored.data() + pos, a.data() + pos, 4);
            return true;
        };
        bool reference = false, names = false;
        for (size_t i = 0; i < block.props.size(); ++i) {
            const auto& old = block.props[i];
            const auto& prop = after.props[i];
            if (old.name != prop.name || old.value_offset != prop.value_offset || old.value_size != prop.value_size) return false;
            if (prop.name == "RowStruct") {
                if (reference || prop.raw_value == old.raw_value || prop.raw_value != encode_object_property_bytes(replay->imported) || !revert(prop.value_offset)) return false;
                reference = true;
            } else if (prop.name == "RowStructPathName") {
                TaggedPropertyBlock pair;
                std::string error;
                if (names || !decode_struct_fields(pkg, prop.raw_value, pair, error) || pair.props.size() != 2) return false;
                for (const auto& name : pair.props) {
                    const auto part = name.name == "PackageName" ? path.substr(0, dot) : path.substr(dot + 1);
                    if (name.vsl_value != field_detail::quote(part) || !revert(prop.value_offset + name.value_offset)) return false;
                }
                names = true;
            }
        }
        return reference && names && std::ranges::equal(a, restored);
    }

    bool prepare(const PackageData& package, const Model& m, ExportRewrite& change, bool structural, std::string& error,
                 const PackageEditReceipt* undo = nullptr) const {
        if (replay && replay->records && p.name == "BoundsBodies") {
            const auto body = std::ranges::find(block.props, "SkeletalBodySetups", &TaggedProperty::name);
            if (body == block.props.end()) { error = "missing linked bodies"; return false; }
            const auto driver = parse_value(undo ? body->vsl_value : "[]");
            return prepare_field_edit(package, index, {body->name, 0, "ArrayProperty", driver, root_value(driver), nullptr,
                                      structural, size_t(body - block.props.begin()), undo}, change, error);
        }
        return prepare_field_edit(package, index, {p.name, p.array_index, p.type_nodes.front().name, m, root_value(m),
                                                  nullptr, structural, ordinal, undo, pruning_root()}, change, error);
    }

    void verify(Evidence& row, const Model& edited, bool structural = false, bool negative = false,
                std::string_view expected_error = {}) const {
        ++row.attempts;
        row.last_attempt = source;
        std::string error;
        ExportRewrite edit{77, {42}};
        auto fail = [&](std::string message) { record(row, "failed", std::move(message)); };
        if (structural) {
            if (prepare(pkg, edited, edit, false, error) || error.empty() || edit.export_index != 77 || edit.bytes != std::vector<u8>{42})
                return fail("default structural guard");
        }
        if (!prepare(pkg, edited, edit, structural, error)) {
            if (error.empty() || edit.export_index != 77 || edit.bytes != std::vector<u8>{42}) return fail("non-atomic rejection");
            if (replay && !replay->fields_only) return fail("field witness rejected: " + error);
            if (!expected_error.empty() && !error.ends_with(expected_error)) return record(row, "rejected", error);
            return record(row, negative ? "guarded" : "rejected", expected_error.empty() ? error : std::string(expected_error));
        }
        if (negative) return fail("invalid edit accepted");
        const auto& exp = pkg.exports[index];
        if (edit.export_index != index || edit.bytes == exp.raw_tail) return fail("unchanged edit");
        const bool recorded = use_receipt || !edit.new_names.empty() || edit.append_null_path ||
            (pkg.summary.ue5_version == 1002 && edit.bytes.size() != exp.raw_tail.size());
        row.names_added = edit.new_names.size();
        row.structural = structural;
        row.receipt = recorded;
        if (replay) {
            row.preparation = replay->soft_receipt ? "soft" : replay->local_receipt ? "local" : replay->curve_receipt ? "atlas" :
                              replay->import_receipt ? "import" : "";
            if (replay->prune) row.effect = "remove-default";
        }
        if (replay && !replay->fields_only && !replay->solo && !replay->records && !replay->imported && !replay->soft_receipt && row.expected_digest.empty() &&
            !recorded && !structural && !p.is_object_reference() && edit.bytes.size() == exp.raw_tail.size() &&
            (bytes.size() > 1'048'576 || (block.props.size() >= 64 && replay->selected.at(source).size() >= 32)))
            return replay->add(row, edited, exp.raw_tail, edit.bytes);
        auto text_model = text::parse_text(text::print_model(edited));
        if (text_model.diags.has_errors() || !text_model.model.structural_equals(edited)) return fail("text model");
        const auto binary = wire::encode(text_model.model);
        const auto decoded = wire::decode(binary, {.max_nodes = ValidateLimits::offline_max_nodes});
        ExportRewrite other;
        if (!decoded.structural_equals(edited) || !prepare(pkg, decoded, other, structural, error) ||
            other.bytes != edit.bytes || other.new_names != edit.new_names || other.append_null_path != edit.append_null_path ||
            other.export_index != index || other.notify_object != edit.notify_object ||
            !std::ranges::equal(edit.linked_exports, other.linked_exports, [](const auto& a, const auto& b) {
                return a.export_index == b.export_index && a.bytes == b.bytes && a.script_end_offset == b.script_end_offset;
            })) return fail("binary field write");
        const bool texture = replay && replay->local_receipt && p.name == "Argument";
        if (edit.linked_exports.size() != (texture ? 4u : 0u)) return fail("unexpected linked exports");
        PackageEditReceipt receipt;
        auto forward = opts, reverse = opts;
        if (recorded) { forward.receipt = &receipt; reverse.undo = &receipt; }
        std::vector<u8> output{42};
        PackageData normalized;
        bool relocated = false;
        if (!rewrite_ue_uasset_exports(bytes, std::span(&edit, 1), output, error, forward)) {
            if (!error.starts_with("cannot relocate absolute or unrecognized") || output != std::vector<u8>{42})
                return fail("package rewrite: " + error);
            forward.relocate_verified_bulk = reverse.relocate_verified_bulk = true;
            if (!rewrite_ue_uasset_exports(bytes, std::span(&edit, 1), output, error, forward, &normalized)) {
                if ((!replay || replay->fields_only) && error.starts_with("cannot relocate absolute or unrecognized") && output == std::vector<u8>{42})
                    return record(row, "blocked", error);
                return fail("verified relocation: " + error);
            }
            relocated = true;
        }
        PackageData fresh;
        if (!read_ue_uasset(output, fresh, error, reverse) || fresh.exports.size() != pkg.exports.size()) return fail("package read");
        row.relocated = relocated || (replay && replay->relocated_import);
        if (replay) {
            row.result_digest = package_blake3(output);
            if (!row.expected_digest.empty() && row.expected_digest != row.result_digest) return fail("different field and body witnesses");
        }
        if (replay && replay->local_receipt) {
            std::vector<u8> invalid{42};
            std::string reason;
            if (replay->local_receipt->restore(output, invalid, reason) || reason.empty() || invalid != std::vector<u8>{42})
                return fail("removed a connected local export");
        }
        if (fresh.soft_object_paths.size() != pkg.soft_object_paths.size() + size_t(edit.append_null_path) ||
            !std::ranges::equal(pkg.soft_object_paths, std::span(fresh.soft_object_paths).first(pkg.soft_object_paths.size())) ||
            (edit.append_null_path && !fresh.soft_object_paths.back().empty())) return fail("soft object path table mismatch");
        if (fresh.names.size() != pkg.names.size() + edit.new_names.size() ||
            !std::ranges::equal(pkg.names, std::span(fresh.names).first(pkg.names.size())) ||
            !std::ranges::equal(edit.new_names, std::span(fresh.names).subspan(pkg.names.size()))) return fail("name table mismatch");
        if (replay && !replay->fields_only) {
            auto options = opts;
            options.relocate_verified_bulk = relocated;
            const auto status = replay->check(source, options, pkg, bytes, fresh, output, error, recorded);
            return record(row, status, error);
        }
        const auto& comparison = relocated ? normalized : fresh;
        if (comparison.exports.size() != pkg.exports.size()) return fail("normalized export count");
        for (size_t i = 0; i < pkg.exports.size(); ++i) {
            const auto alt = std::ranges::find(edit.linked_exports, i, &ExportRewrite::export_index);
            const auto& expected = i == index ? edit.bytes : alt != edit.linked_exports.end() ? alt->bytes : pkg.exports[i].raw_tail;
            if (comparison.exports[i].raw_tail != expected) return fail("unrelated export");
        }
        const auto& next = fresh.exports[index];
        TaggedPropertyBlock after;
        Bytes tail;
        const bool sprite = p.name == "BodySetup" && asset_object_path(pkg, exp.class_index) == "/Script/Paper2D.PaperSprite";
        if (!read_export_properties(fresh, next, next.raw_tail, after, tail, error) ||
            after.props.size() + pruning_root() != block.props.size() + sprite)
            return fail("updated property block");
        const size_t start = next.raw_tail.size() - tail.size() - after.bytes_consumed;
        const Bytes a(exp.raw_tail), b(comparison.exports[index].raw_tail);
        size_t end = p.tag_offset;
        if (!pruning_root()) {
            const auto& q = after.props[ordinal];
            if (p.name != q.name || p.type_display != q.type_display || p.array_index != q.array_index || q.opaque_value ||
                (edit.physics_body_count != 0 && (p.tag_offset != q.tag_offset || p.value_offset != q.value_offset)) ||
                p.prop_guid != q.prop_guid || (p.bool_val == q.bool_val && p.raw_value == q.raw_value)) return fail("property identity or payload");
            auto actual = parse_value(q.vsl_value);
            if (actual.structural_equals(original) || !actual.structural_equals(edited)) return fail("wrong reread value");
            end = q.total_end_offset;
        } else if (std::ranges::any_of(after.props, [&](const auto& item) { return p.name == item.name; })) {
            return fail("empty reference tag not removed");
        }
        if (edit.physics_body_count == 0) {
            std::vector<u8> expected(a.begin(), a.end());
            size_t removed = 0;
            for (size_t j = block.props.size(); j-- > 0;) {
                const auto& before = block.props[j];
                if (before.name != "SkeletalBodySetups" && before.name != "BoundsBodies" && before.name != "EditorBodyFlags") continue;
                if (before.value_size != 8 || after.props[j].name != before.name || after.props[j].vsl_value != "[]" ||
                    after.props[j].raw_value != std::vector<u8>(4)) return fail("body reference, flag or bounds not removed");
                const i32 size = 4;
                std::memcpy(expected.data() + before.size_field_offset, &size, 4);
                std::memset(expected.data() + before.value_offset, 0, 4);
                expected.erase(expected.begin() + before.value_offset + 4, expected.begin() + before.value_offset + 8);
                ++removed;
            }
            if (removed != 3 || next.script_end_offset + 12 != exp.script_end_offset || !std::ranges::equal(expected, b))
                return fail("unexpected body removal span");
        } else if (sprite) {
            const auto& domain = after.props.back();
            if (domain.name != "SpriteCollisionDomain" || domain.type_display != "ByteProperty(ESpriteCollisionMode)" ||
                domain.vsl_value != "\"ESpriteCollisionMode::None\"" || domain.tag_offset != block.terminator_offset ||
                domain.total_end_offset != after.terminator_offset || domain.total_end_offset > b.size() || start || p.value_size != 4)
                return fail("sprite collision domain");
            std::vector<u8> expected(b.begin(), b.begin() + domain.tag_offset);
            expected.insert(expected.end(), b.begin() + domain.total_end_offset, b.end());
            if (expected.size() != a.size() || after.props[ordinal].raw_value != std::vector<u8>(4)) return fail("sprite body");
            std::memcpy(expected.data() + p.value_offset, p.raw_value.data(), 4);
            if (!std::ranges::equal(expected, a)) return fail("unrelated sprite data changed");
        } else if (p.name == "AreaClass" && asset_object_path(pkg, exp.class_index) == "/Script/NavigationSystem.NavCollision") {
            const auto& q = after.props[ordinal];
            if (start || a.size() != b.size() || tail.size() < 32 || p.raw_value.size() != 4 || q.raw_value.size() != 4 ||
                !std::ranges::equal(a.last(4), p.raw_value) || !std::ranges::equal(b.last(4), q.raw_value))
                return fail("inconsistent navigation area tag and native payload");
            std::vector<u8> expected(a.begin(), a.end());
            std::memcpy(expected.data() + p.value_offset, q.raw_value.data(), 4);
            std::memcpy(expected.data() + expected.size() - 4, q.raw_value.data(), 4);
            if (!std::ranges::equal(expected, b)) return fail("unrelated navigation data changed");
        } else if (p.name == "BodySetup" && asset_object_path(pkg, exp.class_index) == "/Script/Engine.SplineMeshComponent") {
            auto guid = std::ranges::find(block.props, "CachedMeshBodySetupGuid", &TaggedProperty::name);
            if (guid == block.props.end() || guid->raw_value.size() != 16 || p.value_size != 4) return fail("missing body guid");
            std::vector<u8> expected(a.begin(), a.end());
            std::memset(expected.data() + guid->value_offset, 0, 16);
            std::memset(expected.data() + p.value_offset, 0, 4);
            if (!std::ranges::equal(expected, b)) return fail("stale body setup cache or unrelated edit");
        } else if (texture) {
            if (!texture_group(edit, fresh, output)) return fail("incomplete texture transaction or field projection");
            if (block.props.size() != 6 || !std::ranges::equal(a.first(p.tag_offset), b.first(p.tag_offset)) ||
                after.props[2].vsl_value != "\"Input\"" || after.props[5].vsl_value != "\"None\"" ||
                after.props[3].raw_value != block.props[3].raw_value || after.props[4].raw_value != block.props[4].raw_value ||
                !std::ranges::equal(a.subspan(block.props[5].total_end_offset), b.subspan(after.props[5].total_end_offset)))
                return fail("texture input identity, edges or native tail");
            const auto node = std::ranges::find(edit.linked_exports, size_t(exp.outer_index - 1), &ExportRewrite::export_index);
            TaggedPropertyBlock updated;
            Bytes remaining;
            if (node == edit.linked_exports.end() || !read_export_properties(fresh, fresh.exports[node->export_index], node->bytes, updated, remaining, error) ||
                updated.props.empty() || updated.props[0].name != "Expression" || updated.props[0].raw_value != encode_object_property_bytes(replay->imported))
                return fail("wrong threshold expression binding");
        } else if (edit.row_structure) {
            if (!table_schema(after, a, b)) return fail("row struct, path or adjacent data mismatch");
        } else if (p.name == "bHasStaticPermutationResource") {
            const auto longer = p.bool_val ? a : b, shorter = p.bool_val ? b : a;
            const auto pos = start + p.value_offset;
            if (longer.size() != shorter.size() + 4 || pos >= shorter.size() || longer[pos] != 16 || shorter[pos] ||
                exp.script_end_offset != next.script_end_offset || exp.script_start_offset != next.script_start_offset ||
                !std::ranges::equal(longer.first(pos), shorter.first(pos)) ||
                !std::ranges::equal(longer.first(shorter.size()).subspan(pos + 1), shorter.subspan(pos + 1)) ||
                std::ranges::any_of(longer.last(4), [](u8 v) { return v != 0; })) return fail("material resource layout");
        } else if (start + p.total_end_offset > a.size() || start + end > b.size() ||
            !std::ranges::equal(a.first(start + p.tag_offset), b.first(start + p.tag_offset)) ||
            !std::ranges::equal(a.subspan(start + p.total_end_offset), b.subspan(start + end)))
            return fail("adjacent tag or native tail");
        ExportRewrite undo;
        if (!prepare(fresh, original, undo, structural, error, reverse.undo) || undo.export_index != index) return fail("reverse preparation: " + error);
        if (!relocated && undo.bytes != exp.raw_tail) return fail("reverse export bytes");
        std::vector<u8> restored;
        if (!rewrite_ue_uasset_exports(output, std::span(&undo, 1), restored, error, reverse) || !std::ranges::equal(bytes, restored))
            return fail("reverse package bytes: " + error);
        if (replay && !replay->restore_import(restored, error)) return fail("reference inverse: " + error);
        const bool linked = replay && replay->records;
        record(row, "verified", replay && replay->prune && current == event_fields().pin ? "removed default event pin tag with receipt" :
               replay && replay->prune ? "removed empty reference tag with receipt" :
               sprite ? "disabled sprite collision and detached body with receipt" :
               edit.physics_body_count == 0 ? "removed body slot, bounds and flags with receipt" :
               linked && structural && null_slots() ? "cleared null slots with receipt" :
               linked && structural && (p.name == "BlueprintCreatedComponents" || p.name == "InstanceComponents") ?
               "component slot permutation" : linked && structural && (p.name == "Components" || p.name == "RetargetOps") &&
               p.type_display == "ArrayProperty(StructProperty(InstancedStruct(/Script/CoreUObject)))" ?
               "instance record permutation" : replay && replay->local_receipt ? "record with prepared local export" :
               replay && replay->soft_receipt ? "field with prepared soft path" :
               replay && replay->imported ? (linked ? "record with prepared import" : "field with prepared import") :
               edit.append_null_path ? "null soft path with receipt" :
               !edit.new_names.empty() ? (linked ? "record and name table edit with receipt" : "name table edit with receipt") :
               recorded ? (linked ? "record edit with receipt" : "edit with receipt") : linked ? "record edit" :
               structural ? "explicit container edit" : "field edit");
    }

    static i32 object_id(const Model& m, const ValueRec& value) {
        if (value.kind != ValueKind::String) return 0;
        const auto s = m.str(u32(value.payload));
        const auto colon = s.find(':');
        i32 result = 0;
        if (colon != s.npos) std::from_chars(s.data() + colon + 1, s.data() + s.size(), result);
        return result;
    }

    static u32 sibling(const Model& model, u32 parent, std::string_view name) {
        if (!parent || model.values[parent].kind != ValueKind::Container) return 0;
        for (const auto entry : model.container_entries(u32(model.values[parent].payload)))
            if (model.ref_simple_name(model.entries[entry].head) == name) return model.value_of_entry(entry);
        return 0;
    }

    u32 sibling(u32 parent, std::string_view name) const { return sibling(original, parent, name); }

    bool event_record() const {
        return (p.name == "EventChannel" && p.type_display.starts_with("StructProperty(MovieSceneEventChannel")) ||
               (p.name == "Event" && p.type_display.starts_with("StructProperty(MovieSceneEvent("));
    }

    struct EventFields {
        u32 fn = 0, endpoint = 0, pin = 0, path = 0, owner = 0;
    };

    EventFields event_fields() const {
        if (!event_record()) return {};
        auto event = root_value(original);
        if (p.name == "EventChannel") {
            const auto keys = sibling(event, "KeyValues");
            if (!keys || original.values[keys].kind != ValueKind::Container) return {};
            const auto items = original.container_entries(u32(original.values[keys].payload));
            if (items.size() != 1) return {};
            event = original.value_of_entry(items.front());
        }
        const auto ptr = sibling(event, "Ptrs"), field = sibling(ptr, "BoundObjectProperty");
        return {sibling(ptr, "Function"), sibling(event, "WeakEndpoint"), sibling(event, "BoundObjectPinName"),
                sibling(field, "Path"), sibling(field, "Owner")};
    }

    bool linked_guards(const Model& edited, u32 parent, std::string_view member) const {
        auto rejects = [&](const PackageData& package, const Model& candidate) {
            ExportRewrite edit{77, {42}};
            std::string error;
            return !prepare(package, candidate, edit, true, error) && !error.empty() && edit.export_index == 77 && edit.bytes == std::vector<u8>{42};
        };
        auto altered = [&](u32 id, const std::string& text) {
            if (!id) return false;
            auto copy = edited;
            auto value = parse_value(text);
            auto next = copy.clone_value_from(value, root_value(value));
            copy.values[id] = copy.values[next];
            return rejects(pkg, copy);
        };
        if (event_record()) {
            const auto event = event_fields();
            auto omitted = [&](u32 id) {
                if (!id) return false;
                auto copy = edited;
                copy.values[id] = original.values[id];
                return rejects(pkg, copy);
            };
            if (!omitted(event.fn)) return false;
            if (member == "Owner") return omitted(event.owner) && altered(event.endpoint, "null") && altered(event.pin, "\"None\"");
            if (!omitted(event.endpoint)) return false;
            if (!event.owner || !object_id(original, original.values[event.owner])) return true;
            return omitted(event.pin) && omitted(event.path) && omitted(event.owner);
        }
        if (remap_format) {
            const auto pattern = sibling(sibling(parent, "Format"), "Invariant");
            auto unchanged = edited;
            unchanged.values[pattern] = original.values[pattern];
            return rejects(pkg, unchanged) && altered(pattern, "\"{Missing}\"");
        }
        if (permutation == "notify-swap") {
            const auto id = object_id(edited, edited.values[current]);
            if (id <= 0 || size_t(id) > pkg.exports.size()) return false;
            auto foreign = pkg;
            foreign.exports[id - 1].outer_index = 0;
            auto partial = edited;
            partial.values[current] = original.values[current];
            return rejects(pkg, partial) && rejects(foreign, edited) && altered(sibling(parent, "Duration"), "0.001") &&
                   altered(current, "null");
        }
        if (p.name == "Notifies" && replay->local_receipt) {
            if (!altered(sibling(parent, "Duration"), "0.001")) return false;
            if (member == "NotifyStateClass" && !altered(sibling(sibling(parent, "EndLink"), "LinkValue"), "0.0")) return false;
            return altered(sibling(parent, member == "Notify" ? "NotifyStateClass" : "Notify"), field_detail::object_ref(pkg, replay->imported));
        }
        if (p.name == "Mappings" && member == "PlayerMappableKeySettings") {
            auto copy = edited;
            const auto mode = sibling(parent, "SettingBehavior");
            if (!mode) return false;
            copy.values[mode] = original.values[mode];
            return rejects(pkg, copy);
        }
        if (p.name == "AvailableViewModels" && (member == "Resolver" || member == "CreationType")) {
            const auto old = sibling(parent, "Resolver");
            return old && altered(old, field_detail::object_ref(pkg, object_id(original, original.values[old]))) &&
                   altered(sibling(parent, "CreationType"), "\"EMVVMBlueprintViewModelContextCreationType::Resolver\"") &&
                   altered(sibling(parent, "bCreateGetterFunction"), "false") &&
                   altered(sibling(parent, "bOptional"), "false") && altered(sibling(parent, "bCreateSetterFunction"), "false");
        }
        if (p.type_display.starts_with("StructProperty(HitResult")) {
            const auto root = root_value(original), handle = sibling(root, "HitObjectHandle");
            const auto actor = sibling(edited, handle, "ReferenceObject");
            const auto component = sibling(root, "Component");
            const auto part = component ? object_id(edited, edited.values[component]) : 0;
            if (part <= 0 || size_t(part) > pkg.exports.size()) return false;
            auto broken = pkg;
            broken.exports[part - 1].outer_index = 0;
            return rejects(broken, edited) && actor && altered(actor, "null") && altered(component, "null") &&
                   altered(actor, field_detail::object_ref(pkg, object_id(edited, edited.values[component]))) &&
                   altered(sibling(root, "bBlockingHit"), "true");
        }
        if (p.name == "Subjects" && replay->local_receipt)
            return altered(sibling(parent, "Role"), "null") && altered(sibling(sibling(sibling(parent, "Key"), "SubjectName"), "Name"), "\"None\"");
        if (p.name == "Bindings" && replay->local_receipt) {
            const auto entries = original.container_entries(u32(original.values[root_value(original)].payload));
            if (entries.size() != 1) return false;
            const auto binding = original.value_of_entry(entries.front());
            const bool forward = member == "SourceToDestinationConversion";
            const auto input = sibling(binding, forward ? "SourcePath" : "DestinationPath");
            const auto other = sibling(parent, forward ? "DestinationToSourceConversion" : "SourceToDestinationConversion");
            if (!input || !other) return false;
            auto direct = original;
            const auto selected = direct.clone_value_from(edited, current);
            direct.values[current] = direct.values[selected];
            return rejects(pkg, direct) && altered(other, field_detail::object_ref(pkg, replay->imported)) &&
                   altered(sibling(input, "bDeprecatedSource"), "true") && altered(sibling(binding, "BindingType"), "\"EMVVMBindingMode::TwoWay\"");
        }
        if (p.name == "EmitterHandles") {
            const auto entries = original.container_entries(u32(original.values[root_value(original)].payload));
            if (entries.size() != 1) return false;
            const auto handle = original.value_of_entry(entries.front());
            const auto instance = sibling(handle, "VersionedInstance"), light = sibling(handle, "StatelessEmitter");
            const auto active = replay->local_receipt ? light : sibling(instance, "Emitter");
            return altered(active, "null") && altered(sibling(instance, "Version"), "\"FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF\"");
        }
        if (p.name == "Argument" && member == "CPPTypeName" && replay->local_receipt) {
            auto broken = pkg;
            if (block.props.size() != 6 || block.props[3].name != "Edges") return false;
            broken.exports[index].raw_tail[block.props[3].total_end_offset - 12] ^= 1;
            return rejects(broken, edited) && altered(sibling(parent, "Name"), "\"Input1\"") && altered(current, "\"FTG_Variant\"");
        }
        if (p.name == "ExposedParameters" && member == "Offset" && use_receipt) {
            auto single = original;
            single.values.at(current).payload = 1;
            return rejects(pkg, single) && altered(current, "0") && altered(current, "2") &&
                   altered(sibling(parent, "Name"), "\"User.Invalid\"") && altered(sibling(root_value(original), "UObjects"), "[null]");
        }
        if (!replay->curve) return true;
        const auto params = sibling(root_value(original), "Parameters");
        auto unverified = pkg;
        unverified.curve_atlas_row.reset();
        return rejects(unverified, edited) && altered(sibling(params, "ScalarCurveValues"), "[null]") &&
            altered(sibling(params, "ScalarCurveAtlasValues"), "[null]") && altered(sibling(params, "ScalarValues"), "[-1.0]");
    }

    std::string_view target_effect(const Model& edited, u32 before, u32 after) const {
        const auto& old = original.values.at(before);
        if (before == current) {
            if (!after) return "removed";
            const auto& next = edited.values.at(after);
            if (old.kind == next.kind) {
                if (old.kind == ValueKind::String) {
                    if (original.str(u32(old.payload)) == edited.str(u32(next.payload))) return {};
                } else if (old.kind == ValueKind::Ref) {
                    if (original.format_ref(u32(old.payload)) == edited.format_ref(u32(next.payload))) return {};
                } else if (old.payload == next.payload) return {};
            }
            if (!permutation.empty()) return permutation;
            const auto is_null = [](const Model& m, const ValueRec& value) {
                return value.kind == ValueKind::Null || (value.kind == ValueKind::Ref && m.format_ref(u32(value.payload)) == "null");
            };
            if (is_null(edited, next)) return "clear";
            if (is_null(original, old)) return "fill";
            if (next.kind == ValueKind::String) {
                const auto text = edited.str(u32(next.payload));
                if (text.empty()) return "empty-string";
                if (text == "None") return "none";
            }
            return "replace";
        }
        if (old.kind != ValueKind::Container) return {};
        const auto entries = original.container_entries(u32(old.payload));
        const auto updated = after && edited.values.at(after).kind == ValueKind::Container
            ? edited.container_entries(u32(edited.values[after].payload)) : std::span<const u32>{};
        for (size_t i = 0; i < entries.size(); ++i) {
            auto dest = i < updated.size() ? edited.value_of_entry(updated[i]) : 0;
            const auto head = original.entries[entries[i]].head;
            if (head && (!dest || edited.entries[updated[i]].head != head)) {
                const auto name = original.format_ref(head);
                dest = sibling(edited, after, name == "Actor" && p.type_display == "StructProperty(HitResult)" ? "ReferenceObject" : name);
            }
            const auto effect = target_effect(edited, original.value_of_entry(entries[i]), dest);
            if (!effect.empty()) return effect;
        }
        return {};
    }

    std::string pin_record(Model& edited, u32 parent, std::string_view member) {
        const auto category = sibling(parent, "Category"), sub = sibling(parent, "Subcategory"), object = sibling(parent, "TypeObject");
        const auto weak = sibling(parent, "Weak"), wrapper = sibling(parent, "ObjectWrapper"), precision = sibling(parent, "SinglePrecision");
        const auto owner = sibling(parent, "MemberParent"), name = sibling(parent, "Member"), guid = sibling(parent, "MemberGuid");
        if (!category || !sub || !object || !weak) return "incomplete pin record";
        const auto old = original.str(u32(original.values[category].payload));
        const auto previous = std::bit_cast<i64>(original.values[object].payload);
        if (old == "delegate" || old == "mcdelegate" || (owner && original.values[owner].payload)) return "pin already bound";
        if (member == "SinglePrecision" && !precision) return "pin version has no precision flag";
        if (member == "ObjectWrapper" && !wrapper) return "pin version has no wrapper flag";
        std::string kind = "bool", subcategory = "None";
        i32 target = 0;
        if (member == "MemberGuid") {
            if (!owner || !name || !guid || !replay || !replay->imported || !pkg.reflection || pkg.summary.ue4_version < 355)
                return "missing a Blueprint delegate class";
            const auto cls = field_detail::reflected_class_path(pkg, replay->imported);
            const auto* type = pkg.reflection->find_type(cls);
            if (!type || type->path != cls) return "missing generated delegate class declaration";
            const auto fn = std::ranges::find_if(type->functions, [&](const auto& f) {
                return f.parameters.empty() && field_detail::blueprint_delegate(pkg, replay->imported, f.name, f.member_guid, true);
            });
            if (fn == type->functions.end()) return "no verified Blueprint dispatcher";
            kind = "mcdelegate";
            edited.values[owner].payload = std::bit_cast<u64>(i64(replay->imported));
            edited.values[name].payload = edited.intern_string(fn->name);
            edited.values[guid].payload = edited.intern_string(fn->member_guid);
        } else if (member == "MemberParent" || member == "Member") {
            if (!pkg.reflection || !owner || !name || !guid || pkg.summary.ue4_version < 355) return "missing pin member fields";
            std::string function;
            i32 module = 0;
            const auto types = pkg.reflection->types();
            for (i32 i = 1; !module && size_t(i) <= pkg.imports.size(); ++i) {
                const auto& imp = pkg.imports[i - 1];
                if (imp.class_name != "Package" || !imp.object_name.starts_with("/Script/") || imp.object_name == "/Script/CoreUObject") continue;
                const auto prefix = imp.object_name + '.';
                for (const auto* type : types) {
                    if (type->kind != "Delegate" || !type->path.starts_with(prefix)) continue;
                    const auto symbol = type->path.substr(prefix.size());
                    if (!field_detail::native_delegate(pkg, -i, symbol, false)) continue;
                    function = symbol;
                    module = -i;
                    break;
                }
            }
            if (!module) return "no verified package delegate signature";
            kind = "delegate";
            edited.values[owner].payload = std::bit_cast<u64>(i64(module));
            edited.values[name].payload = edited.intern_string(function);
        } else if (member == "SinglePrecision" || (member == "Subcategory" && old != "real")) {
            kind = "real";
            subcategory = "float";
        } else if (member == "Weak" || member == "ObjectWrapper" || (member == "TypeObject" && !previous)) {
            kind = "object";
            for (i32 i = 1; size_t(i) <= pkg.imports.size(); ++i) {
                if (field_detail::reflected_object_kind(pkg, -i) != 1) continue;
                const auto path = asset_object_path(pkg, -i);
                if (!pkg.reflection || !pkg.reflection->is_a(path, "/Script/CoreUObject.Object") ||
                    (!path.starts_with("/Script/Engine.") && path != "/Script/ControlRig.ControlRig" &&
                     path != "/Script/Niagara.NiagaraScript") || path.ends_with("EditorOnlyData")) continue;
                target = -i;
                if (path == "/Script/Engine.Actor" || path == "/Script/Engine.Blueprint" || path == "/Script/Engine.Texture") break;
            }
            if (!target) return "missing reflected pin class";
        } else if (member == "Category" && old == "bool") kind = "int";
        else if (member != "Subcategory" && member != "Category" && member != "TypeObject") return "no pin converter";
        edited.values[category].payload = edited.intern_string(kind);
        edited.values[sub].payload = edited.intern_string(subcategory);
        edited.values[object].payload = std::bit_cast<u64>(i64(target));
        auto flag = [&](u32 id, bool on) {
            if (!id) return;
            const auto literal = parse_value(on ? "true" : "false");
            const auto replacement = edited.clone_value_from(literal, root_value(literal));
            edited.values[id] = edited.values[replacement];
        };
        flag(weak, member == "Weak");
        flag(wrapper, member == "ObjectWrapper");
        flag(precision, member == "SinglePrecision");
        use_receipt = old == "Type" || old == "wildcard" || old == "float" || old == "double" || old == "exec";
        return {};
    }

    i32 niagara_import(std::string_view name, int kind = 2) const {
        for (i32 n = 1; size_t(n) <= pkg.imports.size(); ++n) {
            if (pkg.imports[n - 1].object_name == name && field_detail::reflected_object_kind(pkg, -n) == kind &&
                asset_object_path(pkg, -n) == "/Script/Niagara." + std::string(name)) return -n;
        }
        return 0;
    }

    i32 niagara_enum(i32 ordinal) const {
        for (i32 n = 1; size_t(n) <= pkg.imports.size(); ++n) {
            if (field_detail::reflected_object_kind(pkg, -n) != 3) continue;
            const auto* type = pkg.reflection->find_type(asset_object_path(pkg, -n));
            if (type && type->kind == "Enum" && std::ranges::any_of(type->values, [&](const auto& item) {
                return item.selectable() && item.value == std::to_string(ordinal);
            })) return -n;
        }
        return 0;
    }

    bool null_slots() const {
        if (p.type_display != "ArrayProperty(ObjectProperty)" && !p.type_display.ends_with(", ObjectProperty)")) return false;
        const auto root = root_value(original);
        if (original.values[root].kind != ValueKind::Container) return false;
        const bool map = p.type_display.starts_with("MapProperty(");
        const auto list = original.container_entries(u32(original.values[root].payload));
        return !list.empty() && std::ranges::all_of(list, [&](auto entry) {
            auto id = original.value_of_entry(entry);
            if (map) id = sibling(id, "val");
            if (!id) return false;
            const auto& v = original.values[id];
            return v.kind == ValueKind::Null || (v.kind == ValueKind::Ref && original.format_ref(u32(v.payload)) == "null");
        });
    }

    std::string replace_record(Model& edited, u32 parent, u32 outer, std::string_view member) {
        const auto assign = [&](u32 id, const std::string& text) {
            const auto value = parse_value(text);
            const auto copy = edited.clone_value_from(value, root_value(value));
            edited.values.at(id) = edited.values[copy];
        };
        if (!parent && p.name == "bHasStaticPermutationResource" && p.type_display == "BoolProperty") {
            assign(current, p.bool_val ? "false" : "true");
            return {};
        }
        if (event_record()) {
            const auto event = event_fields();
            const auto fn = event.fn ? object_id(original, original.values[event.fn]) : 0;
            if (fn <= 0 || size_t(fn) > pkg.exports.size() || !event.endpoint || object_id(original, original.values[event.endpoint]) <= 0)
                return "no complete event binding";
            use_receipt = true;
            if (member == "Owner") {
                if (!event.owner || object_id(original, original.values[event.owner]) != fn) return "event argument owner mismatch";
                const auto& entry = pkg.exports[fn - 1];
                for (size_t i = 0; i < pkg.exports.size(); ++i) {
                    const auto& other = pkg.exports[i];
                    if (&entry == &other || entry.outer_index != other.outer_index || entry.class_index != other.class_index ||
                        !other.object_name.starts_with("SequenceEvent__ENTRYPOINT")) continue;
                    const auto target = field_detail::object_ref(pkg, i32(i + 1));
                    assign(event.fn, target);
                    assign(event.owner, target);
                    return {};
                }
                return "no other event entry point";
            }
            assign(event.fn, "null");
            assign(event.endpoint, "null");
            if (event.owner && object_id(original, original.values[event.owner])) {
                if (!event.path || !event.pin) return "incomplete event argument";
                assign(event.path, "[]");
                assign(event.owner, "null");
                assign(event.pin, "\"None\"");
            }
            return {};
        }
        if (p.type_display.starts_with("StructProperty(HitResult") && (member == "Component" || member == "Actor" || member == "ReferenceObject")) {
            const auto root = root_value(original), handle = sibling(root, "HitObjectHandle");
            const auto actor = sibling(handle, p.is_legacy_tag ? "Actor" : "ReferenceObject"), component = sibling(root, "Component");
            if (!actor || !component || object_id(original, original.values[component]) || object_id(original, original.values[actor]))
                return "no empty hit pair";
            auto part = replay->imported;
            if (!part) for (size_t i = 0; i < pkg.exports.size(); ++i) {
                const auto& child = pkg.exports[i];
                if (child.outer_index == i32(index + 1) && child.object_flags == 0x40029 &&
                    ((p.name.ends_with("Left") && child.object_name.starts_with("Left")) ||
                     (p.name.ends_with("Right") && child.object_name.starts_with("Right")))) { part = i32(i + 1); break; }
                if (child.outer_index != pkg.exports[index].class_index || child.object_flags != 41 || !pkg.reflection) continue;
                const auto cls = field_detail::reflected_class_path(pkg, child.class_index);
                if (pkg.reflection->is_a(cls, "/Script/Engine.PrimitiveComponent")) part = i32(i + 1);
            }
            if (part <= 0) return "no local actor component template";
            const auto owner = field_detail::object_ref(pkg, i32(index + 1));
            if (p.is_legacy_tag) assign(handle, "{ ReferenceObject = " + owner + " }");
            else assign(actor, owner);
            assign(component, field_detail::object_ref(pkg, part));
            use_receipt = true;
            return {};
        }
        if (p.name == "AvailableViewModels" && (member == "Resolver" || member == "CreationType")) {
            const auto mode = sibling(parent, "CreationType"), resolver = sibling(parent, "Resolver");
            const auto setter = sibling(parent, "bCreateSetterFunction"), optional = sibling(parent, "bOptional");
            if (!mode || !resolver || !setter || !optional || object_id(original, original.values[resolver]) <= 0)
                return "no view model resolver";
            assign(mode, "\"EMVVMBlueprintViewModelContextCreationType::Manual\"");
            assign(resolver, "null");
            assign(setter, "true");
            assign(optional, "true");
            use_receipt = true;
            return {};
        }
        if (p.name == "Argument" && member == "CPPTypeName" && replay->local_receipt && sibling(parent, "Name")) {
            assign(sibling(parent, "Name"), "\"Input\"");
            assign(current, "\"FTG_Texture\"");
            use_receipt = true;
            return {};
        }
        if (p.name == "Argument" && member == "Flags" && sibling(outer, "ArgumentType") == parent &&
            original.values[current].kind == ValueKind::Int && original.values[current].payload == 4) {
            assign(current, "36");
            return {};
        }
        if (p.name == "AreaClass" && !parent && p.type_display == "ObjectProperty" &&
            asset_object_path(pkg, pkg.exports[index].class_index) == "/Script/NavigationSystem.NavCollision") {
            assign(current, field_detail::object_ref(pkg, replay->imported));
            return {};
        }
        if (p.name == "BodySetup" && !parent && p.type_display == "ObjectProperty") {
            assign(current, replay->local_receipt ? field_detail::object_ref(pkg, replay->imported) : "null");
            use_receipt = true;
            return {};
        }
        if (!parent && replay->local_receipt && (p.name == "Results" || p.name == "NamingTokensContext") &&
            p.type_display == "ObjectProperty" && !object_id(original, original.values[current])) {
            assign(current, field_detail::object_ref(pkg, replay->imported));
            use_receipt = true;
            return {};
        }
        if (p.name == "Subjects" && member == "Settings" && replay->local_receipt && !object_id(original, original.values[current])) {
            assign(current, field_detail::object_ref(pkg, replay->imported));
            use_receipt = true;
            return {};
        }
        if (p.name == "Bindings" && replay->local_receipt && sibling(outer, "Conversion") == parent &&
            (member == "DestinationToSourceConversion" || member == "SourceToDestinationConversion")) {
            const bool forward = member == "SourceToDestinationConversion";
            const auto path = sibling(outer, forward ? "SourcePath" : "DestinationPath");
            const auto entries = sibling(path, "Paths"), context = sibling(path, "ContextId"), source_kind = sibling(path, "Source");
            const auto deprecated = sibling(path, "bDeprecatedSource"), mode = sibling(outer, "BindingType");
            if (!path || !entries || !context || !source_kind || !deprecated || !mode) return "incomplete MVVM path";
            assign(current, field_detail::object_ref(pkg, replay->imported));
            assign(entries, "[]");
            assign(context, "\"00000000000000000000000000000000\"");
            assign(source_kind, "\"EMVVMBlueprintFieldPathSource::None\"");
            assign(deprecated, "false");
            if (!forward) assign(mode, "\"EMVVMBindingMode::OneWayToSource\"");
            use_receipt = true;
            return {};
        }
        if (p.name == "EmitterHandles") {
            const auto handle = member == "Emitter" || member == "Version" ? outer : parent;
            const auto mode = sibling(handle, "EmitterMode"), light = sibling(handle, "StatelessEmitter");
            const auto instance = sibling(handle, "VersionedInstance"), emitter = sibling(instance, "Emitter"), version = sibling(instance, "Version");
            if (!mode || !light || !emitter || !version || !object_id(original, original.values[emitter])) return "missing standard emitter";
            if (replay->local_receipt) {
                if (object_id(original, original.values[light])) return "stateless emitter already present";
                assign(mode, "\"ENiagaraEmitterMode::Stateless\"");
                assign(light, field_detail::object_ref(pkg, replay->imported));
                if (member == "Emitter") {
                    assign(emitter, "null");
                    assign(version, "\"00000000000000000000000000000000\"");
                }
            } else if (member == "StatelessEmitter" && object_id(original, original.values[light])) {
                assign(mode, "\"ENiagaraEmitterMode::Standard\"");
                assign(light, "null");
            } else return "no inactive emitter to detach";
            use_receipt = true;
            return {};
        }
        if (p.name == "Mappings" && member == "PlayerMappableKeySettings") {
            const auto mode = sibling(parent, "SettingBehavior"), action = sibling(parent, "Action");
            if (!mode || !action || !object_id(original, original.values[action]) ||
                (replay->imported && !replay->local_receipt)) return "missing mapped input action";
            assign(mode, replay->imported ? "\"EPlayerMappableKeySettingBehaviors::OverrideSettings\"" :
                                          "\"EPlayerMappableKeySettingBehaviors::InheritSettingsFromAction\"");
            assign(current, field_detail::object_ref(pkg, replay->imported));
            use_receipt = true;
            return {};
        }
        if (p.name == "Notifies" && !replay->local_receipt && (member == "Notify" || member == "NotifyStateClass")) {
            const auto child = object_id(original, original.values[current]);
            if (child <= 0 || size_t(child) > pkg.exports.size()) return "no existing animation notify";
            for (const auto entry : original.container_entries(u32(original.values[root_value(original)].payload))) {
                const auto slot = sibling(original.value_of_entry(entry), member);
                if (!slot || slot == current) continue;
                const auto other = object_id(original, original.values[slot]);
                if (other <= 0 || size_t(other) > pkg.exports.size() || other == child ||
                    pkg.exports[child - 1].class_index != pkg.exports[other - 1].class_index) continue;
                std::swap(edited.values[current], edited.values[slot]);
                permutation = "notify-swap";
                return {};
            }
            return "no second notification of the same class";
        }
        if (p.name == "Notifies" && replay->local_receipt && (member == "Notify" || member == "NotifyStateClass")) {
            const auto end = sibling(parent, "EndLink"), offset = sibling(parent, "EndTriggerTimeOffset");
            const auto duration = sibling(parent, "Duration"), time = sibling(parent, "LinkValue");
            const auto stop = sibling(end, "LinkValue");
            if (!end || !offset || !duration || !time || !stop || original.values[time].kind != ValueKind::Float ||
                object_id(original, original.values[current])) return "invalid source animation notify";
            assign(current, field_detail::object_ref(pkg, replay->imported));
            assign(offset, "0.0");
            if (member == "NotifyStateClass") {
                const auto begin = float(std::bit_cast<double>(original.values[time].payload));
                char buffer[64];
                const auto result = std::to_chars(buffer, buffer + sizeof(buffer), begin + 0.125f);
                if (result.ec != std::errc{}) return "invalid notify end time";
                assign(duration, "0.125");
                assign(stop, std::string(buffer, result.ptr));
                for (auto name : {"LinkedMontage", "SlotIndex", "SegmentIndex", "LinkMethod", "CachedLinkMethod",
                                  "SegmentBeginTime", "SegmentLength", "LinkedSequence"}) {
                    const auto from = sibling(parent, name), to = sibling(end, name);
                    if (!from || !to) return "missing animation link member";
                    edited.values[to] = original.values[from];
                }
            }
            use_receipt = true;
            return {};
        }
        if (member == "Expression" && replay->local_receipt && parent == root_value(original)) {
            const auto use = sibling(parent, "UseConstant"), output = sibling(parent, "OutputIndex");
            if (!use || !output || original.values[output].payload || object_id(original, original.values[current]) ||
                !field_detail::material_output(pkg, pkg.exports[index], replay->imported, 0)) return "invalid new material expression";
            const auto cls = asset_object_path(pkg, pkg.exports[replay->imported - 1].class_index);
            const auto mask = pkg.reflection->material_pins(cls)->outputs.front().mask;
            size_t channel = 0;
            for (auto key : {"Mask", "MaskR", "MaskG", "MaskB", "MaskA"}) {
                const auto slot = sibling(parent, key);
                if (!slot) return "missing material input mask";
                const bool set = channel ? (mask & (1u << (channel - 1))) != 0 : mask != 0;
                assign(slot, set ? "1" : "0");
                ++channel;
            }
            assign(current, field_detail::object_ref(pkg, replay->imported));
            assign(use, "false");
            return {};
        }
        if (p.name == "CachedExpressionData" && replay->curve && pkg.curve_atlas_row) {
            const auto params = sibling(root_value(original), "Parameters");
            const auto a = sibling(params, "ScalarCurveAtlasValues"), c = sibling(params, "ScalarCurveValues");
            const auto s = sibling(params, "ScalarValues");
            if (!a || !c || !s || (parent != a && parent != c)) return "missing cached scalar row";
            assign(a, "[" + field_detail::object_ref(pkg, replay->imported) + "]");
            assign(c, "[" + field_detail::object_ref(pkg, replay->curve) + "]");
            assign(s, "[" + std::to_string(pkg.curve_atlas_row->index()) + ".0]");
            use_receipt = true;
            return {};
        }
        if (!replay->imported && (member.empty() || member == "val") && null_slots()) {
            assign(root_value(original), "[]");
            use_receipt = true;
            return {};
        }
        if ((p.name == "SkeletalBodySetups" || p.name == "BoundsBodies") && parent == root_value(original)) {
            assign(parent, "[]");
            use_receipt = true;
            return {};
        }
        if (p.name == "RowStruct" || p.name == "RowStructPathName") {
            const auto target = replay ? replay->imported : 0;
            if (target) use_receipt = true;
            if (p.name == "RowStruct") {
                if (!target) return "no alternate table row struct";
                assign(current, field_detail::object_ref(pkg, target));
                return {};
            }
            const auto package = sibling(parent, "PackageName"), asset = sibling(parent, "AssetName");
            const auto path = target ? asset_object_path(pkg, target) : "None.None";
            const auto dot = path.find('.');
            if (dot == path.npos || !package || !asset) return "missing row struct path";
            assign(package, field_detail::quote(path.substr(0, dot)));
            assign(asset, field_detail::quote(path.substr(dot + 1)));
            return {};
        }
        if (member == "Offset" && p.name == "ExposedParameters" && pkg.summary.find_custom_version("Niagara") == 51 &&
            p.type_display == "StructProperty(NiagaraUserRedirectionParameterStore)" && original.values[current].kind == ValueKind::Int &&
            !original.values[current].payload && outer == sibling(root_value(original), "SortedParameterOffsets")) {
            const auto map = sibling(root_value(original), "UserParameterRedirects"), refs = sibling(root_value(original), "UObjects");
            auto second = [&](u32 id) -> u32 {
                if (!id || original.values[id].kind != ValueKind::Container) return 0;
                const auto cid = u32(original.values[id].payload);
                const auto entries = original.container_entries(cid);
                if (entries.size() != 1) return 0;
                const auto extra = edited.clone_entry_from(original, entries.front());
                const auto [start, n] = edited.push_chld({entries.front(), extra});
                edited.containers[cid].entries_off = start;
                edited.containers[cid].entries_cnt = n;
                return extra;
            };
            const auto alias = second(map), slot = second(outer);
            if (!alias || !slot || !refs) return "expected a single user material parameter";
            auto number = [&](u32 entry) {
                const auto n = entry ? detail::asset::member(edited, entry, "Name") : 0;
                const auto id = n ? edited.value_of_entry(n) : 0;
                if (!id || edited.values[id].kind != ValueKind::String) return false;
                assign(id, field_detail::quote(std::string(edited.str(u32(edited.values[id].payload))) + "_0"));
                return true;
            };
            if (!number(slot) || !number(detail::asset::member(edited, alias, "key")) || !number(detail::asset::member(edited, alias, "val")))
                return "missing user parameter names";
            assign(current, "1");
            assign(refs, "[null, null]");
            use_receipt = true;
            return {};
        }
        const bool compiled_slot = p.name == "SystemCompiledData" && ((member == "Enum" && sibling(outer, "Offset")) ||
            (member == "Offset" && sibling(parent, "TypeDef")));
        if (pkg.summary.find_custom_version("Niagara") >= 0 && pkg.summary.find_custom_version("Niagara") < 53 &&
            ((member == "Enum" && p.type_display == "StructProperty(NiagaraUserRedirectionParameterStore)") || compiled_slot)) {
            const bool alias = p.type_display == "StructProperty(NiagaraUserRedirectionParameterStore)";
            const auto root = root_value(original), store = alias ? root : sibling(root, "InstanceParamStore");
            const auto offsets = sibling(store, "SortedParameterOffsets"), refs = sibling(store, "UObjects");
            const auto data = sibling(store, "ParameterData"), map = sibling(store, "UserParameterRedirects");
            const auto integer = niagara_import("NiagaraInt32"), type = niagara_import("ENiagaraExecutionState", 3);
            auto entries = [&](u32 id) {
                return original.container_entries(id && original.values[id].kind == ValueKind::Container ? u32(original.values[id].payload) : 0);
            };
            if (!integer || !type || entries(refs).size() != 1 || entries(offsets).empty() ||
                (alias ? (data || entries(map).size() != 1) : (!data || map))) return "no convertible user object slot";
            const auto slot = original.value_of_entry(entries(offsets).front());
            const auto object = sibling(sibling(slot, "TypeDef"), "Struct"), offset = sibling(slot, "Offset");
            if (!object || !offset || asset_object_path(pkg, object_id(original, original.values[object])) != "/Script/Engine.MaterialInterface")
                return "not an empty material parameter";
            std::vector<u32> variables{slot};
            if (alias) {
                const auto pair = original.value_of_entry(entries(map).front());
                variables.push_back(sibling(pair, "key"));
                variables.push_back(sibling(pair, "val"));
            }
            bool selected = current == offset && data;
            for (auto variable : variables) {
                const auto def = sibling(variable, "TypeDef"), structure = sibling(def, "Struct"), enumeration = sibling(def, "Enum");
                if (!structure || !enumeration) return "incomplete parameter redirect";
                selected |= current == enumeration;
                assign(structure, field_detail::object_ref(pkg, integer));
                assign(enumeration, field_detail::object_ref(pkg, type));
            }
            if (!selected) return "not the selected user object parameter";
            if (alias) {
                const auto extra = text::parse_text("ParameterData = [0, 0, 0, 0]");
                const auto entry = edited.clone_entry_from(extra.model, extra.model.root_entries.at(0));
                const auto& c = edited.containers.at(u32(edited.values[store].payload));
                if (c.entries_cnt != 3 || original.value_of_entry(original.chld[c.entries_off + 2]) != refs) return "unexpected user store order";
                edited.chld[c.entries_off + 2] = entry;
            } else {
                const auto bytes = entries(data);
                std::vector<u32> ids(bytes.begin(), bytes.end());
                assign(offset, std::to_string(ids.size()));
                const auto zero = parse_value("[0, 0, 0, 0]");
                for (auto item : zero.container_entries(u32(zero.values[root_value(zero)].payload)))
                    ids.push_back(edited.clone_entry_from(zero, item));
                auto& c = edited.containers.at(u32(edited.values[data].payload));
                const auto [first, size] = edited.push_chld(ids);
                c.entries_off = first;
                c.entries_cnt = size;
                assign(refs, "[]");
            }
            use_receipt = true;
            return {};
        }
        if (p.type_display == "StructProperty(NiagaraUserRedirectionParameterStore)" &&
            (member == "Struct" || member == "Name") && pkg.summary.find_custom_version("Niagara") < 53) {
            auto single = [&](std::string_view name) -> u32 {
                const auto list = sibling(root_value(original), name);
                if (!list || original.values[list].kind != ValueKind::Container) return 0;
                const auto entries = original.container_entries(u32(original.values[list].payload));
                return entries.size() == 1 ? original.value_of_entry(entries.front()) : 0;
            };
            const auto redirect = single("UserParameterRedirects"), slot = single("SortedParameterOffsets");
            const auto from = sibling(redirect, "key"), to = sibling(redirect, "val");
            if (!from || !to || !slot) return "expected one user parameter and alias";
            for (const auto item : {from, to, slot}) {
                if (member == "Name") {
                    const auto id = sibling(item, "Name");
                    if (!id || original.values[id].kind != ValueKind::String) return "missing user parameter name";
                    assign(id, field_detail::quote(std::string(original.str(u32(original.values[id].payload))) + "Edited"));
                } else {
                    const auto id = sibling(sibling(item, "TypeDef"), "Struct");
                    if (!id || asset_object_path(pkg, object_id(original, original.values[id])) != "/Script/Engine.MaterialInterface" ||
                        !replay->imported || asset_object_path(pkg, replay->imported) != "/Script/Engine.Material")
                        return "missing matching user material parameter";
                    assign(id, field_detail::object_ref(pkg, replay->imported));
                }
            }
            return {};
        }
        if (parent == root_value(original) && (p.name == "BlueprintCreatedComponents" || p.name == "InstanceComponents") &&
            p.type_display == "ArrayProperty(ObjectProperty)" && !object_id(original, original.values[current])) {
            bool found = false;
            const auto list = original.container_entries(u32(original.values[parent].payload));
            for (const auto entry : list) {
                const auto other = original.value_of_entry(entry);
                if (current == other) found = true;
                if (!found || !object_id(original, original.values[other])) continue;
                std::swap(edited.values[current], edited.values[other]);
                permutation = "component-order";
                return {};
            }
            return "no live component slot to move";
        }
        if (sibling(parent, "Category") && sibling(parent, "TypeObject")) return pin_record(edited, parent, member);
        if (p.name == "MetaData" && p.type_display == "MapProperty(ObjectProperty, StructProperty(InstancedStruct(/Script/CoreUObject)))" &&
            replay && replay->imported && asset_object_path(pkg, replay->imported) == "/Script/DataHierarchyEditor.DataHierarchyElementMetaData") {
            const auto pair = member == "key" ? parent : outer;
            const auto key = sibling(pair, "key"), instance = sibling(pair, "val");
            const auto script = sibling(instance, "ScriptStruct"), type = sibling(instance, "Type"), fields = sibling(instance, "Fields");
            if (!key || !script || !type || !fields || (current != key && current != script && current != type))
                return "invalid metadata association";
            assign(key, field_detail::object_ref(pkg, replay->imported));
            assign(script, std::to_string(replay->imported));
            assign(type, field_detail::quote(asset_object_path(pkg, replay->imported)));
            assign(fields, "{}");
            use_receipt = true;
            return {};
        }
        if ((member == "Type" || member == "ScriptStruct") && sibling(parent, "ScriptStruct") && sibling(parent, "Fields")) {
            if (p.name == "LayeredMove" || p.name == "Transformers" || p.name == "ProceduralDaySequences" || p.name == "SolverStack") {
                i32 target = replay ? replay->imported : 0;
                if (!target && p.name == "LayeredMove") {
                    for (i32 i = 1; size_t(i) <= pkg.imports.size(); ++i) {
                        if (asset_object_path(pkg, -i) == "/Script/Mover.LayeredMove_MultiJump") { target = -i; break; }
                    }
                }
                if (!target || field_detail::reflected_object_kind(pkg, target) != 2) return "no alternate instance type";
                assign(sibling(parent, "ScriptStruct"), std::to_string(target));
                assign(sibling(parent, "Type"), field_detail::quote(asset_object_path(pkg, target)));
                assign(sibling(parent, "Fields"), "{}");
                use_receipt = true;
                return {};
            }
            if (!outer || outer != root_value(original) || p.type_display != "ArrayProperty(StructProperty(InstancedStruct(/Script/CoreUObject)))")
                return "instance requires a compatible array";
            const auto list = u32(original.values[outer].payload);
            const auto entries = original.container_entries(list);
            const auto it = std::ranges::find_if(entries, [&](u32 entry) { return original.value_of_entry(entry) == parent; });
            if (it == entries.end() || entries.size() < 2) return "no peer instance";
            auto child = [&](size_t i) {
                const auto fields = sibling(original.value_of_entry(entries[i]), "Fields");
                const auto name = sibling(fields, "ParentOpName");
                return name && original.str(u32(original.values[name].payload)) != "None";
            };
            size_t first = it - entries.begin(), last = first;
            while (first && child(first - 1)) --first;
            while (last < entries.size() && child(last)) ++last;
            if (last == entries.size() || (!first && last + 1 == entries.size())) return "no movable instance group";
            auto begin = edited.chld.begin() + edited.containers[list].entries_off;
            if (first) std::rotate(begin, begin + first, begin + last + 1);
            else std::rotate(begin, begin + last + 1, begin + entries.size());
            permutation = "instance-order";
            return {};
        }
        if (member == "Offset" && sibling(parent, "TypeDef") && outer) {
            const auto definition = sibling(parent, "TypeDef");
            for (auto entry : original.container_entries(u32(original.values[outer].payload))) {
                const auto item = original.value_of_entry(entry), other = sibling(item, "Offset"), type = sibling(item, "TypeDef");
                if (!type || !other || other == current || hash_value(original, type) != hash_value(original, definition) ||
                    original.values[current].payload == original.values[other].payload) continue;
                std::swap(edited.values[current], edited.values[other]);
                permutation = "slot-swap";
                return {};
            }
            return "no other Niagara slot of the same type";
        }
        if (member == "TerminalSubCategoryObject") {
            const auto category = sibling(parent, "TerminalCategory"), sub = sibling(parent, "TerminalSubCategory");
            if (!category || !sub || original.str(u32(original.values[category].payload)) != "None" ||
                original.str(u32(original.values[sub].payload)) != "None") return "nonempty terminal type";
            for (i32 i = 1; size_t(i) <= pkg.imports.size(); ++i) {
                const auto type = field_detail::reflected_object_kind(pkg, -i);
                if ((type != 1 && type != 2) || !pkg.reflection->find_type(asset_object_path(pkg, -i))) continue;
                assign(current, field_detail::object_ref(pkg, -i));
                assign(category, type == 1 ? "\"object\"" : "\"struct\"");
                return {};
            }
            return "no reflected terminal object";
        }
        if (member == "Struct" || member == "Enum" || (member.empty() && sibling(outer, "VarData") == parent)) {
            const auto definition = sibling(outer, "TypeDef");
            const auto structure = sibling(definition, "Struct"), enumeration = sibling(definition, "Enum");
            const auto object = structure ? structure : sibling(definition, "ClassStructOrEnum");
            if (!object) return "missing tagged Niagara type";
            const auto previous = object_id(original, original.values[object]);
            if (sibling(outer, "Offset") && field_detail::reflected_object_kind(pkg, previous) == 1)
                return "Niagara parameter store object slot";
            const auto data = sibling(outer, "VarData");
            if (member == "Enum") {
                const auto integer = niagara_import("NiagaraInt32"), type = niagara_enum(0);
                if (!enumeration || !type || !integer) return "missing imported Niagara enum";
                assign(structure, field_detail::object_ref(pkg, integer));
                assign(enumeration, field_detail::object_ref(pkg, type));
                if (data && !original.container_entries(u32(original.values[data].payload)).empty()) assign(data, "[0, 0, 0, 0]");
            } else {
                const auto scalar = niagara_import("NiagaraFloat");
                if (previous == scalar || !scalar || !data) return "no alternate tagged Niagara scalar";
                assign(object, field_detail::object_ref(pkg, scalar));
                if (enumeration) assign(enumeration, "null");
                assign(data, "[1, 0, 128, 63]");
            }
            return {};
        }
        if (member == "Name" && outer && original.values[outer].kind == ValueKind::Container && sibling(parent, "Text")) {
            for (u32 i = 1; i < original.values.size(); ++i) {
                if (sibling(i, "Arguments") != outer) continue;
                const auto format = sibling(i, "Format"), history = sibling(i, "History"), pattern = sibling(format, "Invariant");
                if (!history || !pattern || original.str(u32(original.values[history].payload)) != "NamedFormat") continue;
                auto text = std::string(original.str(u32(original.values[pattern].payload)));
                const auto name = std::string(original.str(u32(original.values[current].payload)));
                const auto next = "Arg" + name, token = "{" + name + "}", replacement = "{" + next + "}";
                if (text.find(token) == text.npos) return "missing named placeholder";
                for (size_t pos = 0; (pos = text.find(token, pos)) != text.npos; pos += replacement.size())
                    text.replace(pos, token.size(), replacement);
                assign(pattern, field_detail::quote(text));
                assign(current, field_detail::quote(next));
                return {};
            }
        }
        if (member == "History") {
            const auto old = original.str(u32(original.values[current].payload));
            if (old == "Base") {
                const auto version = pkg.summary.find_custom_version("EditorObject");
                const auto source = sibling(parent, "Source");
                if (!source) return "missing source text";
                const auto text = field_detail::quote(original.str(u32(original.values[source].payload)));
                assign(parent, version >= 32 || (version < 0 && pkg.summary.ue5_version >= 1000) ?
                       "{ History = \"None\", Invariant = " + text + " }" : "{ History = \"None\" }");
            } else if (old == "None") {
                const auto source = sibling(parent, "Invariant");
                const auto text = source ? field_detail::quote(original.str(u32(original.values[source].payload))) : "\"\"";
                const bool notes = !(pkg.summary.package_flags & 0x80000000u) && pkg.summary.find_custom_version("FortniteMainBranch") >= 260;
                assign(parent, "{ History = \"Base\", Namespace = \"\", Key = \"\", Source = " + text + (notes ? ", DevNotes = \"\" }" : " }"));
            } else if (old == "OrderedFormat" || old == "NamedFormat") {
                const bool named = old == "OrderedFormat";
                edited.values[current].payload = edited.intern_string(named ? "NamedFormat" : "OrderedFormat");
                const auto args = sibling(parent, "Arguments");
                std::map<std::string_view, std::string> positions;
                size_t i = 0;
                for (auto entry : original.container_entries(u32(original.values[args].payload))) {
                    const auto arg = original.value_of_entry(entry);
                    const auto fields = original.container_entries(u32(original.values[arg].payload));
                    if (fields.size() != (named ? 1u : 2u)) return "unrecognized format argument";
                    const auto name = std::to_string(i++);
                    if (!named) {
                        const auto key = original.str(u32(original.values[original.value_of_entry(fields[0])].payload));
                        if (!positions.emplace(key, name).second) return "duplicate format argument";
                        remap_format |= key != name;
                    }
                    const auto key = original.format_ref(original.entries[fields.back()].head);
                    assign(arg, std::string("{ ") + (named ? "Name = \"" + name + "\", " : "") + key + " = 0 }");
                    const auto dest = edited.container_entries(u32(edited.values[arg].payload)).back();
                    edited.values[edited.value_of_entry(dest)] = original.values[original.value_of_entry(fields.back())];
                }
                if (remap_format) {
                    const auto pattern = sibling(sibling(parent, "Format"), "Invariant");
                    if (!pattern) return "missing invariant format";
                    auto text = original.str(u32(original.values[pattern].payload));
                    std::string remapped;
                    while (!text.empty()) {
                        const auto start = text.find('{');
                        if (start == text.npos) { remapped += text; break; }
                        const auto end = text.find('}', start + 1);
                        if (end == text.npos) return "invalid format placeholder";
                        const auto found = positions.find(text.substr(start + 1, end - start - 1));
                        if (found == positions.end()) return "unknown format argument";
                        remapped += text.substr(0, start + 1);
                        remapped += found->second + '}';
                        text.remove_prefix(end + 1);
                    }
                    assign(pattern, field_detail::quote(remapped));
                }
            } else return "unknown text history conversion";
            return {};
        }
        if (member == "Owner" || (member.empty() && sibling(outer, "Path") == parent)) {
            const auto group = member == "Owner" ? parent : outer;
            const auto owner = sibling(group, "Owner"), path = sibling(group, "Path");
            if (!path || original.values[path].kind != ValueKind::Container ||
                original.container_entries(u32(original.values[path].payload)).empty() ||
                (owner && !object_id(original, original.values[owner]))) return "no existing field path";
            assign(path, "[]");
            if (owner) assign(owner, "null");
            use_receipt = true;
            return {};
        }
        if (member == "Object" || member == "Function") {
            const auto object = sibling(parent, "Object"), function = sibling(parent, "Function");
            if (object && function && !object_id(original, original.values[object])) {
                const auto fn = original.str(u32(original.values[function].payload));
                if (fn != "None" && member == "Function") {
                    assign(function, "\"None\"");
                    use_receipt = true;
                    return {};
                }
                if (fn == "None" && p.name == "TheTimeline" && sibling(outer, "InterpFunc") == parent &&
                    sibling(outer, "FloatCurve") && asset_object_path(pkg, pkg.exports[index].class_index) == "/Script/Engine.TimelineComponent") {
                    assign(object, field_detail::object_ref(pkg, i32(index + 1)));
                    assign(function, "\"SetPlayRate\"");
                    return {};
                }
                if (fn != "None" && outer && p.type_display.starts_with("Multicast") && original.values[outer].kind == ValueKind::Container) {
                    for (const auto entry : original.container_entries(u32(original.values[outer].payload))) {
                        const auto other = original.value_of_entry(entry), id = sibling(other, "Object"), name = sibling(other, "Function");
                        if (!id || !name || !object_id(original, original.values[id]) || original.str(u32(original.values[name].payload)) != fn) continue;
                        std::swap(edited.values[other], edited.values[parent]);
                        permutation = "delegate-order";
                        return {};
                    }
                }
            }
            if (!object || !function || !object_id(original, original.values[object]) ||
                original.str(u32(original.values[function].payload)) == "None") return "no existing delegate binding";
            assign(object, "null");
            assign(function, "\"None\"");
            use_receipt = true;
            return {};
        }
        if (member == "key" && sibling(parent, "val") && outer && original.values[outer].kind == ValueKind::Container) {
            for (auto entry : original.container_entries(u32(original.values[outer].payload))) {
                const auto other = sibling(original.value_of_entry(entry), "key");
                if (!other || other == current || original.values[other].kind != ValueKind::String ||
                    original.values[current].kind != ValueKind::String || original.values[current].payload == original.values[other].payload) continue;
                std::swap(edited.values[current], edited.values[other]);
                permutation = "key-swap";
                return {};
            }
            return "no alternate map key";
        }
        if (member == "UnderlyingType" || member == "ClassStructOrEnum" || member == "VarData") {
            const auto def = member == "VarData" ? sibling(parent, "Type") : parent;
            const auto object = sibling(def, "ClassStructOrEnum"), kind = sibling(def, "UnderlyingType");
            if (object && !kind && member == "ClassStructOrEnum" && sibling(outer, "VarData") &&
                pkg.summary.find_custom_version("Niagara") < 64 && !sibling(outer, "Offset")) {
                const auto scalar = niagara_import("NiagaraFloat");
                if (scalar && scalar != object_id(original, original.values[object])) {
                    assign(object, field_detail::object_ref(pkg, scalar));
                    assign(sibling(outer, "VarData"), "[0, 0, 128, 63]");
                    return {};
                }
            }
            if (!object || !kind) return "missing Niagara type pair";
            const auto old = std::bit_cast<i64>(original.values[kind].payload);
            for (i32 n = 1; size_t(n) <= pkg.imports.size(); ++n) {
                if (replay->imported && -n != replay->imported) continue;
                const auto type = field_detail::reflected_object_kind(pkg, -n);
                if ((type == old && member == "UnderlyingType") || type < 1 || -n == object_id(original, original.values[object])) continue;
                if (member == "VarData" && type != 2) continue;
                if (sibling(outer, "Offset") && pkg.summary.find_custom_version("Niagara") < 64 &&
                    (type == 1 || old == 1 || field_detail::niagara_data_size(pkg, -n) !=
                     field_detail::niagara_data_size(pkg, object_id(original, original.values[object])))) continue;
                if (type == 1) {
                    const auto cls = asset_object_path(pkg, -n);
                    if (!pkg.reflection->is_a(cls, "/Script/Niagara.NiagaraDataInterface") &&
                        !pkg.reflection->is_a(cls, "/Script/Engine.Texture") && cls != "/Script/Engine.MaterialInterface" &&
                        cls != "/Script/Engine.StaticMesh" && cls != "/Script/Niagara.NiagaraScript" &&
                        cls != "/Script/Niagara.NiagaraParameterCollection") continue;
                } else if (type == 3) {
                    const auto* e = pkg.reflection->find_type(asset_object_path(pkg, -n));
                    if (!e || e->kind != "Enum" || std::ranges::none_of(e->values, &BootstrapEnumValue::selectable)) continue;
                } else if (type != 2 || !field_detail::niagara_data_size(pkg, -n)) continue;
                assign(object, field_detail::object_ref(pkg, -n));
                edited.values[kind].payload = u64(type);
                if (const auto offset = sibling(outer, "Offset"); offset && type == 3) {
                    const auto data = sibling(root_value(original), "ParameterData");
                    if (!data || original.values[data].kind != ValueKind::Container || original.values[offset].kind != ValueKind::Int)
                        return "missing Niagara parameter data";
                    const auto entries = original.container_entries(u32(original.values[data].payload));
                    const auto start = original.values[offset].payload;
                    if (start > entries.size() || entries.size() - start < 4) return "invalid Niagara data offset";
                    for (size_t i = 0; i < 4; ++i) edited.values[original.value_of_entry(entries[start + i])].payload = 0;
                }
                if (member == "VarData") {
                    const auto path = asset_object_path(pkg, -n);
                    const auto size = field_detail::niagara_data_size(pkg, -n);
                    const auto value = path == "/Script/CoreUObject.Quat4f" || path == "/Script/CoreUObject.Quat" ?
                        "0000000000000000000000000000803f" : std::string(size * 2, '0');
                    assign(current, "\"hex:" + value + "\"");
                } else if (auto data = sibling(outer, "VarData")) {
                    if (original.values[data].kind == ValueKind::String) assign(data, "\"hex:\"");
                    else if (original.values[data].kind == ValueKind::Container) assign(data, "[]");
                }
                return {};
            }
            return "no compatible Niagara type pair";
        }
        if (member == "OutputIndex") {
            const auto object = sibling(parent, "Expression");
            if (!object) return "missing material source";
            const auto old = object_id(original, original.values[object]);
            if (old && original.values[current].payload != UINT64_MAX) {
                assign(object, "null");
                edited.values[current].payload = UINT64_MAX;
                use_receipt = !field_detail::material_output(pkg, pkg.exports[index], old, i32(original.values[current].payload));
                return {};
            }
            const i32 output = original.values[current].payload ? 0 : 1;
            for (i32 n = 1; size_t(n) <= pkg.exports.size(); ++n) {
                if (n == old || !field_detail::material_output(pkg, pkg.exports[index], n, output)) continue;
                assign(object, field_detail::object_ref(pkg, n));
                edited.values[current].payload = u64(output);
                use_receipt = !field_detail::material_output(pkg, pkg.exports[index], old, i32(original.values[current].payload));
                return {};
            }
            return "no compatible multi-output material source";
        }
        return "no record converter";
    }

    std::string change(Model& m, u32 id, Types type, std::string_view key, bool root, u32 parent, u32 outer,
                       std::string_view path, std::string_view signature, bool keyed, const Evidence& request) {
        auto& v = m.values[id];
        const auto kind = type.empty() ? std::string_view{} : std::string_view(type.front().name);
        auto literal = [&](const std::string& value) {
            const auto from = parse_value(value);
            const auto replacement = m.clone_value_from(from, root_value(from));
            m.values[id] = m.values[replacement];
            return std::string{};
        };
        const auto has_type = [&](std::string_view s) { return signature.find(s) != signature.npos || p.type_display.find(s) != std::string::npos; };
        const auto used = [&](std::string_view value) {
            return keyed && std::ranges::any_of(original.values, [&](const auto& other) {
                return other.kind == ValueKind::String && original.str(u32(other.payload)) == value;
            });
        };
        if (request.existing_object()) {
            const auto old = object_id(m, v);
            const auto& name = request.target;
            i32 next = 0;
            const auto result = std::from_chars(name.data() + 7, name.data() + name.size(), next);
            if (result.ec != std::errc{} || !old || !next || next == old ||
                (next < 0 ? size_t(-i64(next)) > pkg.imports.size() : size_t(next) > pkg.exports.size()) ||
                field_detail::quote(name) != field_detail::object_ref(pkg, next) ||
                field_detail::quote(m.str(u32(v.payload))) != field_detail::object_ref(pkg, old) || used(name))
                return "expected a distinct existing reference";
            if (kind == "ObjectProperty" || kind == "ClassProperty" || kind == "InterfaceProperty" || kind == "WeakObjectProperty") {
                const auto* decl = root ? field_detail::property_declaration(pkg, pkg.exports[index], p.name, p.array_index) :
                    references.contains(current) ? references.at(current) : nullptr;
                if (!field_detail::compatible_reference(pkg, decl, kind, old) || !field_detail::compatible_reference(pkg, decl, kind, next))
                    return "reference pair lacks matching declarations";
            } else if (key == "Expression" && parent && old > 0 && next > 0 && sibling(parent, "Expression") == current) {
                const auto pin = sibling(parent, "OutputIndex");
                if (!pin || original.values[pin].kind != ValueKind::Int) return "missing material output";
                const auto output = i32(std::bit_cast<i64>(original.values[pin].payload));
                const auto& owner = pkg.exports[index];
                if ((!field_detail::material_output(pkg, owner, old, output) || !field_detail::material_output(pkg, owner, next, output)) &&
                    !field_detail::matching_attribute_outputs(pkg, owner, old, next, output)) return "incompatible material outputs";
            } else return "not an object reference";
            return literal(field_detail::object_ref(pkg, next));
        }
        const bool niagara = has_type("NiagaraVariable") || has_type("NiagaraTypeDefinition");
        if (niagara && path.ends_with(".VarData[]") && v.kind == ValueKind::Int) {
            const auto def = sibling(outer, "TypeDef");
            const auto structure = sibling(def, "Struct"), object = structure ? structure : sibling(def, "ClassStructOrEnum");
            const auto index = object ? object_id(original, original.values[object]) : 0;
            const auto size = field_detail::niagara_data_size(pkg, index);
            if (size < 4 || size != original.container_entries(u32(original.values[parent].payload)).size())
                return "no writable tagged Niagara data byte";
            v.payload ^= 1;
            return {};
        }
        if (key == "Offset" && path.ends_with(".SortedParameterOffsets[].Offset") && sibling(parent, "TypeDef"))
            return "parameter offsets require a matching slot permutation";
        if (has_type("NiagaraTypeDefinition") && (key == "Struct" || key == "Enum")) {
            const auto structure = sibling(parent, "Struct"), enumeration = sibling(parent, "Enum");
            const auto old = structure ? object_id(original, original.values[structure]) : 0;
            if (sibling(outer, "Offset") && field_detail::reflected_object_kind(pkg, old) == 1) {
                if (replay && replay->imported && key == "Struct" && asset_object_path(pkg, old) == "/Script/Engine.MaterialInterface" &&
                    asset_object_path(pkg, replay->imported) == "/Script/Engine.Material") return literal(field_detail::object_ref(pkg, replay->imported));
                return "Niagara parameter store object slot";
            }
            const auto data = sibling(outer, "VarData");
            const auto size = data ? original.container_entries(u32(original.values[data].payload)).size() : 0;
            const auto integer = niagara_import("NiagaraInt32");
            if (key == "Enum") {
                if (object_id(m, v)) return literal("null");
                if (!integer || old != integer || (size && size != 4)) return "Niagara enum requires integer storage";
                u32 ordinal = 0;
                if (size) {
                    unsigned shift = 0;
                    for (auto slot : original.container_entries(u32(original.values[data].payload))) {
                        ordinal |= u32(original.values[original.value_of_entry(slot)].payload) << shift;
                        shift += 8;
                    }
                }
                const auto alternate = niagara_enum(std::bit_cast<i32>(ordinal));
                if (!alternate) return "no compatible imported Niagara enum";
                return literal(field_detail::object_ref(pkg, alternate));
            }
            const auto candidate = old == integer ? niagara_import("NiagaraFloat") : integer;
            if (!candidate || (size && size != 4) || (enumeration && object_id(original, original.values[enumeration])))
                return "Niagara type requires matching variable bytes";
            return literal(field_detail::object_ref(pkg, candidate));
        }
        if (niagara && key == "ClassStructOrEnum") {
            const auto old = object_id(m, v);
            const auto category = field_detail::reflected_object_kind(pkg, old);
            if (category < 1) return "Niagara type requires a matching discriminator";
            const auto size = field_detail::niagara_data_size(pkg, old);
            i32 fallback = 0;
            for (i32 n = 1; size_t(n) <= pkg.imports.size(); ++n) {
                if (old == -n || field_detail::reflected_object_kind(pkg, -n) != category) continue;
                if (category == 2 && (!size || field_detail::niagara_data_size(pkg, -n) != size)) continue;
                if (category == 2 && (asset_object_path(pkg, -n) == "/Script/CoreUObject.Quat4f" ||
                    asset_object_path(pkg, -n) == "/Script/CoreUObject.Quat" || asset_object_path(pkg, -n) == "/Script/Niagara.NiagaraBool")) {
                    if (!fallback) fallback = -n;
                    continue;
                }
                if (category == 1 && !pkg.reflection->is_a(asset_object_path(pkg, -n), "/Script/Niagara.NiagaraDataInterface")) continue;
                if (category == 3 && !pkg.reflection->find_type(asset_object_path(pkg, -n))) continue;
                return literal(field_detail::object_ref(pkg, -n));
            }
            if (fallback) return literal(field_detail::object_ref(pkg, fallback));
            return "no compatible Niagara type";
        }
        if (niagara && key == "Flags" && v.kind == ValueKind::Int) { v.payload ^= 1; return {}; }
        if (niagara && key == "VarData" && v.kind == ValueKind::String) {
            const auto object = sibling(sibling(parent, "Type"), "ClassStructOrEnum");
            const auto size = object ? field_detail::niagara_data_size(pkg, object_id(original, original.values[object])) : 0;
            if (!size) return "no known Niagara value layout";
            const auto data = m.str(u32(v.payload));
            if (data != "hex:" && data.size() != 4 + size * 2) return "incompatible Niagara value length";
            if (data != "hex:") return literal("\"hex:\"");
            const auto path_name = asset_object_path(pkg, object_id(original, original.values[object]));
            if (path_name == "/Script/CoreUObject.Quat4f" || path_name == "/Script/CoreUObject.Quat")
                return literal("\"hex:0000000000000000000000000000803f\"");
            return literal("\"hex:" + std::string(2 * size, '0') + "\"");
        }
        if (has_type("EdGraphPinType") && parent) {
            const auto slot = sibling(parent, "Category");
            const auto category = slot ? original.str(u32(original.values[slot].payload)) : std::string_view{};
            if (key == "Container") {
                if (v.payload == 3) return "map pin requires a value type";
                v.payload = !v.payload;
                return {};
            }
            if (key == "TypeObject") {
                const int want = category == "struct" ? 2 : category == "object" || category == "class" ? 1 : 0;
                if (want) for (i32 n = 1; size_t(n) <= pkg.imports.size(); ++n) {
                    if (std::bit_cast<i64>(v.payload) != -n && field_detail::reflected_object_kind(pkg, -n) == want) {
                        v.payload = std::bit_cast<u64>(-i64(n)); return {};
                    }
                }
                return "no alternative pin type object";
            }
            if (key == "Category" || key == "Subcategory") {
                for (std::string_view s : {"bool", "string", "name", "int", "object", "class", "double", "float"}) {
                    if (s == m.str(u32(v.payload))) continue;
                    if (key == "Subcategory" ? category == "real" && (s == "double" || s == "float") :
                        (category == "object" || category == "class") ? (s == "object" || s == "class") :
                        (category != "struct" && category != "real" && (s == "bool" || s == "int" || s == "string" || s == "name")))
                        return literal(field_detail::quote(s));
                }
                return "pin type requires a paired category";
            }
            if ((key == "Weak" && category != "object") || (key == "ObjectWrapper" && category != "object" && category != "class") ||
                (key == "SinglePrecision" && category != "real")) return "inapplicable pin flag";
        }
        if (kind == "ObjectProperty" || kind == "InterfaceProperty" || kind == "WeakObjectProperty" || kind == "ClassProperty") {
            const auto old = object_id(m, v);
            const auto* prop = root ? field_detail::property_declaration(pkg, pkg.exports[index], p.name, p.array_index) :
                references.contains(current) ? references.at(current) : nullptr;
            if (!old && field_detail::transient_reference(prop)) return "transient reference cache";
            BootstrapProperty slot_type;
            if (!old && prop && path.ends_with(".UObjects[]") && sibling(outer, "UObjects") == parent &&
                pkg.summary.find_custom_version("Niagara") >= 0 && pkg.summary.find_custom_version("Niagara") < 53) {
                const auto offsets = sibling(outer, "SortedParameterOffsets");
                if (!offsets || original.values[offsets].kind != ValueKind::Container) return "missing Niagara slot types";
                const auto list = original.container_entries(u32(original.values[parent].payload));
                const auto pos = std::ranges::find_if(list, [&](u32 e) { return original.value_of_entry(e) == current; });
                slot_type = *prop;
                slot_type.target.clear();
                for (auto entry : original.container_entries(u32(original.values[offsets].payload))) {
                    const auto item = original.value_of_entry(entry), offset = sibling(item, "Offset");
                    const auto id = sibling(sibling(item, "TypeDef"), "Struct");
                    if (!id || !offset || original.values[offset].payload != u64(pos - list.begin())) continue;
                    const auto cls = object_id(original, original.values[id]);
                    if (field_detail::reflected_object_kind(pkg, cls) != 1) continue;
                    const auto target = asset_object_path(pkg, cls);
                    if (pkg.reflection->is_a(target, "/Script/Niagara.NiagaraDataInterface")) continue;
                    if (!slot_type.target.empty()) return "ambiguous Niagara slot type";
                    slot_type.target = target;
                }
                prop = &slot_type;
            }
            const bool icon = p.name == "Mappings" && path.ends_with(".PlayerMappableOptions.Metadata");
            auto valid = [&](i32 n) {
                return (!icon || !detail::engine_asset_import(pkg, n, "Texture2D").empty()) &&
                       field_detail::compatible_reference(pkg, prop, kind, n);
            };
            const bool components = p.name == "BlueprintCreatedComponents" || p.name == "InstanceComponents";
            if (old) {
                use_receipt = components || !valid(old);
                if (replay && replay->imported) {
                    if (components || !valid(replay->imported)) return "import does not match reflected declaration";
                    return literal(field_detail::object_ref(pkg, replay->imported));
                }
                return literal("null");
            }
            if (components) return "actor component slot requires an existing owned component";
            if (!prop || !prop->target.starts_with('/') || !pkg.reflection->find_type(prop->target))
                return "missing reflected object declaration";
            if (prop->kind == "WeakObjectProperty" && prop->target == "/Script/CoreUObject.Object") {
                if (key == "TerminalSubCategoryObject") return "terminal object requires matching category";
                if (key == "WeakEndpoint" || key == "ReferenceObject") {
                    for (i32 n = 1; size_t(n) <= pkg.exports.size(); ++n) {
                        const auto type = asset_object_path(pkg, pkg.exports[n - 1].class_index);
                        const bool suitable = key == "WeakEndpoint" ?
                            type == "/Script/BlueprintGraph.K2Node_FunctionEntry" || type == "/Script/BlueprintGraph.K2Node_CustomEvent" :
                            pkg.reflection->is_a(type, "/Script/Engine.Actor") || pkg.reflection->is_a(type, "/Script/Engine.PrimitiveComponent");
                        if (suitable && valid(n)) return literal(field_detail::object_ref(pkg, n));
                    }
                    return "no compatible local endpoint or actor handle";
                }
            }
            if (replay && replay->imported) {
                if (!valid(replay->imported)) return "import does not match reflected declaration";
                return literal(field_detail::object_ref(pkg, replay->imported));
            }
            for (i32 n = 1; size_t(n) <= pkg.imports.size(); ++n) if (valid(-n)) return literal(field_detail::object_ref(pkg, -n));
            for (i32 n = 1; size_t(n) <= pkg.exports.size(); ++n) if (valid(n)) return literal(field_detail::object_ref(pkg, n));
            return "no compatible package object";
        }
        if ((kind.empty() || (kind == "IntProperty" && (has_type("ShadingModelMaterialInput") || has_type("SubstrateMaterialInput")))) &&
            parent && (key == "Expression" || key == "OutputIndex")) {
            const auto siblings = original.container_entries(u32(original.values[parent].payload));
            if (siblings.size() >= 2 && original.ref_simple_name(original.entries[siblings[0]].head) == "Expression" &&
                original.ref_simple_name(original.entries[siblings[1]].head) == "OutputIndex") {
                const auto source = object_id(original, original.values[original.value_of_entry(siblings[0])]);
                const auto output = i32(std::bit_cast<i64>(original.values[original.value_of_entry(siblings[1])].payload));
                auto valid = [&](i32 n, i32 o) { return field_detail::material_output(pkg, pkg.exports[index], n, o); };
                if (!valid(source, output)) {
                    if (source && key == "Expression") { use_receipt = true; return literal("null"); }
                    return "unverified material output";
                }
                if (key == "Expression") {
                    if (source) return literal("null");
                    for (i32 n = 1; size_t(n) <= pkg.exports.size(); ++n)
                        if (valid(n, output)) return literal(field_detail::object_ref(pkg, n));
                    return "no compatible material source";
                }
                const i32 next = output ? 0 : source ? 1 : -1;
                if (!valid(source, next)) return "no alternative material output";
                v.payload = std::bit_cast<u64>(i64(next));
                return {};
            }
        }
        if (v.kind == ValueKind::Ref) {
            const auto value = m.format_ref(static_cast<u32>(v.payload));
            if (value == "true" || value == "false") return literal(value == "true" ? "false" : "true");
            return "symbolic value";
        }
        if (v.kind == ValueKind::Int) {
            const auto old = std::bit_cast<i64>(v.payload);
            if (key == "Frame" || key == "LowerValue") v.payload = std::bit_cast<u64>(old <= INT32_MIN ? old + 1 : old - 1);
            else if (key == "UpperValue") v.payload = std::bit_cast<u64>(old >= INT32_MAX ? old - 1 : old + 1);
            else if (key.starts_with("Mask") || key == "LowerType" || key == "UpperType") v.payload = old == 0;
            else if (keyed && (key == "key" || key.empty())) {
                std::set<u64> occupied;
                for (const auto& item : original.values) if (item.kind == ValueKind::Int) occupied.insert(item.payload);
                v.payload = 1;
                while (occupied.contains(v.payload)) ++v.payload;
            }
            else v.payload = v.payload == 1 ? 2 : 1;
            return {};
        }
        if (v.kind == ValueKind::Float) {
            const auto old = std::bit_cast<double>(v.payload);
            double next = old == 1.5 ? 2.5 : 1.5;
            if (key == "Time" && kind.empty()) {
                const double n = std::floor(old) - 1;
                if (n < old && n >= -16777216) next = n;
            }
            v.payload = std::bit_cast<u64>(next);
            return {};
        }
        if (v.kind != ValueKind::String) return "no scalar value";
        const std::string old(m.str(static_cast<u32>(v.payload)));
        if (key == "BoundObjectPinName" && event_record() && old != "None") {
            use_receipt = true;
            return literal("\"None\"");
        }
        if (old == "-0.0" && (kind == "FloatProperty" || kind == "DoubleProperty" || kind.empty())) return literal("1.5");
        std::string next;
        if (kind == "EnumProperty" || kind == "ByteProperty") {
            if (!pkg.reflection || type.size() < 2) return "enum declaration absent";
            std::string_view module;
            if (type.size() >= 3 && type[1].inner_count == 1) module = type[2].name;
            const bool nested = !root && type.size() == 2 && pkg.summary.ue5_version < 1012;
            const auto* decl = field_detail::user_enum(pkg, type, old);
            const auto* canonical = root ? field_detail::property_enum(pkg, pkg.exports[index], p) : nullptr;
            if (!decl) decl = canonical;
            if (!decl && (nested || module.starts_with("/Script/"))) {
                decl = pkg.reflection->find_type(nested ? type[1].name : std::string(module) + '.' + type[1].name);
                if (decl && !decl->path.starts_with("/Script/")) decl = nullptr;
            }
            if (!decl) {
                const auto choices = field_detail::archive_enumerators(pkg, pkg.exports[index], p, root ? std::string_view(p.name) : key, type, old);
                for (auto item : choices) if (item != old && !used(item)) return literal(field_detail::quote(item));
            }
            if (!decl || decl->kind != "Enum") return "enum declaration absent";
            bool known = false;
            std::string missing;
            for (const auto& item : decl->values) {
                if (!item.selectable()) continue;
                if (item.name == old) known = true;
                else if (item.name == "EPlayerMappableKeySettingBehaviors::OverrideSettings" && key == "SettingBehavior") continue;
                else if (used(item.name)) continue;
                else if (next.empty() && std::ranges::find(pkg.names, item.name) != pkg.names.end()) next = item.name;
                else if (missing.empty()) missing = item.name;
            }
            if (next.empty()) next = missing;
            if (next.empty()) return "no reversible visible enumerator";
            if (!known) {
                if (!canonical && !old.starts_with(type[1].name + "::") && std::ranges::none_of(decl->values, [&](const auto& item) {
                    return item.name == old;
                })) return "unrecognized original enumerator";
                use_receipt = true;
            }
        } else if (kind == "SoftObjectProperty" || kind == "SoftClassProperty" ||
                   (kind == "StructProperty" && type.size() > 1 && (type[1].name == "SoftObjectPath" || type[1].name == "SoftClassPath"))) {
            const auto& paths = pkg.soft_object_paths;
            if (paths.empty()) return "no soft path table";
            if (replay && replay->soft_receipt) {
                if (request.target.empty() || request.target != paths.back() || old == request.target || used(request.target))
                    return "invalid prepared soft path";
                return literal(field_detail::quote(request.target));
            }
            const auto found = std::ranges::find_if(paths, [&](const auto& s) { return old != s && !used(s); });
            if (found == paths.end()) {
                if (!old.empty() && pkg.summary.ue5_version >= 1008 && !keyed) return literal("\"\"");
                return "no alternative soft path";
            }
            next = *found;
        } else if (kind == "UInt64Property") {
            next = old == "9223372036854775808" ? "9223372036854775809" : "9223372036854775808";
        } else if (kind == "LazyObjectProperty" || (kind == "StructProperty" && type.size() > 1 && type[1].name == "Guid")) {
            if (old.size() != 32) return "unknown guid layout";
            if (p.name == "EmitterHandles" && path.ends_with(".VersionedInstance.Version")) {
                const auto emitter = sibling(parent, "Emitter");
                const auto ref = emitter ? object_id(original, original.values[emitter]) : 0;
                if (ref <= 0 || size_t(ref) > pkg.exports.size()) return "no versioned emitter";
                if (old != std::string(32, '0')) next.assign(32, '0');
                else {
                    const auto& exp = pkg.exports[ref - 1];
                    TaggedPropertyBlock info;
                    Bytes tail;
                    std::string error;
                    if (!read_export_properties(pkg, exp, exp.raw_tail, info, tail, error)) return "missing emitter data";
                    for (const auto& prop : info.props) if (prop.name == "ExposedVersion" && prop.vsl_value.size() == 34)
                        next = prop.vsl_value.substr(1, 32);
                    if (next.empty()) return "no exposed emitter version";
                }
            } else if (p.name == "CachedMeshBodySetupGuid") {
                next.assign(32, '0');
                if (next == old) return "empty body cache";
                use_receipt = true;
            } else {
                next = old;
                next.back() = old.back() == '1' ? '2' : '1';
            }
        } else if (kind == "StrProperty" || kind == "AnsiStrProperty" || kind == "Utf8StrProperty" ||
                   (key == "InputName" && has_type("ExpressionInput") && pkg.summary.find_custom_version("FrameworkObject") < 31) ||
                   (kind.empty() && (key == "Source" || key == "Invariant" || key == "DevNotes" || key == "SubPath" || key == "Key" || key == "Namespace")) ||
                   (path.ends_with(".ExtraNames[]") && has_type("PCGAttributeProperty"))) {
            next = old;
            if (!next.empty() && next.front() != '{' && static_cast<unsigned char>(next.front()) < 128) next.front() = old.front() == 'X' ? 'Y' : 'X';
            else next += 'X';
        } else if (kind == "NameProperty" || (niagara && key == "Name") || key == "AttributeName" || key == "DomainName" || key == "PropertyName" || key == "DisplayName" ||
                   key == "InputName" || key == "TableId" || key == "AssetPath" || key == "Asset" || key == "Package" ||
                   (kind.ends_with("DelegateProperty") && key == "Function")) {
            const auto parts = field_detail::split_name(old);
            const auto suffix = old.substr(parts.base.size());
            for (const auto& name : pkg.names) {
                if (!name.empty() && name != "None" && name != parts.base && name.size() <= 64 && !used(name + suffix) &&
                    name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") == name.npos) {
                    next = name + suffix;
                    break;
                }
            }
            if (next.empty()) return "no alternative name";
        } else return "opaque or identity string";
        if (old == next) return "no alternative value";
        v.payload = m.intern_string(next);
        return {};
    }

    void with_local(Evidence& row, const PathKey& key) {
        std::vector<u8> staged{42};
        LocalExportReceipt receipt;
        AssetReplay local(replay->codecs);
        local.fields_only = replay->fields_only;
        local.records = true;
        local.local_receipt = &receipt;
        local.initial = bytes;
        std::string error;
        const bool mapping = row.target == "/Script/EnhancedInput.PlayerMappableKeySettings";
        const bool animation = p.name == "Notifies";
        const bool context = p.name == "Results" || p.name == "NamingTokensContext";
        auto context_kind = p.name == "Results" ? LocalContext::PCapNamingTokensContext : LocalContext::InterchangeResultsContainer;
        const bool subject = p.name == "Subjects";
        size_t subject_index = std::string_view::npos;
        const bool emitter = p.name == "EmitterHandles";
        float burst = -1.f;
        const bool binding = p.name == "Bindings";
        Bytes model_source;
        const bool destruction = p.name == "BodySetup";
        const bool texture = p.name == "Argument";
        const bool preview = row.target == "/Script/Engine.ArrowComponent";
        size_t texture_input = pkg.exports.size();
        const bool material = !mapping && !animation && !context && !subject && !emitter && !binding && !destruction && !texture && !preview;
        using Kind = AnimationNotify::Kind;
        AnimationNotify notify{Kind::PlayMontageNotify, std::string_view::npos, {}};
        if (row.target == "/Script/AnimGraphRuntime.AnimNotify_PlayMontageNotifyWindow") notify.kind = Kind::PlayMontageNotifyWindow;
        if (row.target == "/Script/PoseSearch.AnimNotifyState_PoseSearchBlockTransition") notify.kind = Kind::PoseSearchBlockTransition;
        if (row.target == "/Script/PoseSearch.AnimNotify_PoseSearchEvent") {
            notify.kind = Kind::PoseSearchEvent;
            notify.event_tag = "Mover.IsOnGround";
        }
        PlayerMappableKeySettings mapping_value{"None", "Create Bookmark", "Bookmarks"};
        MaterialConstant value;
        value.editor_x = -1328;
        value.editor_y = 320;
        const bool vector = p.type_display == "StructProperty(VectorMaterialInput(/Script/Engine))";
        if (vector) value.value = std::array<float, 3>{0.f, 0.f, 2.f};
        else value.value = 0.25f;
        auto stage = [&](Bytes input, std::vector<u8>& result, i32& child, LocalExportReceipt& saved) {
            if (preview) return prepare_ue_preview_arrow(input, index, "HitPreview", value.guid, result, child, saved, error, opts);
            if (texture) return prepare_ue_texture_threshold(input, texture_input, result, child, saved, error, opts);
            if (destruction) return prepare_ue_destruction_body(input, index, value.guid, result, child, saved, error, opts);
            if (binding) return prepare_ue_mvvm_boolean_not(input, index, model_source,
                key.path.ends_with(".SourceToDestinationConversion") ? MVVMDirection::SourceToDestination : MVVMDirection::DestinationToSource,
                result, child, saved, error, opts);
            if (emitter) return prepare_ue_stateless_emitter(input, index, burst, result, child, saved, error, opts);
            if (subject) return prepare_ue_live_link_settings(input, index, subject_index, false, result, child, saved, error, opts);
            if (context) return prepare_ue_local_context(input, index, context_kind, result, child, saved, error, opts);
            if (animation) return prepare_ue_animation_notify(input, index, notify, result, child, saved, error, opts);
            return mapping ? prepare_ue_mapping_settings(input, index, mapping_value, result, child, saved, error, opts) :
                             prepare_ue_material_constant(input, index, value, result, child, saved, error, opts);
        };
        if (stage(bytes, staged, local.imported, receipt) || error.empty() || staged != std::vector<u8>{42} || local.imported)
            return record(row, "failed", "invalid local object identity accepted");
        error.clear();
        context_kind = p.name == "Results" ? LocalContext::InterchangeResultsContainer : LocalContext::PCapNamingTokensContext;
        if (animation || subject) {
            size_t n = 0;
            for (auto entry : original.container_entries(u32(original.values[root_value(original)].payload))) {
                const auto id = original.value_of_entry(entry);
                if (sibling(id, "Notify") == current || sibling(id, "NotifyStateClass") == current) notify.event_index = n;
                if (sibling(id, "Settings") == current) subject_index = n;
                ++n;
            }
        }
        mapping_value.name = "CreateBookmarkRight";
        texture_input = index;
        if (binding) model_source = replay->targets.at(row.target_source);
        burst = 0.125f;
        value.guid = {0x58625FE1, 0x49D94CDC, 0x9559B062, 0x7E100000 | u32(ordinal)};
        if (!stage(bytes, staged, local.imported, receipt)) {
            ++row.attempts;
            if (error.empty() || staged != std::vector<u8>{42} || local.imported) return record(row, "failed", "non-atomic local export rejection");
            return record(row, local.fields_only ? "blocked" : "failed", "local export: " + error);
        }
        PackageData prepared;
        if (!read_ue_uasset(staged, prepared, error, opts) || prepared.exports.size() != pkg.exports.size() + 1 + emitter + preview ||
            local.imported != i32(pkg.exports.size() + 1) || asset_object_path(prepared, prepared.exports[local.imported - 1].class_index) != row.target)
            return record(row, "failed", "local export identity: " + error);
        std::vector<u8> retry{42};
        LocalExportReceipt other;
        i32 duplicate = 0;
        if (stage(staged, retry, duplicate, other) || error.empty() || duplicate ||
            retry != std::vector<u8>{42}) return record(row, "failed", "duplicate local export");
        for (size_t i = 0; i < pkg.exports.size(); ++i) {
            if (material && i == index) continue;
            const bool script = preview && i + 2 >= pkg.exports.size();
            if ((pkg.exports[i].raw_tail != prepared.exports[i].raw_tail) != script)
                return record(row, "failed", "local export changed another object or missed the construction script");
        }
        const auto& owner = prepared.exports[index];
        TaggedPropertyBlock next;
        Bytes tail;
        if (!read_export_properties(prepared, owner, owner.raw_tail, next, tail, error) || next.props.size() != block.props.size() + material ||
            (material && next.props.back().name != "ExpressionCollection") || next.props[ordinal].vsl_value != p.vsl_value ||
            next.props[ordinal].raw_value != p.raw_value || next.props[ordinal].tag_offset != p.tag_offset)
            return record(row, "failed", "local export changed original input: " + error);
        probe_prepared(row, key, local, prepared, staged, opts, next);
    }

    void probe_prepared(Evidence& row, const PathKey& key, AssetReplay& local, const PackageData& prepared, Bytes staged,
                        const PackageReadOptions& options, const TaggedPropertyBlock& next) {
        FieldPaths one;
        auto& selected = one.paths[key];
        selected = row;
        selected.seen = 0;
        FieldProbe probe{prepared, staged, options, source, index, ordinal, next, next.props[ordinal], issues, one, {}, {}, {}};
        probe.replay = &local;
        probe.run();
        if (selected.seen != 1 || selected.status.empty()) return record(row, "failed", "preparation changed path identity");
        row = std::move(selected);
    }

    void with_soft(Evidence& row, const PathKey& key) {
        if (replay->records || replay->prune || row.target_source.empty() || original.values[current].kind != ValueKind::String)
            return record(row, "blocked", "expected a soft path value and public target package");
        PackageSoftPathReceipt receipt;
        const auto old = original.str(u32(original.values[current].payload));
        const SoftAssetPath path{index, ordinal, old, row.target, replay->targets.at(row.target_source)};
        std::vector<u8> staged{42};
        std::string error;
        if (!prepare_ue_soft_asset_path(bytes, path, staged, receipt, error, opts)) {
            ++row.attempts;
            if (staged != std::vector<u8>{42} || error.empty()) return record(row, "failed", "non-atomic soft path refusal");
            return record(row, replay->fields_only ? "blocked" : "failed", "soft path: " + error);
        }
        PackageData prepared;
        if (!read_ue_uasset(staged, prepared, error, opts) || prepared.exports.size() != pkg.exports.size() ||
            prepared.imports.size() != pkg.imports.size() || prepared.soft_object_paths.size() != pkg.soft_object_paths.size() + 1 ||
            prepared.soft_object_paths.back() != row.target) return record(row, "failed", "soft asset identity: " + error);
        const auto& owner = prepared.exports[index];
        TaggedPropertyBlock next;
        Bytes tail;
        if (owner.raw_tail != pkg.exports[index].raw_tail || !read_export_properties(prepared, owner, owner.raw_tail, next, tail, error) ||
            next.props.size() != block.props.size() || next.props[ordinal].tag_offset != p.tag_offset ||
            next.props[ordinal].raw_value != p.raw_value || next.props[ordinal].vsl_value != p.vsl_value)
            return record(row, "failed", "soft path preparation changed the original field: " + error);
        AssetReplay local(replay->codecs);
        local.fields_only = replay->fields_only;
        local.soft_receipt = &receipt;
        local.initial = bytes;
        probe_prepared(row, key, local, prepared, staged, opts, next);
    }

    void with_import(Evidence& row, const PathKey& key) {
        if (replay->records && p.name == "Bindings" && !row.target_source.empty() &&
            row.target == "/Script/ModelViewViewModelBlueprint.MVVMBlueprintViewConversionFunction") return with_local(row, key);
        if (replay->records && row.target_source.empty() && (row.target == "/Script/EnhancedInput.PlayerMappableKeySettings" ||
            (p.type_display.starts_with("StructProperty(HitResult") && row.target == "/Script/Engine.ArrowComponent") ||
            (p.name == "BodySetup" && row.target == "/Script/Engine.BodySetup") ||
            (p.name == "Argument" && row.target == "/Script/TextureGraph.TG_Expression_Threshold") ||
            (p.name == "Results" && row.target == "/Script/InterchangeCore.InterchangeResultsContainer") ||
            (p.name == "NamingTokensContext" && row.target == "/Script/PerformanceCaptureWorkflow.PCapNamingTokensContext") ||
            (p.name == "Subjects" && row.target == "/Script/LiveLinkInterface.LiveLinkSubjectSettings") ||
            (p.name == "EmitterHandles" && row.target == "/Script/Niagara.NiagaraStatelessEmitter") ||
            (p.name == "Notifies" && (row.target == "/Script/AnimGraphRuntime.AnimNotify_PlayMontageNotify" ||
             row.target == "/Script/AnimGraphRuntime.AnimNotify_PlayMontageNotifyWindow" ||
             row.target == "/Script/PoseSearch.AnimNotify_PoseSearchEvent" ||
             row.target == "/Script/PoseSearch.AnimNotifyState_PoseSearchBlockTransition")) ||
            row.target == "/Script/Engine.MaterialExpressionConstant" ||
            row.target == "/Script/Engine.MaterialExpressionConstant3Vector")) return with_local(row, key);
        std::vector<u8> staged{42};
        const Bytes target = row.target_source.empty() ? Bytes{} : Bytes(replay->targets.at(row.target_source));
        PackageImportReceipt receipt, curve_receipt;
        AssetReplay local(replay->codecs);
        local.fields_only = replay->fields_only;
        local.records = replay->records;
        local.import_receipt = &receipt;
        local.initial = bytes;
        std::string error;
        auto options = opts;
        Bytes base = bytes;
        std::vector<u8> first{42};
        if (!row.curve_source.empty()) {
            const Bytes curve = replay->targets.at(row.curve_source);
            options.curve_atlas_row = CurveAtlasRow::read(target, curve, error);
            if (!options.curve_atlas_row || options.curve_atlas_row->atlas_path() != row.target ||
                !prepare_ue_reference_import(base, index, options.curve_atlas_row->curve_path(), curve, first, local.curve, curve_receipt, error, opts)) {
                ++row.attempts;
                if (first != std::vector<u8>{42} || local.curve) return record(row, "failed", "non-atomic curve rejection");
                return record(row, local.fields_only ? "blocked" : "failed", "curve import: " + error);
            }
            base = first;
            local.curve_receipt = &curve_receipt;
        }
        auto stage = [&](const PackageReadOptions& settings) {
            return prepare_ue_reference_import(base, index, row.target, target, staged, local.imported, receipt, error, settings);
        };
        bool accepted = stage(opts);
        if (!accepted && error.starts_with("cannot relocate absolute or unrecognized") && !local.curve) {
            if (staged != std::vector<u8>{42} || local.imported) return record(row, "failed", "non-atomic import relocation");
            auto move = opts;
            move.relocate_verified_bulk = true;
            accepted = stage(move);
            local.relocated_import = accepted;
        }
        if (!accepted) {
            ++row.attempts;
            if (error.empty() || staged != std::vector<u8>{42} || local.imported) return record(row, "failed", "non-atomic import rejection");
            return record(row, local.fields_only ? "blocked" : "failed", "import: " + error);
        }
        PackageData prepared;
        if (!read_ue_uasset(staged, prepared, error, options) || prepared.exports.size() != pkg.exports.size() ||
            (local.curve && asset_object_path(prepared, local.curve) != options.curve_atlas_row->curve_path()) ||
            !local.imported || local.imported != -i32(prepared.imports.size()) || prepared.imports.size() <= pkg.imports.size() ||
            asset_object_path(prepared, local.imported) != row.target) return record(row, "failed", "import identity: " + error);
        TaggedPropertyBlock next;
        Bytes tail;
        const auto& owner = prepared.exports[index];
        if ((!local.relocated_import && owner.raw_tail != pkg.exports[index].raw_tail) ||
            !read_export_properties(prepared, owner, owner.raw_tail, next, tail, error) || next.props.size() != block.props.size() ||
            next.props[ordinal].tag_offset != p.tag_offset || next.props[ordinal].raw_value != p.raw_value || next.props[ordinal].vsl_value != p.vsl_value)
            return record(row, "failed", "import changed field: " + error);
        probe_prepared(row, key, local, prepared, staged, options, next);
    }

    void walk(u32 id, const std::string& path, std::string signature, Types type, std::string_view member,
               std::string guard, bool keyed = false, u32 parent = 0, u32 outer = 0) {
        current = id;
        const auto& value = original.values.at(id);
        const auto kind = type.empty() ? std::string_view{} : std::string_view(type[0].name);
        const auto element = elements.find(id);
        if (element != elements.end()) signature += " / StructProperty(" + element->second + ')';
        if (kind.ends_with("DelegateProperty") && (member == "Object" || member == "Function")) guard = "delegate binding";
        const auto has_type = [&](std::string_view s) { return signature.find(s) != signature.npos || p.type_display.find(s) != std::string::npos; };
        if ((member == "Member" || member == "MemberParent" || member == "MemberGuid") && has_type("EdGraphPinType"))
            guard = "pin member identity";
        if (member == "UnderlyingType" && (has_type("NiagaraTypeDefinition") || has_type("NiagaraVariable")))
            guard = "Niagara type discriminator";
        if ((member == "CPPTypeName" || member == "Flags") && has_type("TG_Argument")) guard = "texture argument signature";
        if ((member == "ScriptStruct" || member == "Type") && has_type("InstancedStruct")) guard = "instanced type identity";
        if (value.kind != ValueKind::Container) {
            const auto operation = replay && replay->prune ? "prune" : replay && replay->records ? "record" : "value";
            if (replay) {
                const auto it = field.paths.find({path, signature, operation});
                if (it == field.paths.end() || it->second.source != source || it->second.object != index ||
                    it->second.property != ordinal || it->second.value != id) return;
            }
            auto& row = observe({path, signature, operation});
            if (row.status == "guarded" && row.reason == "transient reference cache" && object_id(original, value)) {
                ++row.refused;
                row.status.clear();
                row.last_attempt.clear();
            }
            if (!pending(row)) return;
            if (replay && !replay->imported && !replay->soft_receipt && !row.target.empty() && !row.existing_object()) {
                if (kind == "SoftObjectProperty" || (kind == "StructProperty" && type.size() > 1 && type[1].name == "SoftObjectPath"))
                    return with_soft(row, {path, signature, operation});
                return with_import(row, {path, signature, operation});
            }
            if (replay && replay->prune) {
                if (!parent && pruning_root()) {
                    use_receipt = true;
                    return verify(row, original, true);
                }
                const bool field_path = member == "Owner" && tags.contains(parent) && tags.at(parent).signature == "FieldPathProperty";
                const auto tag_id = field_path ? parent : current, record_id = field_path ? outer : parent;
                const bool empty_pin = member == "BoundObjectPinName" && current == event_fields().pin &&
                                       value.kind == ValueKind::String && original.str(u32(value.payload)) == "None";
                if (!record_id || (!field_path && !empty_pin && (!tags.contains(current) || tags.at(current).signature != "ObjectProperty")) ||
                    (!empty_pin && object_id(original, value))) return record(row, "unavailable", "not an empty nested reference");
                auto m = original;
                auto& c = m.containers[u32(m.values[record_id].payload)];
                auto first = m.chld.begin() + c.entries_off, end = first + c.entries_cnt;
                const auto entry = std::find_if(first, end, [&](u32 e) { return m.value_of_entry(e) == tag_id; });
                if (entry == end || (!field_path && m.format_ref(m.entries[*entry].head) != member)) return record(row, "failed", "wrong cache entry");
                std::move(entry + 1, end, entry);
                --c.entries_cnt;
                use_receipt = true;
                return verify(row, m, true);
            }
            if (replay && replay->records) {
                auto m = original;
                use_receipt = false;
                permutation = {};
                remap_format = false;
                const auto why = replace_record(m, parent, outer, member);
                if (!why.empty()) return record(row, "unavailable", why);
                row.effect = target_effect(m, root_value(original), root_value(m));
                if (row.effect.empty()) return record(row, "unavailable", "target unchanged by record edit");
                if (!linked_guards(m, parent, member)) return record(row, "failed", "incomplete linked record accepted");
                const auto script = sibling(parent, "ScriptStruct"), type_name = sibling(parent, "Type");
                if (replay->imported && script && type_name) {
                    if (m.values[script].kind != ValueKind::Int || std::bit_cast<i64>(m.values[script].payload) != replay->imported ||
                        m.values[type_name].kind != ValueKind::String || m.str(u32(m.values[type_name].payload)) != row.target)
                        return record(row, "unavailable", "instance did not use the prepared type");
                } else if (replay->imported && p.name == "RowStructPathName") {
                    const auto package = sibling(parent, "PackageName"), asset = sibling(parent, "AssetName");
                    if (!package || !asset || std::string(m.str(u32(m.values[package].payload))) + '.' +
                        std::string(m.str(u32(m.values[asset].payload))) != row.target)
                        return record(row, "failed", "row struct path did not reference supplied type");
                } else if (replay->imported && member == "MemberGuid") {
                    const auto ref = sibling(parent, "MemberParent");
                    if (!ref || m.values[ref].kind != ValueKind::Int || std::bit_cast<i64>(m.values[ref].payload) != replay->imported)
                        return record(row, "failed", "delegate did not reference the supplied Blueprint class");
                } else if (replay->imported && !(p.name == "Argument" && replay->local_receipt) &&
                           std::ranges::none_of(m.values, [&](const auto& v) { return object_id(m, v) == replay->imported; }))
                    return record(row, "unavailable", "record did not use the prepared reference");
                return verify(row, m, keyed || remap_format || replay->curve || event_record() || p.name == "bHasStaticPermutationResource" || (!replay->imported && null_slots()) ||
                              p.type_display.starts_with("StructProperty(HitResult") ||
                              permutation == "notify-swap" || (replay->local_receipt && (p.name == "Notifies" || p.name == "Bindings" || p.name == "Argument")) ||
                              (p.name == "AvailableViewModels" && (member == "Resolver" || member == "CreationType")) ||
                              path.ends_with(".Arguments[].Name") || (p.name == "Argument" && member == "Flags") ||
                               p.name == "AreaClass" || p.name == "BodySetup" || p.name == "SkeletalBodySetups" || p.name == "BoundsBodies" ||
                              p.name == "RowStruct" || p.name == "RowStructPathName" ||
                              p.name == "BlueprintCreatedComponents" || p.name == "InstanceComponents" ||
                              ((member == "Object" || member == "Function") && kind.ends_with("DelegateProperty") && !use_receipt) ||
                              (p.type_display == "StructProperty(NiagaraUserRedirectionParameterStore)" &&
                               (member == "Name" || member == "Struct" || member == "Enum")) ||
                              (p.name == "SystemCompiledData" && member == "Enum" && use_receipt) ||
                              (member == "Offset" && path.ends_with(".SortedParameterOffsets[].Offset")) ||
                              ((member == "ScriptStruct" || member == "Type") && has_type("InstancedStruct")));
            }
            if (!guard.empty()) return record(row, "protected", guard);
            Model scalar;
            const auto target = scalar.clone_value_from(original, id);
            use_receipt = false;
            auto why = change(scalar, target, type, member, id == root_value(original), parent, outer, path, signature, keyed, row);
            if (why == "transient reference cache") {
                const auto object = parse_value(field_detail::object_ref(pkg, i32(index + 1)));
                auto m = original;
                const auto replacement = m.clone_value_from(object, root_value(object));
                m.values[id] = m.values[replacement];
                return verify(row, m, false, true, why);
            }
            if (!why.empty()) return record(row, "unavailable", why);
            if (replay && replay->imported && object_id(scalar, scalar.values[target]) != replay->imported)
                return record(row, "unavailable", "field did not use the prepared reference");
            if (replay && replay->soft_receipt && (scalar.values[target].kind != ValueKind::String ||
                scalar.str(u32(scalar.values[target].payload)) != row.target))
                return record(row, "failed", "field did not use the prepared soft path");
            auto m = original;
            const auto replacement = m.clone_value_from(scalar, target);
            m.values[id] = m.values[replacement];
            row.effect = target_effect(m, id, id);
            if (row.effect.empty()) return record(row, "unavailable", "target unchanged by value edit");
            return verify(row, m, keyed);
        }
        const auto cid = static_cast<u32>(value.payload);
        const bool list = original.containers[cid].kind == ContainerKind::Bracket;
        const auto items = original.container_entries(cid);
        if (items.empty()) {
            if (!replay) record(observe({path, signature, "empty"}), "unavailable", "empty projection");
            return;
        }
        auto child_signature = signature;
        std::array<PropertyTypeNode, 2> legacy;
        if (element != elements.end()) legacy = {PropertyTypeNode{"StructProperty", 1}, PropertyTypeNode{element->second, 0}};
        if (kind == "StructProperty" && type.size() > 1 && type[1].name == "InstancedStruct") {
            for (auto entry : items) if (original.ref_simple_name(original.entries[entry].head) == "Type") {
                const auto& tag = original.values[original.value_of_entry(entry)];
                if (tag.kind == ValueKind::String) child_signature += " / " + std::string(original.str(static_cast<u32>(tag.payload)));
            }
        }
        for (auto entry : items) {
            const auto child = original.value_of_entry(entry);
            const auto head = original.entries[entry].head;
            const auto key = head ? original.format_ref(head) : std::string{};
            auto part = key;
            auto child_guard = guard;
            auto sig = child_signature;
            Types sub;
            std::array<PropertyTypeNode, 4> selector_type;
            bool key_edit = keyed;
            if (auto it = tags.find(child); it != tags.end()) {
                const auto& t = it->second;
                part = t.name;
                sig += " / " + t.signature;
                if (t.guard == "opaque value" || t.guard == "skipped value") {
                    current = child;
                    if (!replay) record(observe({path + '.' + part, sig, "opaque"}), "protected", t.guard);
                    continue;
                }
                if (!t.guard.empty()) child_guard = t.guard;
                sub = t.type;
            } else if (kind == "StructProperty" && type.size() > 1 && field_detail::is_pcg_selector(type[1].name) &&
                       (key == "Selection" || key == "ExtraProperty")) {
                const bool selection = key == "Selection";
                selector_type = {PropertyTypeNode{"EnumProperty", 2}, {selection ? "EPCGAttributePropertySelection" : "EPCGExtraProperties", 1},
                                 {"/Script/PCG", 0}, {selection ? "IntProperty" : "ByteProperty", 0}};
                sub = selector_type;
            } else if (kind.ends_with("DelegateProperty")) {
                sub = type;
            } else if ((kind == "ArrayProperty" && list) || (kind == "OptionalProperty" && key == "Value")) {
                sub = element == elements.end() ? type.subspan(1) : Types(legacy);
            } else if (kind == "MapProperty" || kind == "SetProperty") {
                if (key == "Replace") child_guard = "replacement marker";
                size_t split = 1;
                for (i32 n = 1; n > 0 && split < type.size();) n += type[split++].inner_count - 1;
                if (key == "key" || (list && (kind == "SetProperty" || path.ends_with(".Removed")))) {
                    key_edit = true;
                    sub = type.subspan(1, split - 1);
                } else if (key == "val") sub = type.subspan(split);
                else sub = type;
            } else if (kind == "TextProperty" && key == "History") {
                child_guard = "text identity";
            } else if (kind == "TextProperty" && (key == "Format" || key == "Arguments" || key == "Text" || list)) {
                sub = type;
            }
            walk(child, path + (list ? "[]" : '.' + part), sig, sub, key, child_guard, key_edit, id, parent);
        }
    }

    static std::string inserted(std::string_view kind) {
        if (kind == "NameProperty") return "\"None_103041\"";
        if (kind == "StrProperty") return "\"Added\"";
        if (kind == "BoolProperty") return "true";
        if (kind == "FloatProperty" || kind == "DoubleProperty") return "1.5";
        if (kind == "Int8Property" || kind == "Int16Property" || kind == "IntProperty" || kind == "Int64Property" ||
            kind == "UInt16Property" || kind == "UInt32Property" || kind == "UInt64Property") return "113";
        return {};
    }

    void operations(u32 root) {
        current = root;
        const auto& t = p.type_nodes;
        const auto& kind = t.front().name;
        const auto cid = u32(original.values[root].payload);
        const auto items = original.container_entries(cid);
        if (kind.ends_with("DelegateProperty") && kind != "DelegateProperty") {
            auto& row = observe({{}, {}, "binding-count"});
            if (pending(row)) verify(row, parse_value(items.empty() ? "[{ Object = null, Function = \"None\" }]" : "[]"), false, true);
            return;
        }
        if (t.size() < 2) return;
        const auto key = inserted(t[1].name);
        if (kind == "OptionalProperty") {
            auto& row = observe({{}, {}, items.empty() ? "set" : "unset"});
            if (!pending(row)) return;
            if (items.empty() && key.empty() && t[1].name != "ArrayProperty") return record(row, "unavailable", "no optional value");
            const auto next = items.empty() ? "{ Value = " + (key.empty() ? "[]" : key) + " }" : "{}";
            return verify(row, parse_value(next), true, key.empty());
        }
        const bool map = kind == "MapProperty", keyed = map || kind == "SetProperty";
        if ((!keyed && kind != "ArrayProperty") || original.containers[cid].kind != ContainerKind::Bracket ||
            t.size() != (map ? 3 : 2) || key.empty() || (map && inserted(t[2].name).empty())) return;
        auto& add = observe({{}, {}, "insert"});
        if (pending(add)) {
            const auto entry = map ? "{ key = " + key + ", val = " + inserted(t[2].name) + " }" : key;
            verify(add, parse_value(p.vsl_value.substr(0, p.vsl_value.size() - 1) + (items.empty() ? "" : ", ") + entry + ']'), true);
        }
        if (items.empty()) return;
        auto& remove = observe({{}, {}, "remove"});
        if (pending(remove)) {
            auto m = original;
            --m.containers[cid].entries_cnt;
            verify(remove, m, true);
        }
        if (keyed) {
            auto& duplicate = observe({{}, {}, "duplicate"});
            if (pending(duplicate)) {
                auto m = original;
                m.containers[cid].entries_off = u32(m.chld.size());
                ++m.containers[cid].entries_cnt;
                m.chld.insert(m.chld.end(), items.begin(), items.end());
                m.chld.push_back(items.front());
                verify(duplicate, m, true, true);
            }
        }
        if (items.size() < 2) return;
        auto& reorder = observe({{}, {}, "reorder"});
        if (!pending(reorder)) return;
        const auto first = hash_entry(original, items.front());
        for (size_t i = 1; i < items.size(); ++i) {
            if (hash_entry(original, items[i]) == first) continue;
            auto m = original;
            const auto pos = m.containers[cid].entries_off;
            std::swap(m.chld[pos], m.chld[pos + i]);
            return verify(reorder, m, keyed);
        }
        record(reorder, "unavailable", "identical elements");
    }

    void run() {
        ++field.count;
        std::string guard = protected_reason(p);
        if (p.name == "AreaClass" && asset_object_path(pkg, pkg.exports[index].class_index) == "/Script/NavigationSystem.NavCollision")
            guard = "navigation area must match native payload";
        if (p.name.empty()) guard = "unaddressable field name";
        if (p.opaque_value || (p.flags & 0x20)) return record(observe({{}, {}, "opaque"}), "protected", guard);
        if (!p.vsl_value.starts_with('{') && !p.vsl_value.starts_with('[')) {
            auto it = field.paths.find({{}, {}, "value"});
            if (it != field.paths.end() && it->second.status == "verified") { ++it->second.seen; return; }
        }
        original = parse_value(p.vsl_value);
        const auto root = root_value(original);
        if (original.values[root].kind == ValueKind::Container) {
            const field_detail::TagVisitor collect{[&](u32 id, const TaggedProperty& t, bool decoded) {
                auto reason = protected_reason(t);
                if (!decoded && reason.empty()) reason = "opaque value";
                tags.emplace(id, Tag{path_component(t), type_signature(t), std::move(reason), t.type_nodes});
            }, [&](u32 id, std::string_view name) { elements.emplace(id, name); },
               [&](u32 id, const BootstrapProperty* decl) { references.emplace(id, decl); }};
            std::string error;
            std::vector<u8> encoded;
            const auto& owner = pkg.exports[index];
            const auto* prop = field_detail::property_declaration(pkg, owner, p.name, p.array_index);
            if (!field_detail::encode_edit_value(pkg, p, original, root, encoded, error, false, &collect, {&owner, prop}) || encoded != p.raw_value)
                throw std::runtime_error("original field encoding: " + p.name + " " + error);
        }
        walk(root, {}, {}, p.reflected_type.empty() ? p.type_nodes : p.reflected_type, {}, guard);
        use_receipt = false;
        if (!replay && guard.empty() && original.values[root].kind == ValueKind::Container) operations(root);
    }
};

struct PathAudit {
    std::map<FieldKey, FieldPaths> fields;
    std::unique_ptr<AssetReplay> replay;

    void load(std::istream& input, const CodecRegistry& codecs, bool fields_only) {
        replay = std::make_unique<AssetReplay>(codecs);
        replay->fields_only = fields_only;
        std::string line, error;
        while (std::getline(input, line)) {
            json::Value row;
            if (!json::parse(line, row, error)) throw std::runtime_error(error);
            auto text = [&](std::string_view key) -> const std::string& {
                const auto* v = row.get(key);
                if (!v || v->kind != json::Value::Kind::String) throw std::runtime_error("missing path key");
                return v->s;
            };
            if (text("kind") != "Path" || (!fields_only && text("status") != "verified")) continue;
            const auto& operation = text("operation");
            if (operation != "value" && operation != "record" && operation != "prune") continue;
            if (!fields.empty() && (replay->records != (operation == "record") || replay->prune != (operation == "prune")))
                throw std::runtime_error("mixed witness operations");
            replay->records = operation == "record";
            replay->prune = operation == "prune";
            auto number = [&](std::string_view key) -> size_t {
                const auto* v = row.get(key);
                if (v && v->kind == json::Value::Kind::UInt && v->u <= UINT32_MAX) return size_t(v->u);
                if (v && v->kind == json::Value::Kind::Int && v->i >= 0 && v->i <= UINT32_MAX) return size_t(v->i);
                throw std::runtime_error("invalid witness index");
            };
            auto& field = fields[{text("class"), text("field"), text("type")}];
            const auto& signature = text("signature");
            if (signature != text("type") && !signature.starts_with(text("type") + " / "))
                throw std::runtime_error("incorrect field signature");
            auto& evidence = field.paths[{text("member"), signature.substr(text("type").size()), operation}];
            if (!evidence.source.empty()) throw std::runtime_error("duplicate field witness");
            evidence.source = text("source");
            evidence.object = number("export");
            evidence.property = number("ordinal");
            evidence.value = u32(number("value"));
            if (!fields_only && row.get("result_digest")) {
                evidence.expected_digest = text("result_digest");
                if (!evidence.expected_digest.empty() && (evidence.expected_digest.size() != 64 ||
                    evidence.expected_digest.find_first_not_of("0123456789abcdef") != std::string::npos))
                    throw std::runtime_error("invalid field witness digest");
            }
            if (row.get("target")) evidence.target = text("target");
            if (row.get("target_source")) evidence.target_source = text("target_source");
            if (evidence.existing_object() && (operation != "value" || !evidence.target_source.empty()))
                throw std::runtime_error("existing reference needs one value without imports");
            if (!evidence.target_source.empty()) {
                if (evidence.target.empty() || evidence.target_source == evidence.source) throw std::runtime_error("invalid reference witness");
                replay->targets.try_emplace(evidence.target_source);
            }
            if (row.get("curve_source")) evidence.curve_source = text("curve_source");
            if (!evidence.curve_source.empty()) {
                if (!replay->records || evidence.target_source.empty() || evidence.curve_source == evidence.source ||
                    evidence.curve_source == evidence.target_source) throw std::runtime_error("invalid atlas witness");
                replay->targets.try_emplace(evidence.curve_source);
            }
            replay->selected[evidence.source].emplace(evidence.object, evidence.property);
        }
        if (!input.eof() || fields.empty()) throw std::runtime_error("missing field witnesses");
    }

    void inspect(const PackageData& pkg, Bytes bytes, const PackageReadOptions& opts, const std::string& source,
                 const std::string& owner, size_t index, const TaggedPropertyBlock& block, Counts& issues) {
        std::vector<std::pair<size_t, FieldPaths*>> entries;
        auto run = [&](size_t n, FieldPaths& field, Counts& failures) {
            FieldProbe probe{pkg, bytes, opts, source, index, n, block, block.props[n], failures, field, {}, {}, {}};
            probe.replay = replay.get();
            probe.run();
        };
        const bool large = !replay && bytes.size() > 1'048'576 && block.props.size() >= 64;
        size_t added = 0;
        for (size_t n = 0; n < block.props.size(); ++n) {
            if (replay && !replay->selected.at(source).contains({index, n})) continue;
            const auto& p = block.props[n];
            auto& field = fields[{owner, path_component(p), type_signature(p)}];
            if (!large) run(n, field, issues);
            else {
                entries.emplace_back(n, &field);
                added += !field.count;
            }
        }
        if (added < 32) {
            for (auto [n, field] : entries) run(n, *field, issues);
            if (replay) replay->flush(opts, pkg, bytes, index, block, issues);
            return;
        }
        constexpr size_t workers = 8;
        std::map<FieldPaths*, size_t> assigned;
        std::vector<std::vector<std::pair<size_t, FieldPaths*>>> groups(workers);
        for (const auto& entry : entries) {
            const auto group = assigned.try_emplace(entry.second, assigned.size() % workers).first->second;
            groups[group].push_back(entry);
        }
        std::vector<std::future<Counts>> jobs;
        for (size_t i = 0; i < workers; ++i) {
            jobs.push_back(std::async(std::launch::async, [&, i] {
                Counts failures;
                for (auto [n, field] : groups[i]) run(n, *field, failures);
                return failures;
            }));
        }
        for (auto& job : jobs) for (auto& [name, n] : job.get()) issues[name] += n;
    }

    void report() const {
        using J = json::Value;
        for (const auto& [key, f] : fields) {
            for (const auto& [path, row] : f.paths) {
                if (replay && (row.seen != 1 || row.status.empty() || (row.attempts != 1 && (!replay->fields_only ||
                    (row.status != "unavailable" && row.status != "protected")))))
                    throw std::runtime_error("missing witness: " + row.source + ":" + key.name + path.path);
                std::cout << json::dump(J::object({{"kind", J::string(replay && !replay->fields_only ? "AssetPath" : "Path")}, {"class", J::string(key.owner)},
                    {"field", J::string(key.name)}, {"type", J::string(key.type)}, {"count", J::uinteger(f.count)},
                    {"member", J::string(path.path)}, {"signature", J::string(key.type + path.signature)},
                    {"operation", J::string(path.operation)}, {"seen", J::uinteger(row.seen)}, {"attempts", J::uinteger(row.attempts)},
                    {"refused", J::uinteger(row.refused)}, {"status", J::string(row.status)}, {"reason", J::string(row.reason)},
                    {"source", J::string(row.source)}, {"export", J::uinteger(row.object)}, {"ordinal", J::uinteger(row.property)},
                    {"value", J::uinteger(row.value)}, {"batch", J::uinteger(row.batch)},
                    {"effect", J::string(row.effect)}, {"preparation", J::string(row.preparation)},
                    {"structural", J::boolean(row.structural)}, {"receipt", J::boolean(row.receipt)},
                    {"names_added", J::uinteger(row.names_added)}, {"relocated", J::boolean(row.relocated)},
                    {"result_digest", J::string(row.result_digest)},
                    {"target", J::string(row.target)}, {"target_source", J::string(row.target_source)},
                    {"curve_source", J::string(row.curve_source)}})) << '\n';
            }
        }
    }
};

}
