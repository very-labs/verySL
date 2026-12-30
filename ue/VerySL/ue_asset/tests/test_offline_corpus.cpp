#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/asset_kind.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl/ext/ue_asset/mesh_codec.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/payload_index.hpp"
#include "vsl/ext/ue_asset/texture_codec.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/json/json.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"
#include "../src/package/asset_imports.hpp"
#include "../src/package/asset_view.hpp"
#include "offline_mutation.hpp"
#include "offline_paths.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace vsl;
using namespace vsl::ext::ue_asset;
using J = json::Value;
using Bytes = std::span<const u8>;
using Counts = std::map<std::string, u64>;

void check_imports(const Model& source, const Model& full) {
    auto qualified = source;
    detail::asset::Imports::qualify(qualified);
    const auto entries = source.scope_entries(), expected = full.scope_entries();
    if (entries.size() != expected.size()) throw std::runtime_error("using changed object count");
    if (!std::ranges::is_sorted(source.root_entries, {}, [&](u32 id) {
            const auto& head = source.refs[source.entries[id].head];
            return source.str(source.parts[source.chld[head.parts_off]].name);
        })) throw std::runtime_error("unsorted asset objects");
    std::set<std::string> packages;
    std::string previous;
    for (const auto& use : source.usings) {
        const auto& ref = source.refs[use.ref];
        std::string raw;
        for (u32 i = 0; i < ref.parts_cnt; ++i) {
            raw += '/';
            raw += source.str(source.parts[source.chld[ref.parts_off + i]].name);
        }
        if (raw <= previous) throw std::runtime_error("unsorted or duplicate asset using");
        previous = std::move(raw);
        packages.insert(source.format_ref(use.ref));
    }
    std::set<std::string> used;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto before = full.entry_references(expected[i].entry_id), after = source.entry_references(entries[i].entry_id);
        if (before.size() != after.size()) throw std::runtime_error("using changed reference count");
        for (std::size_t j = 0; j < before.size(); ++j) {
            const auto id = after[j].ref_id, old = before[j].ref_id;
            if (after[j].role == RefRole::Head) continue;
            const auto actual = source.format_ref(id), original = full.format_ref(old);
            if (actual != original) {
                const auto suffix = '.' + actual;
                if (full.refs[old].scope != RefScope::Abs || source.refs[id].scope != RefScope::None || !original.ends_with(suffix))
                    throw std::runtime_error("invalid short reference: " + original + " -> " + actual);
                used.insert(original.substr(0, original.size() - suffix.size()));
            }
            if (qualified.format_ref(id) != original)
                throw std::runtime_error("misbound using: " + original + " -> " + qualified.format_ref(id));
        }
    }
    if (packages.size() != source.usings.size() || used != packages) throw std::runtime_error("unexpected using list");
}

struct Tail {
    u64 empty = 0, guid = 0, unknown = 0, rejected = 0, decoded = 0, limited = 0, preserved = 0, encoded = 0;
    void add(J& row) const {
        row.set("empty", J::uinteger(empty));
        row.set("guid", J::uinteger(guid));
        row.set("unknown", J::uinteger(unknown));
        row.set("rejected", J::uinteger(rejected));
        row.set("decoded", J::uinteger(decoded));
        row.set("limited", J::uinteger(limited));
        row.set("preserved", J::uinteger(preserved));
        row.set("encoded", J::uinteger(encoded));
    }
};

struct Type {
    Tail tail;
    offline::Stats mutations;
    std::map<std::string, size_t> sampled_signatures;
    u64 exports = 0, tags = 0, special = 0, partial = 0, unread = 0, opaque = 0, props = 0;
    u64 bool_try = 0, bool_ok = 0, str_try = 0, str_ok = 0, str_blocked = 0, nested = 0, reflected = 0;
    std::string target;
    J result() const {
        auto row = J::object({{"exports", J::uinteger(exports)}, {"tags", J::uinteger(tags)},
            {"special", J::uinteger(special)}, {"partial", J::uinteger(partial)}, {"unread", J::uinteger(unread)},
            {"props", J::uinteger(props)}, {"opaque", J::uinteger(opaque)}, {"target", J::string(target)},
            {"nested", J::uinteger(nested)}, {"reflected", J::uinteger(reflected)}, {"str_blocked", J::uinteger(str_blocked)},
            {"bool_try", J::uinteger(bool_try)}, {"bool_ok", J::uinteger(bool_ok)},
            {"str_try", J::uinteger(str_try)}, {"str_ok", J::uinteger(str_ok)}});
        tail.add(row);
        mutations.add(row);
        return row;
    }
};

struct Field {
    offline::Stats mutations;
    u64 total = 0, opaque = 0, nested = 0, fixed = 0, attempted = 0, exact = 0, reflected = 0, skipped = 0;
    J result() const {
        auto row = J::object({{"total", J::uinteger(total)}, {"opaque", J::uinteger(opaque)},
            {"nested", J::uinteger(nested)}, {"fixed", J::uinteger(fixed)},
            {"reflected", J::uinteger(reflected)}, {"skipped", J::uinteger(skipped)},
            {"attempted", J::uinteger(attempted)}, {"exact", J::uinteger(exact)}});
        mutations.add(row);
        return row;
    }
};

struct Probe {
    Type* type;
    size_t property;
    std::string name, value;
};

struct Batch {
    bool strings;
    std::vector<ExportRewrite> edits;
    std::vector<Probe> probes;
    void add(const PackageData& pkg, size_t index, const TaggedPropertyBlock& block, Type& type, Counts& issues) {
        if (strings && type.str_try >= 3) return;
        for (size_t n = 0; n < block.props.size(); ++n) {
            const auto& p = block.props[n];
            if (p.type_display != (strings ? "StrProperty" : "BoolProperty") || p.opaque_value ||
                (p.flags & 0x20) || p.is_layout_selector() || !p.reflected_type.empty() || p.name.find('.') != p.name.npos) continue;
            const std::string value = strings ? (p.raw_value.size() == encode_fstring_bytes("Offline test 123").size() ?
                                                 "\"Longer test\"" : "\"Offline test 123\"")
                                              : p.bool_val ? "false" : "true";
            const auto parsed = text::parse_text("V = " + value);
            const auto& m = parsed.model;
            FieldEdit field{p.name, p.array_index, p.type_display, m, m.value_of_entry(m.root_entries.front())};
            ExportRewrite edit;
            std::string error;
            ++(strings ? type.str_try : type.bool_try);
            if (!prepare_field_edit(pkg, index, field, edit, error) || edit.bytes == pkg.exports[index].raw_tail ||
                (strings && edit.bytes.size() == pkg.exports[index].raw_tail.size())) {
                ++issues["prepare " + p.type_display]; return;
            }
            edits.push_back(std::move(edit));
            probes.push_back({&type, n, p.name, value});
            return;
        }
    }

    void run(Bytes bytes, const PackageData& pkg, Counts& totals, Counts& issues, const PackageReadOptions& opts,
             std::set<size_t>& passed) const {
        if (edits.empty()) return;
        std::string error;
        std::vector<u8> output;
        PackageData fresh;
        if (!rewrite_ue_uasset_exports(bytes, edits, output, error, opts)) {
            if (strings && error.starts_with("cannot relocate absolute or unrecognized") && output.empty()) {
                for (const auto& probe : probes) ++probe.type->str_blocked;
                ++totals["str_blocked_packages"]; return;
            }
            ++issues["package: " + error]; return;
        }
        if (!read_ue_uasset(output, fresh, error, opts) || fresh.exports.size() != pkg.exports.size()) {
            ++issues["package: " + error]; return;
        }
        std::vector<ExportRewrite> reverse;
        reverse.reserve(edits.size());
        size_t next = 0;
        for (size_t i = 0; i < pkg.exports.size(); ++i) {
            const auto& before = pkg.exports[i];
            const auto& after = fresh.exports[i];
            if (next == edits.size() || edits[next].export_index != i) {
                if (before.raw_tail != after.raw_tail) throw std::runtime_error("changed bystander export");
                continue;
            }
            const auto& probe = probes[next];
            TaggedPropertyBlock a, b;
            Bytes at, bt;
            if (after.raw_tail != edits[next].bytes || !read_export_properties(pkg, before, before.raw_tail, a, at, error) ||
                !read_export_properties(fresh, after, after.raw_tail, b, bt, error) || !std::ranges::equal(at, bt) ||
                b.props.size() != a.props.size() || probe.property >= b.props.size() ||
                b.props[probe.property].name != probe.name || b.props[probe.property].vsl_value != probe.value)
                throw std::runtime_error("field edit or its native tail did not survive");
            const auto& old = a.props[probe.property];
            const auto& now = b.props[probe.property];
            const auto sa = Bytes(before.raw_tail).first(before.raw_tail.size() - at.size()).last(a.bytes_consumed);
            const auto sb = Bytes(after.raw_tail).first(after.raw_tail.size() - bt.size()).last(b.bytes_consumed);
            if (!std::ranges::equal(sa.first(old.tag_offset), sb.first(now.tag_offset)) ||
                !std::ranges::equal(sa.subspan(old.total_end_offset), sb.subspan(now.total_end_offset)))
                throw std::runtime_error("changed neighboring tag bytes");
            const auto parsed = text::parse_text("V = " + old.vsl_value);
            const auto& m = parsed.model;
            if (parsed.diags.has_errors() || m.root_entries.size() != 1 ||
                !prepare_field_edit(fresh, i, {old.name, old.array_index, old.type_display, m, m.value_of_entry(m.root_entries.front())},
                                    reverse.emplace_back(), error)) throw std::runtime_error("reverse field: " + error);
            ++(strings ? probe.type->str_ok : probe.type->bool_ok);
            passed.insert(i);
            ++next;
        }
        if (next != edits.size()) throw std::runtime_error("missing edit");
        ++totals[strings ? "str_packages" : "bool_packages"];
        std::vector<u8> restored;
        if (!rewrite_ue_uasset_exports(output, reverse, restored, error, opts)) ++issues["reverse package: " + error];
        else if (std::ranges::equal(bytes, restored)) ++totals[strings ? "str_restored_packages" : "bool_restored_packages"];
        else ++issues[strings ? "string reverse package bytes" : "boolean reverse package bytes"];
    }
};

struct Corpus {
    const CodecRegistry& codecs;
    const NativeLayoutRegistry& native;
    PackageReadOptions opts;
    std::set<std::string> projected;
    std::map<std::string, Type> classes;
    std::map<std::string, Tail> layouts;
    std::map<std::pair<std::string, std::string>, Field> fields;
    Counts totals, issues;
    bool asset_view = false;
    bool all_views = false;
    std::unique_ptr<offline::PathAudit> audit;

    explicit Corpus(const UeAssetExtension& extension) : codecs(extension.codecs()), native(extension.layouts()) {
        opts.reflection = std::make_shared<const BootstrapRegistry>(extension.reflection());
    }

    void inventory() {
        auto collect = [&](const auto& self, const BootstrapProperty& prop) -> void {
            fields.try_emplace({"Property", prop.kind});
            if (prop.key) self(self, *prop.key);
            if (prop.value) self(self, *prop.value);
            if (prop.element) self(self, *prop.element);
        };
        for (const auto* t : opts.reflection->types()) {
            for (const auto& f : t->fields) collect(collect, f);
            for (const auto& f : t->parameters) collect(collect, f);
            for (const auto& fn : t->functions) for (const auto& p : fn.parameters) collect(collect, p);
            const auto size = native.byte_size(t->path);
            if (!size) continue;
            if (size > 1'048'576) throw std::runtime_error("layout exceeds probe size");
            std::vector<u8> data(size), encoded;
            for (size_t i = 0; i < size; ++i) data[i] = u8((i * 37) % 124 + 1);
            std::string text, error;
            if (!native.decode(t->path, data, text, error) || !native.encode(t->path, text, encoded, error) ||
                data != encoded || !native.rewrite(t->path, data, text, encoded, error) || data != encoded)
                throw std::runtime_error("non-reversible native layout " + t->path + ": " + error);
            ++totals["synthetic_layouts"];
        }
        if (totals["synthetic_layouts"] != native.size()) throw std::runtime_error("missing reflected layout type");
    }

    void layout(const PackageData& pkg, size_t index, const TaggedPropertyBlock& block, const TaggedProperty& p) {
        const auto& t = p.type_nodes;
        if (t.size() != 3 || !(p.flags & 8) || p.is_legacy_tag || t[2].name != "/Script/CoreUObject") return;
        const auto path = t[2].name + "." + t[1].name;
        if (!native.byte_size(path) || native.byte_size(path) != p.raw_value.size()) return;
        auto& row = fields[{"NativeStruct", path}];
        ++row.total;
        if (row.attempted >= 10 || p.name.find('.') != p.name.npos) return;
        ++row.attempted;
        std::vector<u8> encoded;
        std::string text, error;
        ExportRewrite edit;
        if (native.decode(path, p.raw_value, text, error) && native.encode(path, text, encoded, error) && encoded == p.raw_value) {
            auto parsed = vsl::text::parse_text("V = " + text);
            const auto& m = parsed.model;
            if (!parsed.diags.has_errors() && m.root_entries.size() == 1) {
                const bool unique = std::ranges::count_if(block.props, [&](const auto& other) {
                    return other.name == p.name && other.array_index == p.array_index;
                }) == 1;
                const bool accepted = prepare_field_edit(pkg, index, {p.name, p.array_index, "StructProperty", m,
                    m.value_of_entry(m.root_entries.front()), &native}, edit, error);
                if (unique && accepted && edit.bytes == pkg.exports[index].raw_tail) {
                    ++row.exact; ++totals["layout_field_ok"]; return;
                }
                if (!unique && !accepted && error.starts_with("ambiguous property")) {
                    ++row.exact; ++totals["layout_field_ambiguous"]; return;
                }
            }
        }
        ++issues["layout: " + path + ": " + error];
    }

    void field(const PackageData& pkg, size_t index, const TaggedPropertyBlock& block, const TaggedProperty& p) {
        const auto& k = p.type_nodes.at(0).name;
        std::array<Field*, 3> rows{&fields[{"Property", k}], nullptr, nullptr};
        if (k == "StructProperty" && p.type_nodes.size() > 1) {
            rows[1] = &fields[{"StructName", p.type_nodes[1].name}];
            rows[2] = &fields[{"StructSignature", p.type_display}];
            layout(pkg, index, block, p);
        }
        if (k == "MapProperty" || k == "SetProperty" || k == "ArrayProperty" || k == "OptionalProperty")
            rows[1] = &fields[{"Container", p.type_display}];
        for (auto* row : rows) {
            if (!row) continue;
            ++row->total;
            row->opaque += p.opaque_value;
            row->nested += p.has_opaque_children;
            row->reflected += !p.reflected_type.empty();
            row->skipped += (p.flags & 0x20) != 0;
            row->fixed += p.is_in_place_patchable;
            if (row->attempted >= 10 || p.opaque_value || (p.flags & 0x20) || p.vsl_value.size() > 1'048'576) continue;
            ++row->attempted;
            const auto parsed = text::parse_text("V = " + p.vsl_value);
            const auto& m = parsed.model;
            std::vector<u8> encoded;
            std::string error;
            const auto label = "field: " + p.type_display + ": ";
            if (parsed.diags.has_errors() || m.root_entries.size() != 1) ++issues[label + "parse"];
            else if (!encode_field_value(pkg, p, m, m.value_of_entry(m.root_entries.front()), encoded, error)) ++issues[label + error];
            else if (k == "BoolProperty" ? encoded.size() == 1 && encoded[0] == p.bool_val : encoded == p.raw_value) ++row->exact;
            else {
                const auto d = std::ranges::mismatch(p.raw_value, encoded);
                ++issues[label + "byte " + std::to_string(d.in1 - p.raw_value.begin()) + " " +
                    (d.in1 == p.raw_value.end() ? "end" : std::to_string(*d.in1)) + "->" +
                    (d.in2 == encoded.end() ? "end" : std::to_string(*d.in2))];
            }
        }
    }

    void sample(offline::Batch& batch, const PackageData& pkg, size_t index, const TaggedPropertyBlock& block, Type& type) {
        if (batch.sampled >= 32) return;
        size_t chosen = block.props.size();
        std::pair<int, u64> best{4, 0};
        offline::Rows selected;
        for (size_t n = 0; n < block.props.size(); ++n) {
            const auto& p = block.props[n];
            if (!offline::eligible(p) || !offline::candidate(p.type_nodes)) continue;
            const auto& k = p.type_nodes[0].name;
            offline::Rows rows{{&type.mutations, &fields.at({"Property", k}).mutations}};
            auto* signature = rows.rows[1];
            if (k == "StructProperty" && p.type_nodes.size() > 1) {
                rows.rows[2] = &fields.at({"StructName", p.type_nodes[1].name}).mutations;
                signature = rows.rows[3] = &fields.at({"StructSignature", p.type_display}).mutations;
            } else if (k == "MapProperty" || k == "OptionalProperty" || k == "ArrayProperty") {
                signature = rows.rows[2] = &fields.at({"Container", p.type_display}).mutations;
            }
            if (type.mutations.sampled >= 12 && signature->sampled >= 6) continue;
            if (type.sampled_signatures[p.type_display] >= 3) continue;
            const bool priority = k == "OptionalProperty" || p.type_display.find("MovieScene") != p.type_display.npos ||
                                  p.type_display.find("InstancedStruct") != p.type_display.npos ||
                                  p.type_display.find("PCGAttributeProperty") != p.type_display.npos;
            const std::pair<int, u64> score{priority ? 0 : signature->sampled < 6 ? 1 : 2, signature->sampled};
            if (score >= best || std::ranges::count_if(block.props, [&](const auto& q) {
                    return p.name == q.name && p.array_index == q.array_index;
                }) != 1) continue;
            best = score;
            chosen = n;
            selected = rows;
        }
        if (chosen == block.props.size()) return;
        ++type.sampled_signatures[block.props[chosen].type_display];
        batch.add(pkg, index, block, chosen, selected, issues);
    }

    void tail(const PackageData& pkg, const ExportEntry& exp, Bytes bytes, Type& type) {
        Model m;
        const auto r = codecs.read_export_tail(pkg, exp, bytes, &m);
        using Status = TailReadResult::Status;
        if (!r.schema.empty()) type.target = r.target;
        switch (r.status) {
        case Status::Empty: ++type.tail.empty; return;
        case Status::GuidOnly: ++type.tail.guid; return;
        case Status::Unregistered: ++type.tail.unknown; return;
        case Status::Rejected:
            ++type.tail.rejected; ++layouts[r.target].rejected; ++issues["decode: " + r.target + ": " + r.error]; return;
        case Status::Decoded: break;
        }
        auto& target = layouts[r.target];
        ++type.tail.decoded; ++target.decoded;
        if (r.fields_vsl.find("ReadOnlyPartial = true") != std::string::npos ||
            r.fields_vsl.find("ReadOnlySummary = true") != std::string::npos ||
            r.fields_vsl.find("OpaqueBytes = ") != std::string::npos) { ++type.tail.limited; ++target.limited; }
        const auto* spec = codecs.find_for_class(r.target);
        if (!spec || (spec->object_guid_prefix && !skip_object_guid(bytes))) throw std::runtime_error("bad decoded prefix");
        const auto ctx = r.context(pkg, exp);
        auto standalone = ctx;
        standalone.current_export = nullptr;
        std::vector<u8> encoded;
        std::string error;
        if (!codecs.rewrite_tail(r.target, bytes, m, ctx, encoded, error) || !std::ranges::equal(bytes, encoded))
            throw std::runtime_error("lossy unmodified tail: " + r.target + ": " + error);
        ++type.tail.preserved; ++target.preserved;
        encoded.clear();
        Model verify;
        if (codecs.encode_tail(r.target, m, standalone, encoded, error) && std::ranges::equal(bytes, encoded) &&
            codecs.decode_tail(r.target, encoded, ctx, verify, error) && m.structural_equals(verify)) {
            ++type.tail.encoded; ++target.encoded;
        } else if (error.starts_with("no standalone encoder for '")) ++totals["no_encoder"];
        else ++issues["encode: " + r.target + ": " + (error.empty() ? "bytes/model mismatch" : error)];
    }

    void payloads(const fs::path& file, Bytes bytes, const PackageData& pkg) {
        if (bytes.size() < 20) return;
        u64 tag;
        std::memcpy(&tag, bytes.data() + bytes.size() - 20, 8);
        if (tag != 0x29BFCA045138DE76ull) return;
        AssetPayloadIndex index;
        std::string error;
        if (!build_payload_index_from_file(file.string(), index, error) || index.trailer.payloads.size() != pkg.payload_ids.size()) {
            ++issues["payload index: " + error]; return;
        }
        ++totals["trailer_packages"];
        if (!pkg.payload_ids.empty()) {
            const auto tables = binary(export_package_tables(pkg, "/test/offline", false));
            if (tables.data_refs.size() != pkg.payload_ids.size() + 1) throw std::runtime_error("payload count mismatch");
            for (size_t i = 0; i < pkg.payload_ids.size(); ++i) {
                if (tables.str(tables.data_refs[i + 1].locator) != pkg.payload_ids[i].substr(0, 16))
                    throw std::runtime_error("payload locator mismatch");
            }
            ++totals["payload_binary_packages"];
            totals["payload_binary_refs"] += pkg.payload_ids.size();
        }
        for (size_t i = 0; i < pkg.payload_ids.size(); ++i) {
            const auto& id = pkg.payload_ids[i];
            const auto& rec = index.trailer.payloads[i];
            ResolvedPayload resolved;
            if (rec.id_hex != id) throw std::runtime_error("file and memory trailer indexes differ");
            if (rec.access_mode) {
                if (resolve_payload(index, id, resolved, error)) throw std::runtime_error("external payload resolved locally");
                ++totals["external_payloads"]; continue;
            }
            if (!resolve_payload(index, id, resolved, error) || !read_payload_header(file.string(), resolved, error)) {
                ++issues["payload header: " + error]; continue;
            }
            ++totals["payload_headers"];
            const auto header = bytes.subspan(resolved.file_offset, 64);
            const auto prefix = bytes.first(index.trailer.trailer_offset);
            std::vector<u8> result{42};
            std::string changed = "unchanged";
            if (!std::ranges::search(prefix, header.subspan(32, 20)).empty()) {
                const std::array<u8, 3> probe{19, 21, 23};
                if (replace_trailer_payload(bytes, id, probe, result, changed, error, opts) ||
                    !error.starts_with("payload id is referenced") || result != std::vector<u8>{42} || changed != "unchanged")
                    ++issues["referenced id guard: " + error];
                else ++totals["payload_id_blocked"];
            }
            if (resolved.compression) continue;
            if (!replace_trailer_payload(bytes, id, bytes.subspan(resolved.file_offset + 64, resolved.raw_size),
                                         result, changed, error, opts) || changed != id || !std::ranges::equal(result, bytes))
                ++issues["identical payload replay: " + error];
            else ++totals["uncompressed_replayed"];
        }
    }

    Model reparse(const Model& source) const {
        const auto printed = text::print_model(source);
        auto parsed = text::parse_text(printed);
        if (parsed.diags.has_errors() || !source.structural_equals(parsed.model) || text::print_model(parsed.model) != printed)
            throw std::runtime_error("asset text roundtrip mismatch");
        return std::move(parsed.model);
    }

    Model binary(const Model& source) const {
        const auto bytes = wire::encode(source, true);
        const auto view = wire::VslbView::open_verified(bytes);
        auto decoded = wire::decode(bytes, {.max_nodes = ValidateLimits::offline_max_nodes});
        if (view.model_hash() != hash_model(decoded) || !source.structural_equals(decoded) || wire::encode(decoded, true) != bytes)
            throw std::runtime_error("asset VSLB roundtrip mismatch");
        return decoded;
    }

    void rebuild(const std::vector<u8>& bytes, const Model& model, std::string_view path, bool read_only) const {
        std::vector<u8> result{42};
        std::string error;
        const bool ok = rewrite_ue_edit_model(bytes, path, model, result, error, &codecs, opts);
        if (read_only) {
            if (ok || !error.starts_with("missing or mismatched SourceBlake3") || result != std::vector<u8>{42})
                throw std::runtime_error("read-only view guard: " + error);
        } else if (!ok || bytes != result) throw std::runtime_error("rebuilt package mismatch: " + error);
    }

    void check_view(const std::vector<u8>& bytes, const Model& source, std::string_view path, bool read_only) const {
        if (!source.package_ref) throw std::runtime_error("missing package declaration");
        rebuild(bytes, reparse(source), path, read_only);
        rebuild(bytes, binary(source), path, read_only);
    }

    void physical(const std::vector<u8>& bytes, const PackageData& pkg) {
        constexpr auto path = "/test/offline";
        check_view(bytes, export_package_tables(pkg, path, true, &codecs), path, true);
        ++totals["package_ok"];
        for (auto view : {PackageEditView::Fields, PackageEditView::Raw}) {
            Model model;
            std::string error;
            SerializationContext context;
            context.keep_exports = false;
            if (!export_ue_edit_model(bytes, path, view, model, error, &codecs, opts, &context))
                throw std::runtime_error("package projection: " + error);
            check_view(bytes, model, path, false);
            ++totals[view == PackageEditView::Fields ? "fields_ok" : "raw_ok"];
        }
    }

    bool resolved(const std::vector<u8>& bytes, const Model& source, const PackageData& pkg,
                  const fs::path& file, std::string& error) {
        ResolvedAsset result;
        if (!resolve_asset(source, {}, result, error)) return false;
        Model qualified;
        ResolvedAsset expected;
        if (!detail::project_asset(pkg, {}, package_blake3(bytes), &codecs, qualified, error, nullptr, nullptr, true, detail::AssetNames::Qualified) ||
            !resolve_asset(qualified, {}, expected, error)) return false;
        try {
            check_imports(source, qualified);
            check_imports(result.model, expected.model);
        } catch (const std::runtime_error& e) {
            error = e.what();
            return false;
        }
        std::ranges::sort(expected.diagnostics);
        std::ranges::sort(result.diagnostics);
        if (result.diagnostics != expected.diagnostics || result.inherited_from != expected.inherited_from) {
            for (const auto& message : expected.diagnostics) std::cerr << file << ": expected: " << message << '\n';
            for (const auto& message : result.diagnostics) std::cerr << file << ": actual: " << message << '\n';
            error = "using changed inheritance or diagnostics";
            return false;
        }
        detail::asset::Imports imports;
        imports.include(pkg);
        imports.shorten(expected.model, pkg.reflection.get());
        if (!expected.model.structural_equals(result.model)) {
            const auto a = text::print_model(expected.model), b = text::print_model(result.model);
            const auto start = std::ranges::mismatch(a, b).in1 - a.begin();
            std::cerr << file << ": expected: " << a.substr(start, 80) << "; actual: " << b.substr(start, 80) << '\n';
            error = "using changed resolved asset";
            return false;
        }
        if (result.model.package_mounts_cnt) { error = "resolved asset retained source metadata"; return false; }
        check_view(bytes, result.model, {}, true);
        if (!result.diagnostics.empty()) {
            ++totals["resolved_with_diagnostics"];
            std::set<std::string> reasons;
            for (const auto& message : result.diagnostics) {
                const auto split = message.find(": ");
                auto reason = split == message.npos ? message : message.substr(split + 2);
                if (reason.starts_with("unresolved asset ")) reason = "unresolved asset";
                if (reason.starts_with("unresolved object ")) reason = "unresolved object";
                if (reasons.insert(reason).second && reason != "unresolved asset")
                    std::cerr << file << ": warning: " << message << '\n';
            }
            for (const auto& reason : reasons) ++totals["resolved: " + reason];
        }
        ++totals["resolved_ok"];
        return true;
    }

    void roundtrip(const std::vector<u8>& bytes, const PackageData& pkg, const fs::path& file) {
        const bool large = bytes.size() > 1'048'576 || pkg.exports.size() > 2000;
        if (large && !all_views) { ++totals["skipped_large"]; return; }
        AssetKind kind = AssetKind::Generic;
        for (const auto& entry : pkg.exports) {
            if (entry.outer_index || (entry.object_flags & 0x10u)) continue;
            kind = asset_kind(pkg, entry);
            if (kind != AssetKind::Generic) break;
        }
        std::string error;
        Model m;
        ++totals["view_try"];
        SerializationContext context;
        context.keep_exports = false;
        if (export_ue_edit_model(bytes, {}, PackageEditView::Asset, m, error, &codecs, opts, &context)) {
            if (!m.package_ref || m.root_entries.empty() != pkg.exports.empty())
                throw std::runtime_error("asset projection does not match the export table");
            if (!context.diagnostics.empty()) {
                ++totals["view_with_diagnostics"];
                std::cerr << file << ": warning: " << context.diagnostics.front() << '\n';
            }
            const auto parsed = reparse(m);
            rebuild(bytes, parsed, {}, false);
            ++totals["text_ok"];
            rebuild(bytes, binary(m), {}, false);
            ++totals["binary_ok"];
            if (!lower_asset_inheritance(parsed, m, error)) error = "asset inheritance: " + error;
            else if (!resolved(bytes, parsed, pkg, file, error)) error = "asset values: " + error;
            else {
                if (large) ++totals["large_ok"];
                ++totals["view_ok"];
                ++totals[std::string(asset_kind_name(kind))];
                return;
            }
        }
        if (error.empty()) error = "rebuilt package mismatch";
        ++issues[error];
        std::cerr << file << ": " << error << '\n';
    }

    static std::vector<u8> read_package(const fs::path& file) {
        std::ifstream input(file, std::ios::binary | std::ios::ate);
        if (!input || input.tellg() <= 0) throw std::runtime_error("cannot read asset");
        std::vector<u8> bytes(static_cast<size_t>(input.tellg()));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            throw std::runtime_error("short asset read");
        return bytes;
    }

    void asset(const fs::path& file, const fs::path& root, size_t root_id = 0) {
        if (asset_view && !all_views && fs::file_size(file) > 1'048'576) { ++totals["skipped_large"]; return; }
        const auto relative = file.lexically_relative(root).replace_extension().generic_u8string();
        const std::string key(relative.begin(), relative.end());
        const auto source = audit ? std::to_string(root_id) + '/' + key + file.extension().string() : std::string{};
        if (audit && audit->replay && !audit->replay->selected.contains(source)) return;
        auto bytes = read_package(file);
        PackageData pkg;
        std::string error;
        ++totals[file.extension().string()];
        if (!read_ue_uasset(bytes, pkg, error, opts)) { ++issues["read: " + error]; ++totals["unread"]; return; }
        if (asset_view) {
            try {
                roundtrip(bytes, pkg, file);
                if (all_views) physical(bytes, pkg);
            } catch (const std::runtime_error& e) {
                ++issues[e.what()];
                std::cerr << file << ": " << e.what() << '\n';
            }
            return;
        }
        if (!audit) payloads(file, bytes, pkg);
        RealPackageLayout layout;
        if (!inspect_writable_package_layout(bytes, layout, error, opts)) ++issues["write preflight: " + error];
        else {
            ++totals["layout_checked"];
            totals["saved_hash_checked"] += layout.has_saved_hash;
        }
        const bool legacy = !layout.has_trailer && layout.payload_toc_offset > 0;
        const bool absolute_legacy = legacy && layout.bulk_data_start_offset - layout.payload_toc_offset > 8;
        if (legacy) ++totals["legacy_toc_packages"];
        Batch booleans{false, {}, {}}, strings{true, {}, {}};
        offline::Batch mutations;
        std::map<i32, decltype(classes)::iterator> cache;
        bool project = false, absolute_texture = false, absolute_mesh = false;
        const bool small = bytes.size() <= 1'048'576 && pkg.exports.size() <= 2000;
        for (size_t i = 0; i < pkg.exports.size(); ++i) {
            const auto& e = pkg.exports[i];
            if (audit && audit->replay) {
                const auto& selected = audit->replay->selected.at(source);
                auto it = selected.lower_bound({i, 0});
                if (it == selected.end() || it->first != i) continue;
            }
            auto [slot, inserted] = cache.try_emplace(e.class_index);
            if (inserted) {
                auto name = asset_object_path(pkg, e.class_index);
                if (e.class_index > 0 && size_t(e.class_index) <= pkg.exports.size())
                    name = "local:" + (audit ? source : key) + ":" + pkg.exports[e.class_index - 1].object_name;
                if (name.empty()) name = "<unresolved>";
                slot->second = classes.try_emplace(name).first;
            }
            auto& [owner, type] = *slot->second;
            auto* item = &type;
            ++item->exports;
            TaggedPropertyBlock block;
            Bytes remaining;
            if (!read_export_properties(pkg, e, e.raw_tail, block, remaining, error)) {
                SpecialExport special;
                if (read_special_export(pkg, e, e.raw_tail, special, error)) {
                    ++(special.complete ? item->special : item->partial);
                    if (small && projected.insert(asset_object_path(pkg, e.class_index)).second) project = true;
                }
                else { ++item->unread; if (audit) ++issues["unread export"]; }
                continue;
            }
            ++item->tags;
            if (audit) {
                item->props += block.props.size();
                audit->inspect(pkg, bytes, opts, source, owner, i, block, issues);
                continue;
            }
            for (const auto& p : block.props) {
                ++item->props;
                item->opaque += p.opaque_value;
                item->nested += p.has_opaque_children;
                item->reflected += !p.reflected_type.empty();
                field(pkg, i, block, p);
            }
            tail(pkg, e, remaining, *item);
            if (small && !item->target.empty() && projected.insert(item->target).second) project = true;
            if ((item->target.starts_with("/Script/Engine.Texture") || item->target == "/Script/Engine.VolumeTexture") &&
                skip_object_guid(remaining) && remaining.size() == 64 &&
                !texture_tail_allows_relocation(remaining, TailReadResult{}.context(pkg, e))) absolute_texture = true;
            if ((item->target == "/Script/Engine.StaticMeshDescriptionBulkData" ||
                 item->target == "/Script/Engine.SkeletalMeshDescriptionBulkData") && skip_object_guid(remaining) &&
                !mesh_tail_allows_relocation(item->target, remaining, TailReadResult{}.context(pkg, e))) {
                ++totals["mesh_blocked_exports"];
                absolute_mesh = true;
            }
            booleans.add(pkg, i, block, *item, issues);
            strings.add(pkg, i, block, *item, issues);
            if (bytes.size() <= 4'194'304 && pkg.exports.size() <= 2000) sample(mutations, pkg, i, block, *item);
        }
        if (audit) return;
        std::set<size_t> passed;
        booleans.run(bytes, pkg, totals, issues, opts, passed);
        strings.run(bytes, pkg, totals, issues, opts, passed);
        mutations.run(bytes, pkg, totals, issues, opts, passed);
        totals["edited_packages"] += !passed.empty();
        totals["edited_exports"] += passed.size();
        if (absolute_texture || absolute_mesh || absolute_legacy) {
            std::vector<u8> result{42};
            std::vector<i32> indices{-7};
            const std::array<std::string, 1> extra{"OfflineRelocationProbe"};
            if (append_ue_uasset_names(bytes, extra, result, indices, error, opts) || !error.starts_with("cannot relocate absolute or unrecognized") ||
                result != std::vector<u8>{42} || indices != std::vector<i32>{-7}) throw std::runtime_error("unsafe name insertion: " + error);
            ExportRewrite growth{0, pkg.exports.front().raw_tail};
            growth.bytes.push_back(0);
            if (rewrite_ue_uasset_exports(bytes, std::span(&growth, 1), result, error, opts) ||
                !error.starts_with("cannot relocate absolute or unrecognized") || result != std::vector<u8>{42})
                throw std::runtime_error("unsafe export growth");
            if (set_ue_uasset_custom_version(bytes, "VerySL", kVerySLDirtyResavePackage, result, error, opts) ||
                !error.starts_with("cannot relocate absolute or unrecognized") || result != std::vector<u8>{42})
                throw std::runtime_error("unsafe version insertion");
            ++totals["relocation_blocked_packages"];
            if (absolute_texture) ++totals["texture_blocked_packages"];
            if (absolute_mesh) ++totals["mesh_blocked_packages"];
            if (absolute_legacy) ++totals["legacy_toc_blocked_packages"];
        }
        if (project) {
            ++totals["view_try"];
            Model m;
            if (!export_ue_edit_model(bytes, "/test/offline", PackageEditView::Fields, m, error, &codecs, opts)) {
                ++issues["view: " + error]; return;
            }
            check_view(bytes, m, "/test/offline", false);
            ++totals["view_ok"];
        }
    }

    void report() const {
        auto print = [](std::string kind, const std::string& key, J row) {
            row.set("kind", J::string(std::move(kind)));
            row.set("key", J::string(key));
            std::cout << json::dump(row) << '\n';
        };
        if (audit) {
            audit->report();
            if (!audit->replay) {
                for (const auto& [key, t] : classes) print("Class", key, J::object({
                    {"exports", J::uinteger(t.exports)}, {"tags", J::uinteger(t.tags)}, {"props", J::uinteger(t.props)},
                    {"special", J::uinteger(t.special)}, {"partial", J::uinteger(t.partial)}, {"unread", J::uinteger(t.unread)}}));
                for (const auto& row : fields) print(row.first.first, row.first.second, J::object());
            }
            std::cerr << classes.size() << " classes, " << audit->fields.size() << " field paths, ";
        } else if (asset_view) {
            const auto count = [&](const char* key) { return totals.contains(key) ? totals.at(key) : 0; };
            std::cerr << count("view_ok") << '/' << count("view_try") << " assets, " << count("skipped_large") << " skipped, ";
        } else {
            for (const auto* t : opts.reflection->types()) {
                print("Reflection", t->path, J::object({{"category", J::string(t->kind)},
                    {"width", J::uinteger(native.byte_size(t->path))}, {"members", J::uinteger(t->fields.size())}}));
            }
            for (const auto& key : codecs.registered_classes()) {
                const auto* spec = codecs.find_for_class(key);
                print("Registered", key, J::object({{"exact", J::boolean(spec->exact_class_only)}}));
            }
            for (const auto& [key, t] : classes) print("Class", key, t.result());
            for (const auto& [key, t] : layouts) { J row = J::object(); t.add(row); print("Layout", key, std::move(row)); }
            for (const auto& [key, f] : fields) print(key.first, key.second, f.result());
            std::cerr << classes.size() << " classes, " << fields.size() << " field keys, ";
        }
        for (const auto& [key, n] : totals) print("Total", key, J::object({{"count", J::uinteger(n)}}));
        for (const auto& [key, n] : issues) print("Issue", key, J::object({{"count", J::uinteger(n)}}));
        std::cerr << issues.size() << " issue groups\n";
    }
};
}

int main(int argc, char** argv) try {
    BootstrapLayers layers;
    if (argc > 1) layers.engine.emplace_back(argv[1]);
    while (argc > 3 && std::string_view(argv[2]) == "--project-bootstrap") {
        layers.project_overrides.emplace_back(argv[3]);
        argv += 2;
        argc -= 2;
    }
    const bool asset_view = argc > 2 && std::string_view(argv[2]) == "--asset-view";
    const bool selected = argc > 2 && std::string_view(argv[2]) == "--field-witnesses";
    const bool solo = argc > 2 && std::string_view(argv[2]) == "--asset-paths-solo";
    const bool replay = selected || solo || (argc > 2 && std::string_view(argv[2]) == "--asset-paths");
    const bool audit = replay || (argc > 2 && std::string_view(argv[2]) == "--field-paths");
    const bool all_views = asset_view && argc > 3 && std::string_view(argv[3]) == "--all";
    const int first = all_views || replay ? 4 : (asset_view || audit) ? 3 : 2;
    if (argc <= first) {
        std::cerr << "usage: test_offline_corpus <bootstrap> [--project-bootstrap <enum.vsl> ...] [--asset-view [--all] | --field-paths | --field-witnesses <jsonl> | --asset-paths <jsonl> | --asset-paths-solo <jsonl>] <asset-root>...\n"; return 2;
    }
    const std::string profiles = VSL_UE_EXT_DIR "/profiles";
    UeAssetExtension extension(profiles);
    CodecDirectories dirs;
    dirs.additions.push_back(profiles + "/built-in/serialization/codecs");
    std::string error;
    if (!extension.load_files(layers, error) || !extension.codecs().load_directories(dirs, error))
        throw std::runtime_error(error);
    if (!asset_view && !replay) register_graph_pin_codec(extension.codecs(), {}, PinDefaults::Verbatim);
    Corpus corpus(extension);
    corpus.asset_view = asset_view;
    corpus.all_views = all_views;
    if (audit) corpus.audit = std::make_unique<offline::PathAudit>();
    if (replay) {
        std::ifstream input{fs::path(argv[3])};
        corpus.audit->load(input, corpus.codecs, selected);
        corpus.audit->replay->solo = solo;
    } else if (!corpus.asset_view) corpus.inventory();
    std::set<fs::path> visited;
    struct Sample { std::uintmax_t size; size_t root; fs::path file; };
    std::vector<Sample> samples;
    std::vector<fs::path> roots;
    for (int i = first; i < argc; ++i) {
        const fs::path root = fs::canonical(argv[i]);
        roots.push_back(root);
        std::vector<fs::path> paths;
        for (const auto& f : fs::recursive_directory_iterator(root)) {
            const auto ext = f.path().extension();
            if ((ext == ".uasset" || ext == ".umap") && f.is_regular_file()) paths.push_back(f.path());
        }
        std::sort(paths.begin(), paths.end());
        for (const auto& path : paths) {
            if (!visited.emplace(path).second) throw std::runtime_error("overlapping asset roots");
            if (replay && !corpus.audit->replay->targets.empty() && !fs::is_symlink(path)) {
                auto& targets = corpus.audit->replay->targets;
                const auto relative = path.lexically_relative(root).generic_u8string();
                const auto it = targets.find(std::to_string(roots.size()) + '/' + std::string(relative.begin(), relative.end()));
                if (it != targets.end()) it->second = Corpus::read_package(path);
            }
            if (audit) samples.push_back({fs::file_size(path), roots.size(), path});
            else corpus.asset(path, root);
        }
    }
    if (audit) {
        if (replay) for (const auto& [name, b] : corpus.audit->replay->targets)
            if (b.empty()) throw std::runtime_error("missing reference witness: " + name);
        corpus.totals["roots"] = roots.size();
        std::ranges::stable_sort(samples, {}, &Sample::size);
        size_t count = 0;
        for (const auto& sample : samples) {
            corpus.asset(sample.file, roots[sample.root - 1], sample.root);
            ++count;
            if (!replay && count % (sample.size > 8'388'608 ? 10 : 1000) == 0)
                std::cerr << count << '/' << samples.size() << " packages, " << corpus.audit->fields.size() << " fields\n";
        }
    }
    corpus.report();
    return visited.empty() || !corpus.issues.empty() || !std::cout ? 1 : 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n'; return 1;
}
