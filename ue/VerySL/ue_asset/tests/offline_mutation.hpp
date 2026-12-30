#pragma once

#include "../src/package/field_codec.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/json/json.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace offline {
using namespace vsl;
using namespace vsl::ext::ue_asset;
using Counts = std::map<std::string, u64>;
using Bytes = std::span<const u8>;
using Types = std::span<const PropertyTypeNode>;

struct Stats {
    u64 sampled = 0, unsupported = 0, attempted = 0, blocked = 0, verified = 0, restored = 0, failed = 0;
    void add(json::Value& row) const {
        row.set("sampled", json::Value::uinteger(sampled));
        row.set("unsupported", json::Value::uinteger(unsupported));
        row.set("mut_try", json::Value::uinteger(attempted));
        row.set("mut_blocked", json::Value::uinteger(blocked));
        row.set("mut_ok", json::Value::uinteger(verified));
        row.set("mut_restored", json::Value::uinteger(restored));
        row.set("mut_failed", json::Value::uinteger(failed));
    }
};

struct Rows {
    std::array<Stats*, 4> rows{};
    void increment(u64 Stats::*field) const {
        for (auto* row : rows) if (row) ++(row->*field);
    }
};

inline bool eligible(const TaggedProperty& p) {
    return !p.opaque_value && !p.has_opaque_children && !p.is_layout_selector() && p.reflected_type.empty() &&
           !(p.flags & 0x20) && p.array_index >= 0 && !p.name.empty() && p.name.find('.') == p.name.npos &&
           !p.type_nodes.empty() && p.vsl_value.size() <= 32768;
}

inline bool numeric(std::string_view kind) {
    return kind == "Int8Property" || kind == "Int16Property" || kind == "IntProperty" || kind == "Int64Property" ||
           kind == "UInt16Property" || kind == "UInt32Property" || kind == "UInt64Property" || kind == "ByteProperty" ||
           kind == "FloatProperty" || kind == "DoubleProperty";
}

inline bool candidate(Types t) {
    if (t.empty()) return false;
    const auto& kind = t[0].name;
    return (numeric(kind) && !t[0].inner_count) || kind == "NameProperty" || kind == "TextProperty" ||
           kind == "StructProperty" || kind == "OptionalProperty" || kind == "MapProperty" || kind == "ArrayProperty";
}

struct Leaf {
    const PackageData& pkg;
    Model& m;
    Bytes raw;

    u32 child(u32 id, std::string_view key) const {
        if (!id || m.values[id].kind != ValueKind::Container) return 0;
        for (auto entry : m.container_entries(static_cast<u32>(m.values[id].payload))) {
            const auto head = m.entries[entry].head;
            if (head ? m.format_ref(head) == key : key.empty()) return m.value_of_entry(entry);
        }
        return 0;
    }

    bool number(u32 id) {
        if (!id) return false;
        auto& v = m.values[id];
        if (v.kind == ValueKind::Int) v.payload = v.payload == 1 ? 2 : 1;
        else if (v.kind == ValueKind::Float && std::bit_cast<double>(v.payload) != 0.0)
            v.payload = std::bit_cast<u64>(std::bit_cast<double>(v.payload) == 1.5 ? 2.5 : 1.5);
        else return false;
        return true;
    }

    bool name(u32 id) {
        if (!id || m.values[id].kind != ValueKind::String) return false;
        const auto old = m.str(static_cast<u32>(m.values[id].payload));
        if (std::ranges::count(pkg.names, old) != 1) return false;
        const auto split = old.rfind('_');
        if (split != old.npos && old.find_first_not_of("0123456789", split + 1) == old.npos) return false;
        for (const auto& next : pkg.names) {
            if (next.empty() || next == old || next == "None" || next.size() > 64 ||
                next.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") != next.npos) continue;
            m.values[id].payload = m.intern_string(next);
            return true;
        }
        return false;
    }

    bool string(u32 id, bool grow = false) {
        if (!id || m.values[id].kind != ValueKind::String) return false;
        std::string value(m.str(static_cast<u32>(m.values[id].payload)));
        const auto i = value.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
        if (i == value.npos || std::ranges::search(raw, encode_fstring_bytes(value)).empty()) return false;
        if (grow) value += " test";
        else value[i] = value[i] == 'Z' ? 'Y' : 'Z';
        m.values[id].payload = m.intern_string(value);
        return true;
    }

    bool structure(u32 id, std::string_view type) {
        if (type == "InstancedStruct") {
            const auto tag = child(id, "Type"), fields = child(id, "Fields");
            if (!tag || !fields || m.values[tag].kind != ValueKind::String) return false;
            const auto path = m.str(static_cast<u32>(m.values[tag].payload));
            const auto flag = path == "/Script/MeshPartitionEditor.StaticMeshTransformer" ? child(fields, "bApplyMeshSkirt") :
                              path == "/Script/DaySequence.SunPositionSequence" ? child(fields, "bIsDaylightSavings") : 0;
            if (!flag || m.values[flag].kind != ValueKind::Ref) return false;
            const auto old = m.format_ref(static_cast<u32>(m.values[flag].payload));
            if (old != "true" && old != "false") return false;
            PartRec part;
            part.name = m.intern_string(old == "true" ? "false" : "true");
            const auto [offset, count] = m.push_chld({m.add_part(part)});
            m.values[flag].payload = m.add_ref({RefScope::None, offset, count});
            return true;
        }
        if (type == "MovieSceneFloatChannel" || type == "MovieSceneDoubleChannel") {
            const auto keys = child(id, "Keys");
            if (!keys || m.values[keys].kind != ValueKind::Container) return false;
            size_t count = 0;
            for (auto e : m.container_entries(static_cast<u32>(m.values[keys].payload))) {
                if (++count > 8) break;
                if (number(child(m.value_of_entry(e), "Value"))) return true;
            }
            const auto has = child(id, "HasDefaultValue");
            return has && m.values[has].kind == ValueKind::Ref && m.format_ref(static_cast<u32>(m.values[has].payload)) == "true" &&
                   number(child(id, "DefaultValue"));
        }
        if (type == "MovieSceneFrameRange") {
            const auto lower = child(id, "LowerType"), value = child(id, "LowerValue");
            if (!lower || m.values[lower].payload == 2 || !value || m.values[value].kind != ValueKind::Int ||
                std::bit_cast<i64>(m.values[value].payload) <= -2147483647) return false;
            --m.values[value].payload;
            return true;
        }
        if (type.starts_with("PCGAttributeProperty") && type.ends_with("Selector"))
            return name(child(id, "AttributeName")) || name(child(id, "DomainName")) || name(child(id, "PropertyName")) ||
                   string(child(child(id, "ExtraNames"), {}));
        if (type == "RichCurveKey") return number(child(id, "Value"));
        if (type == "Color" || type == "LinearColor")
            return number(child(id, "R")) || number(child(id, "G")) || number(child(id, "B")) || number(child(id, "A"));
        if (type == "Rotator" || type == "Rotator3d" || type == "Rotator3f")
            return number(child(id, "Pitch")) || number(child(id, "Yaw")) || number(child(id, "Roll"));
        if (type == "IntPoint" || type == "IntVector" || type == "Vector" || type == "Vector2D" ||
            type == "Vector2f" || type == "Vector2d" || type == "Vector3d" || type == "Vector3f" ||
            type == "Vector4" || type == "Vector4d" || type == "Vector4f")
            return number(child(id, "X")) || number(child(id, "Y")) || number(child(id, "Z")) || number(child(id, "W"));
        return false;
    }

    bool change(u32 id, Types t) {
        if (!id || t.empty()) return false;
        const auto& kind = t[0].name;
        if (kind == "UInt64Property" && m.values[id].kind == ValueKind::String) {
            const auto old = m.str(static_cast<u32>(m.values[id].payload));
            m.values[id].payload = m.intern_string(old == "9223372036854775808" ? "9223372036854775809" : "9223372036854775808");
            return true;
        }
        if (numeric(kind) && !t[0].inner_count) return number(id);
        if (kind == "NameProperty") return name(id);
        if (kind == "TextProperty") return string(child(id, "Source"), true) || string(child(id, "Invariant"), true);
        if (kind == "StrProperty") return string(id);
        if (kind == "StructProperty" && t.size() >= 2) return structure(id, t[1].name);
        if (kind == "OptionalProperty") return change(child(id, "Value"), t.subspan(1));
        const bool map = kind == "MapProperty";
        if (!map && kind != "ArrayProperty") return false;
        t = t.subspan(1);
        if (map) {
            int pending = 1;
            while (pending > 0 && !t.empty()) {
                pending += t.front().inner_count - 1;
                t = t.subspan(1);
            }
            if (auto list = child(id, "Entries")) id = list;
        }
        if (m.values[id].kind != ValueKind::Container) return false;
        size_t count = 0;
        for (auto e : m.container_entries(static_cast<u32>(m.values[id].payload))) {
            if (++count > 8) break;
            const auto item = m.value_of_entry(e);
            if (change(map ? child(item, "val") : item, t)) return true;
        }
        return false;
    }

    bool tagged(u32 id, const TaggedProperty& p) {
        if (p.type_nodes.front().name != "StructProperty" || (p.flags & 8) || p.is_legacy_tag ||
            field_detail::protected_struct(p.type_nodes) || p.type_nodes.size() != 3 ||
            p.type_nodes[2].name == "/Script/CoreUObject") return false;
        TaggedPropertyBlock nested;
        std::string error;
        if (!decode_struct_fields(pkg, p.raw_value, nested, error) || nested.bytes_consumed != p.raw_value.size()) return false;
        const auto keys = nested.projected_keys();
        for (size_t i = 0; i < nested.props.size(); ++i) {
            const auto& q = nested.props[i];
            if (eligible(q) && numeric(q.type_nodes[0].name) && !q.type_nodes[0].inner_count &&
                change(child(id, keys[i]), q.type_nodes)) return true;
        }
        return false;
    }
};

struct Sample {
    Rows rows;
    size_t property;
    Model expected;
};

struct Batch {
    size_t sampled = 0;
    std::vector<Sample> samples;
    std::vector<ExportRewrite> edits;

    static bool prepare(const PackageData& pkg, size_t index, const TaggedProperty& p, const Model& m,
                        ExportRewrite& edit, std::string& error) {
        return prepare_field_edit(pkg, index, {p.name, p.array_index, p.type_nodes.front().name, m,
                                  m.value_of_entry(m.root_entries.front())}, edit, error);
    }

    void add(const PackageData& pkg, size_t index, const TaggedPropertyBlock& block, size_t n, Rows rows, Counts& issues) {
        const auto& p = block.props[n];
        ++sampled;
        rows.increment(&Stats::sampled);
        auto parsed = text::parse_text("V = " + p.vsl_value);
        auto& m = parsed.model;
        if (parsed.diags.has_errors() || m.root_entries.size() != 1) {
            rows.increment(&Stats::failed);
            ++issues["mutation parse: " + p.type_display];
            return;
        }
        Leaf leaf{pkg, m, p.raw_value};
        const auto id = m.value_of_entry(m.root_entries.front());
        if (!leaf.change(id, p.type_nodes) && !leaf.tagged(id, p)) {
            rows.increment(&Stats::unsupported);
            return;
        }
        rows.increment(&Stats::attempted);
        ExportRewrite edit;
        std::string error;
        if (!prepare(pkg, index, p, m, edit, error) || edit.export_index != index || edit.bytes == pkg.exports[index].raw_tail) {
            rows.increment(&Stats::failed);
            ++issues["mutation prepare: " + p.type_display + ": " + error];
            return;
        }
        edits.push_back(std::move(edit));
        samples.push_back({rows, n, std::move(m)});
    }

    static bool verify(const PackageData& base, const PackageData& fresh, const Sample& sample,
                       const ExportRewrite& edit, ExportRewrite& undo, std::string& error) {
        const auto index = edit.export_index;
        const auto& before = base.exports[index];
        const auto& after = fresh.exports[index];
        TaggedPropertyBlock a, b;
        Bytes at, bt;
        if (after.raw_tail != edit.bytes || !read_export_properties(base, before, before.raw_tail, a, at, error) ||
            !read_export_properties(fresh, after, after.raw_tail, b, bt, error) || !std::ranges::equal(at, bt) ||
            b.props.size() != a.props.size() || sample.property >= b.props.size()) return false;
        const auto& p = a.props[sample.property];
        const auto& q = b.props[sample.property];
        const auto left = before.raw_tail.size() - at.size() - a.bytes_consumed;
        const auto right = after.raw_tail.size() - bt.size() - b.bytes_consumed;
        const Bytes old(before.raw_tail), now(after.raw_tail);
        if (p.name != q.name || p.type_display != q.type_display || p.array_index != q.array_index || q.opaque_value ||
            q.has_opaque_children || !q.reflected_type.empty() || !p.has_size_field || !q.has_size_field ||
            p.size_field_offset + 4 > p.value_offset || q.size_field_offset + 4 > q.value_offset ||
            p.raw_value == q.raw_value || !std::ranges::equal(old.first(left + p.size_field_offset), now.first(right + q.size_field_offset)) ||
            !std::ranges::equal(old.subspan(left + p.size_field_offset + 4, p.value_offset - p.size_field_offset - 4),
                                now.subspan(right + q.size_field_offset + 4, q.value_offset - q.size_field_offset - 4)) ||
            !std::ranges::equal(old.subspan(left + p.value_offset + p.value_size), now.subspan(right + q.value_offset + q.value_size))) return false;
        auto actual = text::parse_text("V = " + q.vsl_value);
        auto original = text::parse_text("V = " + p.vsl_value);
        if (actual.diags.has_errors() || original.diags.has_errors() || !actual.model.structural_equals(sample.expected) ||
            actual.model.structural_equals(original.model)) { error = "new value mismatch: " + p.type_display; return false; }
        return prepare(fresh, index, q, original.model, undo, error) && undo.export_index == index && undo.bytes == before.raw_tail;
    }

    void run(Bytes bytes, const PackageData& pkg, Counts& totals, Counts& issues, const PackageReadOptions& opts,
             std::set<size_t>& passed) const {
        if (edits.empty()) return;
        auto mark = [&](u64 Stats::*field) { for (const auto& sample : samples) sample.rows.increment(field); };
        std::string error;
        auto fail = [&](std::string stage) {
            mark(&Stats::failed);
            ++issues["mutation " + stage + ": " + error];
        };
        std::vector<u8> output;
        PackageData fresh;
        if (!rewrite_ue_uasset_exports(bytes, edits, output, error, opts)) {
            if (error.starts_with("cannot relocate absolute or unrecognized") && output.empty()) {
                mark(&Stats::blocked);
                ++totals["mut_blocked_packages"];
                return;
            }
            return fail("rewrite");
        }
        if (!read_ue_uasset(output, fresh, error, opts) || fresh.exports.size() != pkg.exports.size()) return fail("read");
        std::vector<ExportRewrite> reverse;
        for (size_t i = 0; i < pkg.exports.size(); ++i) {
            const auto n = reverse.size();
            if (n == edits.size() || edits[n].export_index != i) {
                if (pkg.exports[i].raw_tail != fresh.exports[i].raw_tail) return fail("bystander export");
                continue;
            }
            ExportRewrite undo;
            if (!verify(pkg, fresh, samples[n], edits[n], undo, error)) return fail("verify or prepare inverse");
            reverse.push_back(std::move(undo));
        }
        if (reverse.size() != edits.size()) return fail("missing edit");
        mark(&Stats::verified);
        ++totals["mut_packages"];
        std::vector<u8> restored;
        if (!rewrite_ue_uasset_exports(output, reverse, restored, error, opts) || !std::ranges::equal(bytes, restored))
            return fail("inverse bytes");
        mark(&Stats::restored);
        ++totals["mut_restored_packages"];
        for (const auto& edit : edits) passed.insert(edit.export_index);
    }
};
}
