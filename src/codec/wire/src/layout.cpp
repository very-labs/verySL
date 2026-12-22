#include "vsl/wire/layout.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <unordered_map>

namespace vsl::wire {
namespace {
size_t width(ColumnType t) { return t == ColumnType::Bool ? 1 : 8; }

size_t align_up(size_t n, size_t alignment) {
    if (n > SIZE_MAX - (alignment-1)) throw std::length_error("record alignment overflow");
    return (n + alignment-1) & ~(alignment-1);
}

Scalar get(const Column& c, u32 row) {
    if (c.type == ColumnType::Bool) return c.bool_at(row);
    if (c.type == ColumnType::Float) return c.float_at(row);
    return c.int_at(row);
}

void append(Column& c, std::optional<ValueRec> v) {
    if (v && c.type == ColumnType::Int && v->kind == ValueKind::Int)
        c.ints.push_back(std::bit_cast<i64>(v->payload));
    else if (v && c.type == ColumnType::Float && v->kind == ValueKind::Float)
        c.floats.push_back(std::bit_cast<double>(v->payload));
    else if (v && c.type == ColumnType::Bool && v->kind == ValueKind::Int && v->payload <= 1)
        c.bools.push_back(static_cast<u8>(v->payload));
    else throw std::invalid_argument("expected scalar of declared type for " + c.name);
}

template<class T> bool same(const std::vector<T>& values) {
    return std::all_of(values.begin()+1, values.end(), [&](const T& v) {
        return std::memcmp(&v, &values.front(), sizeof(T)) == 0;
    });
}
}

size_t LayoutPlan::address(u32 row, const Field& field) const {
    const size_t lane = kind_ == LayoutKind::SoA ? row : row % lanes_;
    return (row / lanes_) * stride_ + field.offset + lane * width(field.spec.type);
}

Scalar LayoutPlan::read(std::span<const u8> bytes, u32 row, size_t field) const {
    if (bytes.size() != bytes_) throw std::invalid_argument("layout byte count mismatch");
    if (row >= rows_ || field >= fields_.size()) throw std::out_of_range("layout index");
    const auto& f = fields_[field];
    if (f.constant) return *f.constant;
    const auto* p = bytes.data() + address(row, f);
    if (f.spec.type == ColumnType::Bool) {
        if (*p > 1) throw std::invalid_argument("invalid boolean");
        return *p != 0;
    }
    u64 bits;
    std::memcpy(&bits, p, sizeof(bits));
    if (f.spec.type == ColumnType::Float) return std::bit_cast<double>(bits);
    return std::bit_cast<i64>(bits);
}

std::span<const u8> ScalarTable::bytes() const {
    if (auto* rows = std::get_if<std::vector<u8>>(&data_)) return *rows;
    if (auto* soa = std::get_if<PackedSoaTable>(&data_)) return {soa->aligned_base(), soa->payload_bytes};
    const auto& tiles = std::get<PackedAoSoaTable>(data_);
    return {tiles.aligned_base(), tiles.payload_bytes};
}

ScalarTable ScalarTable::compile(const ModelView& view, u32 parent, std::span<const FieldSpec> schema,
                                 LayoutKind kind, u32 lanes) {
    ScalarTable result;
    auto& plan = result.plan_;
    plan.rows_ = view.child_count(parent);
    plan.kind_ = kind;
    if (!plan.rows_ || schema.empty()) throw std::invalid_argument("empty table or schema");
    ColumnarTable columns;
    columns.row_count = plan.rows_;
    std::unordered_map<std::string_view, size_t> index;
    for (const auto& spec : schema) {
        if (spec.name.empty() || !index.emplace(spec.name, plan.fields_.size()).second)
            throw std::invalid_argument("missing or duplicate schema field");
        if (spec.type != ColumnType::Bool && spec.type != ColumnType::Int && spec.type != ColumnType::Float)
            throw std::invalid_argument("unsupported scalar field " + spec.name);
        plan.fields_.push_back({spec, 0, {}});
        auto& c = columns.columns.emplace_back();
        c.name = spec.name;
        c.type = spec.type;
    }
    for (u32 r = 0; r < plan.rows_; ++r) {
        const auto row = view.child_at(parent, r);
        if (!row || view.child_count(row) != schema.size()) throw std::invalid_argument("row field count mismatch");
        for (u32 i = 0; i < schema.size(); ++i) {
            const auto entry = view.child_at(row, i);
            auto it = index.find(view.name(entry));
            if (it == index.end()) throw std::invalid_argument("unexpected row field");
            auto& c = columns.columns[it->second];
            if (c.row_count != r) throw std::invalid_argument("duplicate row field " + c.name);
            append(c, view.value(entry));
            ++c.row_count;
        }
    }
    if (kind == LayoutKind::SoA || kind == LayoutKind::AoSoA) {
        for (size_t i = 0; i < schema.size(); ++i) {
            auto& c = columns.columns[i];
            const bool constant = c.type == ColumnType::Int ? same(c.ints) :
                                  c.type == ColumnType::Float ? same(c.floats) : same(c.bools);
            if (constant) {
                plan.fields_[i].constant = get(c, 0);
                c.constant = true;
            }
        }
        if (kind == LayoutKind::SoA) {
            auto packed = pack_soa_columns(columns);
            for (size_t i = 0; i < schema.size(); ++i) plan.fields_[i].offset = packed.columns[i].data_offset;
            result.data_ = std::move(packed);
        } else {
            auto packed = pack_aosoa_columns(columns, lanes);
            plan.lanes_ = packed.tile_width;
            plan.stride_ = packed.tile_stride_bytes;
            for (size_t i = 0; i < schema.size(); ++i) plan.fields_[i].offset = packed.columns[i].in_tile_offset;
            result.data_ = std::move(packed);
        }
    } else {
        if (kind != LayoutKind::Compact && kind != LayoutKind::Native) throw std::invalid_argument("unknown layout");
        size_t alignment = 1;
        for (auto& f : plan.fields_) {
            const auto n = width(f.spec.type);
            const auto a = kind == LayoutKind::Compact || n == 1 ? 1 :
                           f.spec.type == ColumnType::Int ? alignof(i64) : alignof(double);
            alignment = std::max(alignment, a);
            f.offset = align_up(plan.stride_, a);
            if (f.offset > SIZE_MAX - n) throw std::length_error("record size overflow");
            plan.stride_ = f.offset + n;
        }
        plan.stride_ = align_up(plan.stride_, alignment);
        if (plan.rows_ > SIZE_MAX / plan.stride_) throw std::length_error("table size overflow");
        auto& bytes = std::get<std::vector<u8>>(result.data_);
        bytes.resize(plan.stride_ * plan.rows_);
        for (u32 r = 0; r < plan.rows_; ++r) {
            for (size_t i = 0; i < schema.size(); ++i) {
                auto* dst = bytes.data() + plan.address(r, plan.fields_[i]);
                const auto& c = columns.columns[i];
                if (c.type == ColumnType::Bool) *dst = c.bools[r];
                else if (c.type == ColumnType::Float) std::memcpy(dst, &c.floats[r], sizeof(double));
                else std::memcpy(dst, &c.ints[r], sizeof(i64));
            }
        }
    }
    plan.bytes_ = result.bytes().size();
    return result;
}
} // namespace vsl::wire
