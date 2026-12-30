#include "vsl/ext/ue_asset/table_codec.hpp"
#include "vsl/ext/ue_asset/apply_plan.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "package/field_codec.hpp"
#include "package/name_parts.hpp"
#include "vsl_string.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace vsl::ext::ue_asset {
namespace {
using Bytes = std::span<const u8>;
constexpr size_t max_projected_bytes = 1024 * 1024;
constexpr u32 unversioned_properties = 0x2000;

u32 word(Bytes b, size_t p) {
    return u32(b[p]) | (u32(b[p + 1]) << 8) | (u32(b[p + 2]) << 16) | (u32(b[p + 3]) << 24);
}

void store(std::vector<u8>& b, size_t p, u32 value) {
    for (unsigned i = 0; i < 4; ++i) b[p + i] = static_cast<u8>(value >> (8 * i));
}

bool fail(std::string& error, std::string_view reason) {
    error = reason;
    return false;
}

std::string folded(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}

bool table_payload(const PackageData& pkg, const ExportEntry& e, Bytes& bytes, DataTablePage& page, std::string& error) {
    auto imported = [&](i32 idx) -> const ImportEntry* {
        if (idx >= 0 || size_t(-(idx + 1)) >= pkg.imports.size()) return nullptr;
        return &pkg.imports[-(idx + 1)];
    };
    auto cls = imported(e.class_index);
    auto outer = cls ? imported(cls->outer_index) : nullptr;
    if (!outer || outer->object_name != "/Script/Engine" || cls->object_name != "DataTable")
        return fail(error, "expected /Script/Engine.DataTable");
    TaggedPropertyBlock props;
    if (!read_export_properties(pkg, e, e.raw_tail, props, bytes, error)) return false;
    if (!skip_object_guid(bytes)) return fail(error, "invalid table object GUID");
    for (const auto& field : props.props) {
        if (field.name != "RowStruct") continue;
        if (page.row_struct_index || field.type_display != "ObjectProperty" || field.raw_value.size() != 4)
            return fail(error, "ambiguous or invalid RowStruct");
        page.row_struct_index = std::bit_cast<i32>(word(field.raw_value, 0));
        const auto* row = imported(page.row_struct_index);
        if (!row || (row->class_name != "UserDefinedStruct" && row->class_name != "ScriptStruct"))
            return fail(error, "expected imported RowStruct");
        page.row_struct_name = row->object_name;
    }
    if (!page.row_struct_index) return fail(error, "missing RowStruct");
    return true;
}

template<class Visitor>
bool visit_rows(const PackageData& pkg, Bytes bytes, u32& total, Visitor visit, std::string& error,
                size_t first = 0, size_t count = std::numeric_limits<size_t>::max()) {
    if (bytes.size() < 4 || (pkg.summary.package_flags & unversioned_properties))
        return fail(error, "missing or unversioned table rows");
    total = word(bytes, 0);
    if (total > (bytes.size() - 4) / 16 || total > INT32_MAX) return fail(error, "invalid row count");
    std::unordered_set<std::string> seen;
    size_t pos = 4;
    for (u32 i = 0; i < total; ++i) {
        if (bytes.size() - pos < 16) return fail(error, "truncated table row");
        DataTableRow row;
        row.name_index = word(bytes, pos);
        row.name_number = word(bytes, pos + 4);
        if (row.name_index >= pkg.names.size() || row.name_number > INT32_MAX) return fail(error, "invalid row FName");
        row.name = pkg.names[row.name_index];
        if (row.name_number) row.name += "_" + std::to_string(row.name_number - 1);
        auto key = folded(row.name);
        if (key.empty() || key == "none" || !seen.insert(std::move(key)).second)
            return fail(error, "empty or duplicate row name");
        const auto decode = i >= first && i - first < count ? decode_struct_fields : field_detail::read_fields;
        if (!decode(pkg, bytes.subspan(pos + 8), row.cells, error)) return false;
        const auto next = pos + 8 + row.cells.bytes_consumed;
        if (!visit(i, pos, row)) return false;
        pos = next;
    }
    return pos == bytes.size() || fail(error, "unexpected bytes after table rows");
}

bool project_rows(Bytes bytes, size_t& pos, const CodecVersionContext& ctx, std::string& out) {
    if (!ctx.package || pos > bytes.size()) return false;
    auto rows = bytes.subspan(pos);
    const bool summary = rows.size() > max_projected_bytes;
    std::string body, error;
    u32 count = 0;
    if (!visit_rows(*ctx.package, rows, count, [&](u32 i, size_t, const DataTableRow& row) {
        if (summary) return true;
        if (i) body += ", ";
        body += "{ NameIndex = " + std::to_string(row.name_index) + ", NameNumber = " + std::to_string(row.name_number);
        body += ", Name = " + escape_vsl_str(row.name) + ", Cells = {";
        const auto keys = row.cells.projected_keys();
        for (size_t j = 0; j < keys.size(); ++j) {
            if (j) body += ", ";
            body += keys[j] + " = " + row.cells.props[j].vsl_value;
        }
        body += "} }";
        return true;
    }, error, 0, summary ? 0 : UINT32_MAX)) return false;
    out = "{ NumRows = " + std::to_string(count) + (summary ? ", ReadOnlySummary = true }" : ", Rows = [" + body + "] }");
    pos = bytes.size();
    return true;
}

bool replace_cell(const PackageData& pkg, const TaggedProperty& cell, const Model& m, u32 id,
                  std::vector<u8>& out, size_t base, std::string& error, size_t origin = 0) {
    if (!cell.has_size_field || (cell.flags & 0x20)) return fail(error, "skipped column");
    std::vector<u8> payload;
    if (!encode_field_value(pkg, cell, m, id, payload, error)) return false;
    const auto at = base + (cell.value_offset - origin);
    if (cell.type_display == "BoolProperty") {
        if (payload.size() != 1 || payload[0] > 1) return fail(error, "invalid bool payload");
        out[at] = cell.is_legacy_tag ? payload[0] : static_cast<u8>((out[at] & ~0x10u) | (payload[0] << 4));
    } else {
        if (payload.size() > INT32_MAX) return fail(error, "oversized table value");
        store(out, base + (cell.size_field_offset - origin), static_cast<u32>(payload.size()));
        const auto dst = out.erase(out.begin() + at, out.begin() + at + cell.value_size);
        out.insert(dst, payload.begin(), payload.end());
    }
    return true;
}

bool rewrite_rows(const Model& m, u32 id, const CodecVersionContext& ctx, Bytes bytes, std::vector<u8>& out) {
    if (!ctx.package || bytes.size() < 4 || bytes.size() > max_projected_bytes || m.values[id].kind != ValueKind::Container) return false;
    const auto data = m.container_entries(static_cast<u32>(m.values[id].payload));
    if (data.size() != 2) return false;
    const auto rows = m.container_entries(m.body_container_of(data[1]));
    std::string error;
    u32 count = 0;
    out.insert(out.end(), bytes.begin(), bytes.begin() + 4);
    auto rewrite = [&](u32 i, size_t pos, const DataTableRow& row) {
        if (i >= rows.size()) return false;
        const auto fields = m.container_entries(m.body_container_of(rows[i]));
        if (fields.size() != 4) return false;
        const auto cells = m.container_entries(m.body_container_of(fields[3]));
        if (cells.size() != row.cells.props.size()) return false;
        const auto base = out.size() + 8;
        const auto src = bytes.subspan(pos, row.cells.bytes_consumed + 8);
        out.insert(out.end(), src.begin(), src.end());
        for (size_t j = cells.size(); j-- > 0;) {
            const auto& cell = row.cells.props[j];
            auto parsed = text::parse_text("Cell = " + cell.vsl_value + "\n");
            const auto& before = parsed.model;
            if (parsed.diags.has_errors() || before.root_entries.size() != 1) return false;
            const auto old_id = before.value_of_entry(before.root_entries.front());
            const auto new_id = m.value_of_entry(cells[j]);
            if (!old_id || !new_id) return false;
            if (hash_value(before, old_id) == hash_value(m, new_id)) continue;
            if (!replace_cell(*ctx.package, cell, m, new_id, out, base, error)) return false;
        }
        return true;
    };
    return visit_rows(*ctx.package, bytes, count, rewrite, error) && count == rows.size();
}

constexpr size_t key_width = 27;
constexpr std::array<std::string_view, 9> key_fields = {"InterpMode", "TangentMode", "TangentWeightMode", "Time", "Value",
    "ArriveTangent", "ArriveTangentWeight", "LeaveTangent", "LeaveTangentWeight"};
constexpr std::array<u8, 3> max_modes = {3, 4, 3};

bool key_layout(const PackageData& pkg, const TaggedProperty& prop, size_t& offset) {
    const auto& types = prop.type_nodes;
    const Bytes b = prop.raw_value;
    if (types.size() < 2 || types[0].name != "ArrayProperty" || types[1].name != "StructProperty" || b.size() < 4) return false;
    const auto n = word(b, 0);
    if (n > (b.size() - 4) / key_width) return false;
    offset = b.size() - n * key_width;
    if (pkg.summary.ue5_version >= 1012)
        return offset == 4 && types.size() >= 3 && types[2].name == "RichCurveKey" &&
            (types.size() == 3 || (types.size() == 4 && types[3].name == "/Script/Engine"));
    auto name_is = [&](size_t p, std::string_view name) {
        return word(b, p) < pkg.names.size() && pkg.names[word(b, p)] == name && !word(b, p + 4);
    };
    if (offset < 36 || !name_is(4, prop.name) || !name_is(12, "StructProperty") || word(b, 20) != n * key_width ||
        word(b, 24) != 0 || !name_is(28, "RichCurveKey")) return false;
    size_t p = pkg.summary.ue4_version >= 441 ? 52 : 36;
    if (pkg.summary.ue4_version >= 503) {
        if (p >= offset || b[p] > 1) return false;
        p += b[p] ? 17 : 1;
    }
    if (pkg.summary.ue5_version >= 1011 && (p >= offset || b[p++] != 0)) return false;
    return p == offset;
}
}  // namespace

void register_table_codecs(CodecRegistry& registry) {
    CodecCustomHook hook;
    hook.decode_vsl = project_rows;
    hook.rewrite = rewrite_rows;
    registry.register_custom_hook("ue.table.rows", std::move(hook));
}

bool read_data_table_page(const PackageData& pkg, const ExportEntry& e, size_t first, size_t count,
                          DataTablePage& result, std::string& error) {
    DataTablePage page;
    Bytes bytes;
    if (!table_payload(pkg, e, bytes, page, error)) return false;
    if (!visit_rows(pkg, bytes, page.total_rows, [&](u32 i, size_t, DataTableRow& row) {
        if (i >= first && i - first < count) page.rows.push_back(std::move(row));
        return true;
    }, error, first, count)) return false;
    result = std::move(page);
    return true;
}

bool rewrite_data_table_row(const PackageData& pkg, const ExportEntry& e, const DataTableEdit& edit, const Model& m,
                            std::vector<u8>& result, std::string& error) {
    DataTablePage page;
    Bytes bytes;
    if (!table_payload(pkg, e, bytes, page, error)) return false;
    if (!edit.value_id || edit.value_id >= m.values.size()) return fail(error, "missing table edit value");
    std::vector<u8> out;
    const auto start = e.raw_tail.size() - bytes.size();
    auto change = [&](u32 i, size_t pos, const DataTableRow& row) {
        if (i != edit.row_index) return true;
        if (row.name_index != edit.expected_name_index || row.name_number != edit.expected_name_number)
            return fail(error, "row identity mismatch");
        out = e.raw_tail;
        if (edit.column.empty()) {
            const auto& value = m.values[edit.value_id];
            if (value.kind != ValueKind::String || edit.array_index) return fail(error, "expected row FName");
            const auto name = m.str(static_cast<u32>(value.payload));
            const auto it = std::find(pkg.names.begin(), pkg.names.end(), name);
            if (it == pkg.names.end()) return fail(error, "row name is not in NameMap");
            store(out, start + pos, static_cast<u32>(it - pkg.names.begin()));
            return true;
        }
        const TaggedProperty* cell = nullptr;
        for (const auto& field : row.cells.props) {
            if (field.name != edit.column || field.array_index != edit.array_index) continue;
            if (cell) return fail(error, "ambiguous column");
            cell = &field;
        }
        if (!cell) return fail(error, "missing column");
        return replace_cell(pkg, *cell, m, edit.value_id, out, start + pos + 8, error);
    };
    if (!visit_rows(pkg, bytes, page.total_rows, change, error, edit.row_index, 1)) return false;
    if (out.empty()) return fail(error, "row index out of bounds");
    if (!visit_rows(pkg, Bytes(out).subspan(start), page.total_rows, [](u32, size_t, const auto&) { return true; },
                    error, edit.row_index, 1)) return false;
    result.swap(out);
    return true;
}

namespace {
struct RowChange {
    std::string name;
    bool remove = false;
    bool found = false;
    std::map<std::string, u32> values;
};

bool read_change(const ApplyStep& step, const Model& model, RowChange& change, std::string& error) {
    change.name = step.get("Name");
    if (change.name.empty() || folded(change.name) == "none") return fail(error, "invalid DataTable row name");
    if (step.kind == "RemoveRow" && !step.value_id && step.fields.size() == 1) {
        change.remove = true;
        return true;
    }
    if (step.kind != "Row" || !step.value_id || step.value_id >= model.values.size() ||
        step.fields.size() != 2 || !step.fields.contains("Value")) return fail(error, "expected Row or RemoveRow");
    const auto& v = model.values[step.value_id];
    if (v.kind != ValueKind::Container || !v.payload || v.payload >= model.containers.size() ||
        model.containers[v.payload].kind != ContainerKind::Brace) return fail(error, "Row requires a record Value");
    for (const auto item : model.container_entries(static_cast<u32>(v.payload))) {
        const auto& entry = model.entries[item];
        const auto id = model.value_of_entry(entry);
        if (!entry.head || !id || id >= model.values.size() || model.tails[entry.tail].kind != TailKind::Bind ||
            !change.values.emplace(model.format_ref(entry.head), id).second) return fail(error, "invalid or duplicate column");
    }
    return !change.values.empty() || fail(error, "empty Row Value");
}

struct Column {
    TaggedProperty tag;
    Bytes source;
    std::unordered_set<std::string> enumerators;
};

struct TableWriter {
    PackageData& pkg;
    const Model& model;
    std::string& error;
    std::unordered_map<std::string, u32> names;
    std::map<std::string, Column> columns;
    std::vector<std::string> order;
    std::vector<u8> out;

    bool observe(const DataTableRow& row, Bytes source) {
        std::unordered_set<std::string> seen;
        for (const auto& p : row.cells.props) {
            if (p.array_index || !seen.insert(folded(p.name)).second || p.type_nodes.empty())
                return fail(error, "duplicate or indexed DataTable column: " + p.name);
            auto [it, fresh] = columns.try_emplace(folded(p.name));
            auto& col = it->second;
            if (fresh) {
                col.tag = p;
                col.source = source;
                order.push_back(p.name);
            } else if (col.tag.name != p.name || col.tag.type_display != p.type_display || col.tag.prop_guid != p.prop_guid ||
                       col.tag.struct_guid != p.struct_guid || ((col.tag.flags ^ p.flags) & ~0x10u)) {
                return fail(error, "inconsistent DataTable column: " + p.name);
            }
            const auto& kind = p.type_nodes.front().name;
            if ((kind == "ByteProperty" || kind == "EnumProperty") && p.type_nodes.size() > 1 &&
                p.raw_value.size() == 8 && !word(p.raw_value, 4) && word(p.raw_value, 0) < pkg.names.size())
                col.enumerators.insert(pkg.names[word(p.raw_value, 0)]);
        }
        return true;
    }

    bool fname(std::string_view text) {
        if (text.empty() || text.size() >= 1024 || std::ranges::any_of(text, [](unsigned char c) { return c < 32 || c >= 127; }))
            return fail(error, "expected a nonempty ASCII FName");
        const auto [base, number] = field_detail::split_name(text);
        const auto [it, fresh] = names.try_emplace(std::string(base), static_cast<u32>(pkg.names.size()));
        if (fresh) pkg.names.emplace_back(base);
        const auto pos = out.size();
        out.resize(pos + 8);
        store(out, pos, it->second);
        store(out, pos + 4, number);
        return true;
    }

    bool write_cell(const TaggedProperty& p, Bytes source, u32 id) {
        const auto tag = source.subspan(p.tag_offset, p.total_end_offset - p.tag_offset);
        const auto start = out.size();
        if (!id) {
            out.insert(out.end(), tag.begin(), tag.end());
            return true;
        }
        if (!p.has_size_field || p.opaque_value || p.has_opaque_children || p.is_layout_selector() ||
            (p.flags & ~0x13u) || !p.reflected_type.empty()) return fail(error, "unsupported DataTable column: " + p.name);
        const auto& kind = p.type_nodes.front().name;
        const auto& value = model.values[id];
        const bool enumeration = (kind == "ByteProperty" || kind == "EnumProperty") && p.type_nodes.size() > 1;
        if (kind == "NameProperty" || enumeration) {
            if (value.kind != ValueKind::String || value.payload >= model.strings.size() || p.value_size != 8)
                return fail(error, "expected a quoted FName or enumerator for " + p.name);
            const auto text = model.str(static_cast<u32>(value.payload));
            if (enumeration && !columns.at(folded(p.name)).enumerators.contains(std::string(text)))
                return fail(error, "unknown DataTable enumerator for " + p.name);
            out.insert(out.end(), tag.begin(), tag.end() - 8);
            if (enumeration) {
                const auto offset = out.size();
                out.resize(offset + 8);
                store(out, offset, names.at(std::string(text)));
                return true;
            }
            return fname(text);
        }
        if (kind != "BoolProperty" && kind != "StrProperty" && kind != "FloatProperty" && kind != "DoubleProperty" &&
            kind != "ByteProperty" && kind != "IntProperty" && kind != "Int8Property" && kind != "Int16Property" &&
            kind != "Int64Property" && kind != "UInt16Property" && kind != "UInt32Property" && kind != "UInt64Property")
            return fail(error, "unsupported DataTable type: " + kind);
        out.insert(out.end(), tag.begin(), tag.end());
        return replace_cell(pkg, p, model, id, out, start, error, p.tag_offset);
    }

    bool write_row(const RowChange& change, const TaggedPropertyBlock& cells, Bytes source) {
        auto pending = change.values;
        for (const auto& p : cells.props) {
            const auto node = pending.extract(p.name);
            if (!write_cell(p, source, node.empty() ? 0 : node.mapped())) return false;
        }
        for (const auto& name : order) {
            const auto node = pending.extract(name);
            if (node.empty()) {
                if (!change.found) return fail(error, "new row requires column: " + name);
                continue;
            }
            const auto& col = columns.at(folded(name));
            if (!write_cell(col.tag, col.source, node.mapped())) return false;
        }
        if (!pending.empty()) return fail(error, "unknown DataTable column: " + pending.begin()->first);
        if (!change.found) return fname("None");
        out.insert(out.end(), source.begin() + cells.terminator_offset, source.end());
        return true;
    }
};
}  // namespace

bool rewrite_data_table_rows(Bytes original, const ApplyPlan& plan, std::vector<u8>& result,
                             std::string& error, const PackageReadOptions& opts) {
    if (plan.asset_class != "/Script/Engine.DataTable" || plan.steps.empty() || !plan.parent.empty())
        return fail(error, "expected DataTable plan");
    if (!plan.source_blake3.empty() && plan.source_blake3 != package_blake3(original)) return fail(error, "stale SourceBlake3");
    PackageData pkg;
    if (!read_ue_uasset(original, pkg, error, opts)) return false;
    if (!plan.package.starts_with("/Game/") || pkg.summary.folder_name != plan.package)
        return fail(error, "DataTable package mismatch");
    const auto asset = plan.package.substr(plan.package.rfind('/') + 1);
    size_t index = pkg.exports.size();
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        if (pkg.exports[i].outer_index || pkg.exports[i].object_name != asset) continue;
        if (index != pkg.exports.size()) return fail(error, "ambiguous DataTable export");
        index = i;
    }
    if (index == pkg.exports.size()) return fail(error, "missing DataTable export");
    const auto& e = pkg.exports[index];
    DataTablePage page;
    Bytes rows;
    if (!table_payload(pkg, e, rows, page, error)) return false;
    const auto& type = pkg.imports[-(page.row_struct_index + 1)];
    if (type.outer_index >= 0 || size_t(-(type.outer_index + 1)) >= pkg.imports.size())
        return fail(error, "invalid RowStruct package");
    const auto& outer = pkg.imports[-(type.outer_index + 1)];
    if (outer.outer_index || outer.class_name != "Package" ||
        (!plan.row_struct.empty() && plan.row_struct != outer.object_name + "." + type.object_name))
        return fail(error, "DataTable RowStruct mismatch");

    std::vector<RowChange> changes(plan.steps.size());
    std::unordered_map<std::string, RowChange*> by_name;
    for (size_t i = 0; i < changes.size(); ++i) {
        auto& change = changes[i];
        if (!read_change(plan.steps[i], plan.values, change, error)) return false;
        if (!by_name.emplace(folded(change.name), &change).second) return fail(error, "duplicate row edit: " + change.name);
    }
    TableWriter writer{pkg, plan.values, error, {}, {}, {}, {}};
    const size_t old_names = pkg.names.size();
    for (u32 i = 0; i < old_names; ++i) writer.names.emplace(pkg.names[i], i);
    auto observe = [&](u32, size_t pos, const DataTableRow& row) {
        return writer.observe(row, rows.subspan(pos + 8, row.cells.bytes_consumed));
    };
    if (!visit_rows(pkg, rows, page.total_rows, observe, error)) return false;
    const auto count_offset = e.raw_tail.size() - rows.size();
    auto& out = writer.out;
    out.assign(e.raw_tail.begin(), e.raw_tail.begin() + count_offset + 4);
    u32 count = 0;
    auto update = [&](u32, size_t pos, const DataTableRow& row) {
        const auto it = by_name.find(folded(row.name));
        if (it == by_name.end()) {
            out.insert(out.end(), rows.begin() + pos, rows.begin() + pos + 8 + row.cells.bytes_consumed);
            ++count;
            return true;
        }
        auto& change = *it->second;
        change.found = true;
        if (change.remove) return true;
        ++count;
        out.insert(out.end(), rows.begin() + pos, rows.begin() + pos + 8);
        return writer.write_row(change, row.cells, rows.subspan(pos + 8, row.cells.bytes_consumed));
    };
    if (!visit_rows(pkg, rows, page.total_rows, update, error)) return false;
    for (const auto& change : changes) {
        if (change.found) continue;
        if (change.remove) return fail(error, "missing row: " + change.name);
        if (count == INT32_MAX || writer.columns.empty()) return fail(error, "no usable row template or table full");
        if (!writer.fname(change.name) || !writer.write_row(change, {}, {})) return false;
        ++count;
    }
    store(out, count_offset, count);
    std::vector<u8> relocated, rewritten;
    std::vector<i32> indices;
    if (pkg.names.size() != old_names) {
        if (!append_ue_uasset_names(original, std::span(pkg.names).subspan(old_names), relocated, indices, error, opts)) return false;
        original = relocated;
    }
    ExportRewrite edit{index, std::move(out)};
    if (!rewrite_ue_uasset_exports(original, {&edit, 1}, rewritten, error, opts)) return false;
    PackageData verify;
    DataTablePage after;
    if (!read_ue_uasset(rewritten, verify, error, opts)) return false;
    if (verify.names != pkg.names || index >= verify.exports.size() || verify.exports[index].raw_tail != edit.bytes)
        return fail(error, "DataTable package verification failed");
    Bytes written;
    if (!table_payload(verify, verify.exports[index], written, after, error)) return false;
    auto check_row = [&](u32, size_t, const DataTableRow& row) {
        const auto it = by_name.find(folded(row.name));
        if (it == by_name.end()) return true;
        const auto& change = *it->second;
        if (change.remove) return fail(error, "removed row survived: " + row.name);
        size_t checked = 0;
        for (const auto& cell : row.cells.props) {
            const auto value = change.values.find(cell.name);
            if (value == change.values.end()) continue;
            std::vector<u8> encoded;
            if (!encode_field_value(verify, cell, plan.values, value->second, encoded, error)) return false;
            if (cell.type_display == "BoolProperty" ? (encoded.size() != 1 || encoded[0] != cell.bool_val) : encoded != cell.raw_value)
                return fail(error, "DataTable value verification failed: " + cell.name);
            ++checked;
        }
        if (checked != change.values.size()) return fail(error, "missing DataTable column after write");
        by_name.erase(it);
        return true;
    };
    if (!visit_rows(verify, written, after.total_rows, check_row, error)) return false;
    for (const auto& [name, change] : by_name)
        if (!change->remove) return fail(error, "missing DataTable row after write: " + name);
    if (after.total_rows != count || after.row_struct_index != page.row_struct_index) return fail(error, "DataTable verification failed");
    result.swap(rewritten);
    return true;
}

bool decode_curve_keys(const PackageData& pkg, const TaggedProperty& prop, std::string& vsl) {
    size_t pos;
    if (!key_layout(pkg, prop, pos)) return false;
    const Bytes b = prop.raw_value;
    std::string out = "[";
    for (; pos < b.size(); pos += key_width) {
        if (out.size() > 1) out += ", ";
        out += "{";
        for (size_t j = 0; j < key_fields.size(); ++j) {
            if (j) out += ", ";
            out += key_fields[j];
            out += " = ";
            if (j < 3) {
                if (b[pos + j] > max_modes[j]) return false;
                out += std::to_string(b[pos + j]);
            } else {
                const float f = std::bit_cast<float>(word(b, pos + 3 + (j - 3) * 4));
                if (!std::isfinite(f)) return false;
                if (f == 0 && std::signbit(f)) { out += "\"-0.0\""; continue; }
                char buf[48];
                auto r = std::abs(f) == std::numeric_limits<float>::max()
                    ? std::to_chars(buf, buf + sizeof buf, double(f), std::chars_format::general)
                    : std::to_chars(buf, buf + sizeof buf, f, std::chars_format::general);
                if (r.ec != std::errc{}) return false;
                std::string_view number(buf, r.ptr - buf);
                out += number;
                if (number.find_first_of(".eE") == std::string_view::npos) out += ".0";
            }
        }
        out += "}";
    }
    vsl = out + "]";
    return true;
}

bool encode_curve_keys(const PackageData& pkg, const TaggedProperty& prop, const Model& m, u32 id, std::vector<u8>& result) {
    size_t pos;
    if (!key_layout(pkg, prop, pos) || !id || id >= m.values.size() || m.values[id].kind != ValueKind::Container) return false;
    const auto container = m.values[id].payload;
    if (!container || container >= m.containers.size() || m.containers[container].kind != ContainerKind::Bracket) return false;
    auto keys = m.container_entries(static_cast<u32>(container));
    if (keys.size() != word(prop.raw_value, 0)) return false;
    auto out = prop.raw_value;
    float previous = -std::numeric_limits<float>::infinity();
    for (auto key : keys) {
        const auto fields = m.container_entries(m.body_container_of(key));
        if (fields.size() != key_fields.size()) return false;
        for (size_t j = 0; j < fields.size(); ++j) {
            const auto& entry = m.entries[fields[j]];
            const auto v = m.value_of_entry(entry);
            if (!entry.head || m.format_ref(entry.head) != key_fields[j] || !v || v >= m.values.size()) return false;
            const auto& value = m.values[v];
            if (j < 3) {
                if (value.kind != ValueKind::Int || value.payload > max_modes[j]) return false;
                out[pos + j] = static_cast<u8>(value.payload);
            } else {
                const bool negative_zero = value.kind == ValueKind::String && value.payload < m.strings.size() &&
                                           m.str(static_cast<u32>(value.payload)) == "-0.0";
                if (!negative_zero && value.kind != ValueKind::Float && value.kind != ValueKind::Int) return false;
                const double d = negative_zero ? -0.0 : value.kind == ValueKind::Float ? std::bit_cast<double>(value.payload) :
                    static_cast<double>(std::bit_cast<std::int64_t>(value.payload));
                if (!std::isfinite(d) || std::abs(d) > std::numeric_limits<float>::max()) return false;
                const float f = static_cast<float>(d);
                if (d != 0 && f == 0) return false;
                if (j == 3) {
                    if (f < previous) return false;
                    previous = f;
                }
                const size_t offset = pos + 3 + (j - 3) * 4;
                if (negative_zero || f != 0 || std::bit_cast<float>(word(out, offset)) != 0) store(out, offset, std::bit_cast<u32>(f));
            }
        }
        pos += key_width;
    }
    result.swap(out);
    return true;
}

}  // namespace vsl::ext::ue_asset
