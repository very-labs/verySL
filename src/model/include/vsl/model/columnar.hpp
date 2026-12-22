#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace vsl {

enum class ColumnType : u8 { Int, Float, Bool, String, Ref };

/// One column of a baked table.
///
/// A column whose every row holds the same value is marked `constant` and keeps
/// a single value instead of an array, so a mostly-default table costs almost
/// nothing per row.
struct Column {
    std::string name;
    ColumnType type = ColumnType::Int;
    u32 row_count = 0;
    bool constant = false;

    std::vector<i64> ints;
    std::vector<double> floats;
    std::vector<u8> bools;
    std::vector<std::string> strings;  // per-row string / ref text

    // Values kept when `constant` is true.
    i64 const_int = 0;
    double const_float = 0.0;
    u8 const_bool = 0;
    std::string const_str;

    /// Value at `row`, honouring constant elision.
    i64 int_at(u32 row) const;
    double float_at(u32 row) const;
    bool bool_at(u32 row) const;
    const std::string& string_at(u32 row) const;

    u64 stored_bytes() const;
};

struct ColumnarTable {
    std::vector<Column> columns;
    u32 row_count = 0;
    u64 logical_bytes = 0;  // bytes an equivalent AoS row list would hold
    u64 stored_bytes = 0;   // bytes actually kept after constant elision

    const Column* find(std::string_view name) const;
};

/// Bake a homogeneous record container into columns.
///
/// The container's entries are rows; each row's body children are
/// `name = value` fields. Every row must expose the same field set and each
/// field must keep one value kind across all rows.
///
/// Returns false and fills `err` when the container is not a homogeneous table.
bool bake_columns(const Model& m, u32 container_id, ColumnarTable& out, std::string& err);

/// Rebuild an AoS Model from a baked table: a container of row entries whose
/// body children are `name = value`.
///
/// The result is a structural fragment intended for round-tripping the table
/// (re-baking it yields the same columns). It is NOT guaranteed to be
/// printable as canonical source: a headless root entry carrying a block is
/// rendered by the printer as a flow connective, which the parser rejects.
/// Wrap it in a named typed entry before printing.
bool rebuild_from_columns(const ColumnarTable& t, Model& out, std::string& err);

/// Descriptor for one numeric/bool column inside a 64B-aligned packed SoA slab.
struct PackedSoaColumnDesc {
    std::string name;
    ColumnType type = ColumnType::Int;
    u32 elem_size = 0;
    u64 data_offset = 0;  // byte offset from aligned base (64B-aligned, 4K-phase staggered)
    u64 byte_size = 0;    // 64B tail-padded byte size (0 when constant-elided or non-POD)
    bool constant = false;
};

/// Contiguous 64B-aligned SoA buffer for SIMD-friendly scanning of scalar columns.
/// Adjacent active columns automatically stagger their low-12-bit (4 KB page) phase
/// by 64 bytes to prevent x86 4K aliasing false store-forwarding stalls on power-of-two row counts.
struct PackedSoaTable {
    static constexpr size_t kAlignBytes = 64;

    std::vector<PackedSoaColumnDesc> columns;
    u32 row_count = 0;
    std::vector<u8> storage;  // over-allocated by kAlignBytes so aligned_base() is 64B-aligned
    size_t aligned_offset = 0;
    size_t payload_bytes = 0;

    PackedSoaTable() = default;
    PackedSoaTable(PackedSoaTable&&) noexcept = default;
    PackedSoaTable& operator=(PackedSoaTable&&) noexcept = default;
    PackedSoaTable(const PackedSoaTable& other);
    PackedSoaTable& operator=(const PackedSoaTable& other);

    const u8* aligned_base() const noexcept {
        return storage.empty() ? nullptr : (storage.data() + aligned_offset);
    }

    /// Pointer to column `col_idx` data (nullptr if out of range, constant-elided, or non-POD).
    const u8* column_data(size_t col_idx) const noexcept {
        if (col_idx >= columns.size()) return nullptr;
        const auto& d = columns[col_idx];
        if (d.constant || d.byte_size == 0 || storage.empty()) return nullptr;
        return aligned_base() + d.data_offset;
    }
};

/// Pack scalar columns (`Int`, `Float`, `Bool`) from a `ColumnarTable` into a 64B-aligned,
/// 4K-aliasing-staggered contiguous SoA buffer.
PackedSoaTable pack_soa_columns(const ColumnarTable& t);

/// Descriptor for one active scalar column inside an AoSoA SIMD tile.
struct PackedAoSoaColumnDesc {
    std::string name;
    ColumnType type = ColumnType::Int;
    u32 elem_size = 0;
    u32 in_tile_offset = 0;  // byte offset of this column slice within each tile
    bool constant = false;
};

/// 64B-aligned AoSoA (Array-of-Structures-of-Arrays) tiled table:
/// packs `tile_width` (power-of-two, default 8) contiguous rows per active scalar column
/// into each 64B-aligned tile for L1 spatial locality + SIMD full-lane vectorization.
struct PackedAoSoaTable {
    static constexpr size_t kAlignBytes = 64;

    std::vector<PackedAoSoaColumnDesc> columns;
    u32 row_count = 0;
    u32 tile_width = 8;
    u32 tile_count = 0;
    u32 tile_stride_bytes = 0;  // 64B-aligned byte stride per tile
    std::vector<u8> storage;
    size_t aligned_offset = 0;
    size_t payload_bytes = 0;

    PackedAoSoaTable() = default;
    PackedAoSoaTable(PackedAoSoaTable&&) noexcept = default;
    PackedAoSoaTable& operator=(PackedAoSoaTable&&) noexcept = default;
    PackedAoSoaTable(const PackedAoSoaTable& other);
    PackedAoSoaTable& operator=(const PackedAoSoaTable& other);

    const u8* aligned_base() const noexcept {
        return storage.empty() ? nullptr : (storage.data() + aligned_offset);
    }

    const u8* tile_data(u32 tile_idx) const noexcept {
        if (tile_idx >= tile_count || storage.empty()) return nullptr;
        return aligned_base() + static_cast<size_t>(tile_idx) * tile_stride_bytes;
    }

    const u8* column_tile_data(u32 tile_idx, size_t col_idx) const noexcept {
        if (tile_idx >= tile_count || col_idx >= columns.size() || storage.empty()) return nullptr;
        const auto& d = columns[col_idx];
        if (d.constant || d.elem_size == 0) return nullptr;
        return tile_data(tile_idx) + d.in_tile_offset;
    }
};

/// Pack scalar columns from `t` into 64B-aligned AoSoA tiles of width `tile_width`
/// (clamped to power-of-two in [4, 64], default 8).
PackedAoSoaTable pack_aosoa_columns(const ColumnarTable& t, u32 tile_width = 8);

}  // namespace vsl
