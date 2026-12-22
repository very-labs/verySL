#include "vsl/model/columnar.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <unordered_map>

namespace vsl {

namespace {

bool type_of_value(const Model& m, u32 vid, ColumnType& out) {
    if (vid == kNullId || vid >= m.values.size()) return false;
    switch (m.values[vid].kind) {
        case ValueKind::Int: out = ColumnType::Int; return true;
        case ValueKind::Float: out = ColumnType::Float; return true;
        case ValueKind::String: out = ColumnType::String; return true;
        case ValueKind::Ref: out = ColumnType::Ref; return true;
        default: return false;
    }
}

std::string text_of_value(const Model& m, u32 vid) {
    if (vid == kNullId || vid >= m.values.size()) return {};
    const auto& v = m.values[vid];
    if (v.kind == ValueKind::String) return std::string(m.str(static_cast<u32>(v.payload)));
    if (v.kind == ValueKind::Ref) return m.format_ref(static_cast<u32>(v.payload));
    return {};
}

void finalize(Column& c) {
    c.row_count = 0;
    switch (c.type) {
        case ColumnType::Int: c.row_count = static_cast<u32>(c.ints.size()); break;
        case ColumnType::Float: c.row_count = static_cast<u32>(c.floats.size()); break;
        case ColumnType::Bool: c.row_count = static_cast<u32>(c.bools.size()); break;
        case ColumnType::String:
        case ColumnType::Ref: c.row_count = static_cast<u32>(c.strings.size()); break;
    }
    if (c.row_count == 0) return;

    bool all_same = true;
    switch (c.type) {
        case ColumnType::Int:
            c.const_int = c.ints[0];
            for (i64 v : c.ints) if (v != c.const_int) { all_same = false; break; }
            break;
        case ColumnType::Float:
            c.const_float = c.floats[0];
            for (double v : c.floats) if (v != c.const_float) { all_same = false; break; }
            break;
        case ColumnType::Bool:
            c.const_bool = c.bools[0];
            for (u8 v : c.bools) if (v != c.const_bool) { all_same = false; break; }
            break;
        case ColumnType::String:
        case ColumnType::Ref:
            c.const_str = c.strings[0];
            for (const auto& v : c.strings) if (v != c.const_str) { all_same = false; break; }
            break;
    }
    if (!all_same) return;

    c.constant = true;
    c.ints.clear();
    c.ints.shrink_to_fit();
    c.floats.clear();
    c.floats.shrink_to_fit();
    c.bools.clear();
    c.bools.shrink_to_fit();
    c.strings.clear();
    c.strings.shrink_to_fit();
}

}  // namespace

i64 Column::int_at(u32 row) const {
    return constant ? const_int : (row < ints.size() ? ints[row] : 0);
}
double Column::float_at(u32 row) const {
    return constant ? const_float : (row < floats.size() ? floats[row] : 0.0);
}
bool Column::bool_at(u32 row) const {
    return constant ? (const_bool != 0) : (row < bools.size() ? bools[row] != 0 : false);
}
const std::string& Column::string_at(u32 row) const {
    static const std::string kEmpty;
    if (constant) return const_str;
    return row < strings.size() ? strings[row] : kEmpty;
}

u64 Column::stored_bytes() const {
    if (constant) {
        switch (type) {
            case ColumnType::Int: return sizeof(i64);
            case ColumnType::Float: return sizeof(double);
            case ColumnType::Bool: return 1;
            case ColumnType::String:
            case ColumnType::Ref: return const_str.size();
        }
    }
    switch (type) {
        case ColumnType::Int: return ints.size() * sizeof(i64);
        case ColumnType::Float: return floats.size() * sizeof(double);
        case ColumnType::Bool: return bools.size();
        case ColumnType::String:
        case ColumnType::Ref: {
            u64 n = 0;
            for (const auto& s : strings) n += s.size();
            return n;
        }
    }
    return 0;
}

const Column* ColumnarTable::find(std::string_view name) const {
    for (const auto& c : columns) {
        if (c.name == name) return &c;
    }
    return nullptr;
}

bool bake_columns(const Model& m, u32 container_id, ColumnarTable& out, std::string& err) {
    out = ColumnarTable{};
    if (container_id == kNullId || container_id >= m.containers.size()) {
        err = "container id out of range";
        return false;
    }
    const auto& cont = m.containers[container_id];
    if (cont.entries_cnt == 0) {
        err = "container has no rows";
        return false;
    }

    std::unordered_map<std::string, size_t> col_index;
    std::vector<std::vector<u32>> row_values;  // per column, per row value ids

    for (u32 r = 0; r < cont.entries_cnt; ++r) {
        const u32 row_eid = m.chld[cont.entries_off + r];
        if (row_eid == kNullId || row_eid >= m.entries.size()) {
            err = "row entry id out of range";
            return false;
        }
        const u32 body = m.body_container_of(m.entries[row_eid]);
        if (body == kNullId || body >= m.containers.size()) {
            err = "row " + std::to_string(r) + " has no field block";
            return false;
        }
        const auto& bc = m.containers[body];

        std::unordered_map<std::string, u32> row_fields;
        for (u32 i = 0; i < bc.entries_cnt; ++i) {
            const u32 fe = m.chld[bc.entries_off + i];
            if (fe == kNullId || fe >= m.entries.size()) continue;
            const auto& f = m.entries[fe];
            if (f.head == kNullId) continue;
            row_fields[m.format_ref(f.head)] = m.value_of_entry(f);
        }

        if (r == 0) {
            // First row fixes the schema and column order.
            std::vector<std::string> names;
            for (u32 i = 0; i < bc.entries_cnt; ++i) {
                const u32 fe = m.chld[bc.entries_off + i];
                if (fe == kNullId || fe >= m.entries.size()) continue;
                if (m.entries[fe].head == kNullId) continue;
                names.push_back(m.format_ref(m.entries[fe].head));
            }
            out.columns.reserve(names.size());
            row_values.resize(names.size());
            for (size_t i = 0; i < names.size(); ++i) {
                Column c;
                c.name = names[i];
                ColumnType t;
                if (!type_of_value(m, row_fields[names[i]], t)) {
                    err = "field `" + names[i] + "` has an unsupported value kind";
                    return false;
                }
                c.type = t;
                col_index.emplace(names[i], out.columns.size());
                out.columns.push_back(std::move(c));
            }
        }

        for (size_t i = 0; i < out.columns.size(); ++i) {
            auto it = row_fields.find(out.columns[i].name);
            if (it == row_fields.end()) {
                err = "row " + std::to_string(r) + " is missing field `" + out.columns[i].name + "`";
                return false;
            }
            ColumnType t;
            if (!type_of_value(m, it->second, t) || t != out.columns[i].type) {
                err = "field `" + out.columns[i].name + "` changes value kind at row " +
                      std::to_string(r);
                return false;
            }
            row_values[i].push_back(it->second);
        }
    }

    out.row_count = cont.entries_cnt;
    for (size_t i = 0; i < out.columns.size(); ++i) {
        Column& c = out.columns[i];
        const auto& vids = row_values[i];
        for (u32 vid : vids) {
            if (vid == kNullId || vid >= m.values.size()) {
                err = "field `" + c.name + "` has a null value";
                return false;
            }
            const auto& v = m.values[vid];
            switch (c.type) {
                case ColumnType::Int: c.ints.push_back(static_cast<i64>(v.payload)); break;
                case ColumnType::Float: c.floats.push_back(std::bit_cast<double>(v.payload)); break;
                case ColumnType::Bool: c.bools.push_back(v.payload != 0 ? 1 : 0); break;
                case ColumnType::String:
                case ColumnType::Ref: c.strings.push_back(text_of_value(m, vid)); break;
            }
        }
        finalize(c);
        out.stored_bytes += c.stored_bytes();
        out.logical_bytes += static_cast<u64>(vids.size()) * 8;
    }
    return true;
}

bool rebuild_from_columns(const ColumnarTable& t, Model& out, std::string& err) {
    if (t.row_count == 0) {
        err = "table has no rows";
        return false;
    }
    Model m;
    std::vector<u32> row_eids;
    row_eids.reserve(t.row_count);

    for (u32 r = 0; r < t.row_count; ++r) {
        const u32 row_eid = m.reserve_entry();
        std::vector<u32> field_eids;
        field_eids.reserve(t.columns.size());

        for (const auto& c : t.columns) {
            const u32 fe = m.reserve_entry();
            // head = field name ref (bare, single part)
            RefRec hr;
            std::vector<u32> pids;
            PartRec p;
            p.sep = PartSep::First;
            p.name = m.intern_string(c.name);
            p.ordinal = kNoOrdinal;
            pids.push_back(m.add_part(p));
            auto [poff, pcnt] = m.push_chld(pids);
            hr.parts_off = poff;
            hr.parts_cnt = pcnt;
            hr.scope = RefScope::None;
            m.entries[fe].head = m.add_ref(hr);

            ValueRec v;
            switch (c.type) {
                case ColumnType::Int:
                    v.kind = ValueKind::Int;
                    v.payload = static_cast<u64>(c.int_at(r));
                    break;
                case ColumnType::Float:
                    v.kind = ValueKind::Float;
                    v.payload = std::bit_cast<u64>(c.float_at(r));
                    break;
                case ColumnType::Bool:
                    v.kind = ValueKind::Ref;
                    v.payload = m.add_ref([&] {
                        RefRec br;
                        std::vector<u32> bp;
                        PartRec bpart;
                        bpart.sep = PartSep::First;
                        bpart.name = m.intern_string(c.bool_at(r) ? "true" : "false");
                        bpart.ordinal = kNoOrdinal;
                        bp.push_back(m.add_part(bpart));
                        auto [bo, bc] = m.push_chld(bp);
                        br.parts_off = bo;
                        br.parts_cnt = bc;
                        br.scope = RefScope::None;
                        return br;
                    }());
                    break;
                case ColumnType::String:
                    v.kind = ValueKind::String;
                    v.payload = m.intern_string(c.string_at(r));
                    break;
                case ColumnType::Ref: {
                    v.kind = ValueKind::Ref;
                    RefRec rr;
                    std::vector<u32> rp;
                    PartRec rpart;
                    rpart.sep = PartSep::First;
                    rpart.name = m.intern_string(c.string_at(r));
                    rpart.ordinal = kNoOrdinal;
                    rp.push_back(m.add_part(rpart));
                    auto [ro, rc] = m.push_chld(rp);
                    rr.parts_off = ro;
                    rr.parts_cnt = rc;
                    rr.scope = RefScope::None;
                    v.payload = m.add_ref(rr);
                    break;
                }
            }
            const u32 vid = m.add_value(v);
            TailRec tail;
            tail.kind = TailKind::Bind;
            tail.a = vid;
            m.entries[fe].tail = m.add_tail(tail);
            field_eids.push_back(fe);
        }

        const u32 body = m.reserve_container();
        auto [boff, bcnt] = m.push_chld(field_eids);
        m.containers[body].kind = ContainerKind::Brace;
        m.containers[body].role = ContainerRole::Object;
        m.containers[body].entries_off = boff;
        m.containers[body].entries_cnt = bcnt;

        TailRec body_tail;
        body_tail.kind = TailKind::Body;
        body_tail.a = body;
        m.entries[row_eid].tail = m.add_tail(body_tail);
        row_eids.push_back(row_eid);
    }

    const u32 root = m.reserve_container();
    auto [roff, rcnt] = m.push_chld(row_eids);
    m.containers[root].kind = ContainerKind::Bracket;
    m.containers[root].role = ContainerRole::List;
    m.containers[root].entries_off = roff;
    m.containers[root].entries_cnt = rcnt;

    // Expose the table as a single headless root entry holding the list.
    const u32 top = m.reserve_entry();
    TailRec top_tail;
    top_tail.kind = TailKind::Body;
    top_tail.a = root;
    m.entries[top].tail = m.add_tail(top_tail);
    m.root_entries.push_back(top);

    out = std::move(m);
    return true;
}

PackedSoaTable::PackedSoaTable(const PackedSoaTable& other)
    : columns(other.columns), row_count(other.row_count), payload_bytes(other.payload_bytes) {
    if (payload_bytes > 0 && !other.storage.empty()) {
        storage.assign(payload_bytes + kAlignBytes, 0u);
        const auto raw_addr = reinterpret_cast<std::uintptr_t>(storage.data());
        const auto aligned_addr =
            (raw_addr + (kAlignBytes - 1u)) & ~static_cast<std::uintptr_t>(kAlignBytes - 1u);
        aligned_offset = static_cast<size_t>(aligned_addr - raw_addr);
        std::memcpy(storage.data() + aligned_offset, other.aligned_base(), payload_bytes);
    }
}

PackedSoaTable& PackedSoaTable::operator=(const PackedSoaTable& other) {
    if (this != &other) {
        PackedSoaTable tmp(other);
        *this = std::move(tmp);
    }
    return *this;
}

PackedSoaTable pack_soa_columns(const ColumnarTable& t) {
    constexpr u64 kAlign = PackedSoaTable::kAlignBytes;
    constexpr u64 kPage4KMask = 4095ull;
    auto align_up = [](u64 v, u64 a) -> u64 { return (v + a - 1ull) & ~(a - 1ull); };

    PackedSoaTable out;
    out.row_count = t.row_count;
    out.columns.reserve(t.columns.size());

    u64 cursor = 0;
    u64 prev_phase = UINT64_MAX;
    u32 active_cols = 0;

    for (const auto& c : t.columns) {
        PackedSoaColumnDesc d;
        d.name = c.name;
        d.type = c.type;
        d.constant = c.constant;
        switch (c.type) {
            case ColumnType::Int: d.elem_size = sizeof(i64); break;
            case ColumnType::Float: d.elem_size = sizeof(double); break;
            case ColumnType::Bool: d.elem_size = sizeof(u8); break;
            case ColumnType::String:
            case ColumnType::Ref: d.elem_size = 0; break;
        }
        if (c.constant || d.elem_size == 0 || t.row_count == 0) {
            out.columns.push_back(std::move(d));
            continue;
        }

        cursor = align_up(cursor, kAlign);
        if (active_cols > 0) {
            while ((cursor & kPage4KMask) == prev_phase || (cursor & kPage4KMask) == 0ull) {
                cursor += kAlign;
            }
        }
        d.data_offset = cursor;
        prev_phase = cursor & kPage4KMask;
        ++active_cols;

        const u64 raw_bytes = static_cast<u64>(t.row_count) * d.elem_size;
        d.byte_size = align_up(raw_bytes, kAlign);
        cursor += d.byte_size;
        out.columns.push_back(std::move(d));
    }

    if (cursor == 0) return out;

    out.payload_bytes = static_cast<size_t>(cursor);
    out.storage.assign(out.payload_bytes + kAlign, 0u);
    const auto raw_addr = reinterpret_cast<std::uintptr_t>(out.storage.data());
    const auto aligned_addr = (raw_addr + (kAlign - 1u)) & ~static_cast<std::uintptr_t>(kAlign - 1u);
    out.aligned_offset = static_cast<size_t>(aligned_addr - raw_addr);
    u8* base = out.storage.data() + out.aligned_offset;

    for (size_t i = 0; i < t.columns.size(); ++i) {
        const auto& c = t.columns[i];
        const auto& d = out.columns[i];
        if (d.constant || d.byte_size == 0) continue;
        u8* dst = base + d.data_offset;
        switch (c.type) {
            case ColumnType::Int: {
                const size_t n = std::min<size_t>(c.ints.size(), t.row_count);
                if (n > 0) std::memcpy(dst, c.ints.data(), n * sizeof(i64));
                break;
            }
            case ColumnType::Float: {
                const size_t n = std::min<size_t>(c.floats.size(), t.row_count);
                if (n > 0) std::memcpy(dst, c.floats.data(), n * sizeof(double));
                break;
            }
            case ColumnType::Bool: {
                const size_t n = std::min<size_t>(c.bools.size(), t.row_count);
                if (n > 0) std::memcpy(dst, c.bools.data(), n * sizeof(u8));
                break;
            }
            case ColumnType::String:
            case ColumnType::Ref:
                break;
        }
    }

    return out;
}

PackedAoSoaTable::PackedAoSoaTable(const PackedAoSoaTable& other)
    : columns(other.columns),
      row_count(other.row_count),
      tile_width(other.tile_width),
      tile_count(other.tile_count),
      tile_stride_bytes(other.tile_stride_bytes),
      payload_bytes(other.payload_bytes) {
    if (payload_bytes > 0 && !other.storage.empty()) {
        storage.assign(payload_bytes + kAlignBytes, 0u);
        const auto raw_addr = reinterpret_cast<std::uintptr_t>(storage.data());
        const auto aligned_addr =
            (raw_addr + (kAlignBytes - 1u)) & ~static_cast<std::uintptr_t>(kAlignBytes - 1u);
        aligned_offset = static_cast<size_t>(aligned_addr - raw_addr);
        std::memcpy(storage.data() + aligned_offset, other.aligned_base(), payload_bytes);
    }
}

PackedAoSoaTable& PackedAoSoaTable::operator=(const PackedAoSoaTable& other) {
    if (this != &other) {
        PackedAoSoaTable tmp(other);
        *this = std::move(tmp);
    }
    return *this;
}

PackedAoSoaTable pack_aosoa_columns(const ColumnarTable& t, u32 tile_width) {
    constexpr size_t kAlign = PackedAoSoaTable::kAlignBytes;
    const u32 clamped = std::clamp<u32>(tile_width, 4u, 64u);
    const u32 tw = static_cast<u32>(std::bit_ceil(clamped));
    auto align_up64 = [](u64 v, u64 a) -> u64 { return (v + a - 1ull) & ~(a - 1ull); };

    PackedAoSoaTable out;
    out.row_count = t.row_count;
    out.tile_width = tw;
    out.tile_count = (t.row_count == 0) ? 0u : (1u + (t.row_count - 1u) / tw);
    out.columns.reserve(t.columns.size());

    u64 in_tile_cursor = 0;
    for (const auto& c : t.columns) {
        PackedAoSoaColumnDesc d;
        d.name = c.name;
        d.type = c.type;
        d.constant = c.constant;
        switch (c.type) {
            case ColumnType::Int: d.elem_size = sizeof(i64); break;
            case ColumnType::Float: d.elem_size = sizeof(double); break;
            case ColumnType::Bool: d.elem_size = sizeof(u8); break;
            case ColumnType::String:
            case ColumnType::Ref: d.elem_size = 0; break;
        }
        if (c.constant || d.elem_size == 0 || out.tile_count == 0) {
            out.columns.push_back(std::move(d));
            continue;
        }
        const u64 lane_bytes = static_cast<u64>(tw) * d.elem_size;
        // Align each column lane inside the tile to min(64B, lane_bytes) (at least 8B) for SIMD loads.
        const u64 lane_align = std::max<u64>(8ull, std::min<u64>(kAlign, lane_bytes));
        in_tile_cursor = align_up64(in_tile_cursor, lane_align);
        if (in_tile_cursor > UINT32_MAX - lane_bytes) throw std::bad_alloc();
        d.in_tile_offset = static_cast<u32>(in_tile_cursor);
        in_tile_cursor += lane_bytes;
        out.columns.push_back(std::move(d));
    }

    if (in_tile_cursor == 0 || out.tile_count == 0) return out;

    const u64 stride64 = align_up64(in_tile_cursor, kAlign);
    if (stride64 > UINT32_MAX) throw std::bad_alloc();
    out.tile_stride_bytes = static_cast<u32>(stride64);
    if (static_cast<u64>(out.tile_count) > (SIZE_MAX - kAlign) / stride64) throw std::bad_alloc();
    out.payload_bytes = static_cast<size_t>(out.tile_count) * out.tile_stride_bytes;
    out.storage.assign(out.payload_bytes + kAlign, 0u);
    const auto raw_addr = reinterpret_cast<std::uintptr_t>(out.storage.data());
    const auto aligned_addr = (raw_addr + (kAlign - 1u)) & ~static_cast<std::uintptr_t>(kAlign - 1u);
    out.aligned_offset = static_cast<size_t>(aligned_addr - raw_addr);
    u8* base = out.storage.data() + out.aligned_offset;

    for (u32 ti = 0; ti < out.tile_count; ++ti) {
        u8* tile_ptr = base + static_cast<size_t>(ti) * out.tile_stride_bytes;
        const u32 row_begin = ti * tw;
        const u32 rows_in_tile = std::min<u32>(tw, t.row_count - row_begin);
        for (size_t ci = 0; ci < t.columns.size(); ++ci) {
            const auto& c = t.columns[ci];
            const auto& d = out.columns[ci];
            if (d.constant || d.elem_size == 0) continue;
            u8* dst = tile_ptr + d.in_tile_offset;
            switch (c.type) {
                case ColumnType::Int: {
                    if (row_begin < c.ints.size()) {
                        const size_t n = std::min<size_t>(rows_in_tile, c.ints.size() - row_begin);
                        std::memcpy(dst, c.ints.data() + row_begin, n * sizeof(i64));
                    }
                    break;
                }
                case ColumnType::Float: {
                    if (row_begin < c.floats.size()) {
                        const size_t n = std::min<size_t>(rows_in_tile, c.floats.size() - row_begin);
                        std::memcpy(dst, c.floats.data() + row_begin, n * sizeof(double));
                    }
                    break;
                }
                case ColumnType::Bool: {
                    if (row_begin < c.bools.size()) {
                        const size_t n = std::min<size_t>(rows_in_tile, c.bools.size() - row_begin);
                        std::memcpy(dst, c.bools.data() + row_begin, n * sizeof(u8));
                    }
                    break;
                }
                case ColumnType::String:
                case ColumnType::Ref:
                    break;
            }
        }
    }

    return out;
}

}  // namespace vsl
