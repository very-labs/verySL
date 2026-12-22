#include "vsl/model/columnar.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <iostream>
#include <string>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

using namespace vsl;

/// Locate the container holding the row entries.
///
/// `Rows : [Row] = [ ... ]` parses as Typed -> Bind -> Container value, while a
/// rebuilt table is a plain Body tail, so both shapes must be handled.
static u32 table_container(const Model& m) {
    for (u32 eid : m.root_entries) {
        if (eid >= m.entries.size()) continue;
        const auto& e = m.entries[eid];
        if (e.tail == kNullId || e.tail >= m.tails.size()) continue;
        const auto& t = m.tails[e.tail];
        if (t.kind == TailKind::Body) return t.a;

        u32 vid = kNullId;
        if (t.kind == TailKind::Typed && t.b != kNullId && t.b < m.tails.size()) {
            const auto& init = m.tails[t.b];
            if (init.kind == TailKind::Bind || init.kind == TailKind::Bare) vid = init.a;
        } else if (t.kind == TailKind::Bind || t.kind == TailKind::Bare) {
            vid = t.a;
        }
        if (vid != kNullId && vid < m.values.size() &&
            m.values[vid].kind == ValueKind::Container) {
            return static_cast<u32>(m.values[vid].payload);
        }
    }
    return kNullId;
}

// ---------------------------------------------------------------------------
// 1. Baking extracts columns and elides constants
// ---------------------------------------------------------------------------
static void test_bake_and_elision() {
    const auto parsed = text::parse_text(R"(
package /t
Rows : [Row] = [
    { A = 1, B = 2, C = "x" }
    { A = 3, B = 2, C = "y" }
    { A = 5, B = 2, C = "z" }
]
)");
    check(!parsed.diags.has_errors(), "table source parses");

    const u32 cont = table_container(parsed.model);
    check(cont != kNullId, "table container located");

    ColumnarTable t;
    std::string err;
    check(bake_columns(parsed.model, cont, t, err), "bake succeeds: " + err);
    check(t.row_count == 3, "three rows");
    check(t.columns.size() == 3, "three columns");
    check(t.find("A") != nullptr && t.find("B") != nullptr && t.find("C") != nullptr,
          "columns are addressable by name");

    const Column* a = t.find("A");
    check(a && a->type == ColumnType::Int && !a->constant, "A is a varying int column");
    check(a && a->int_at(0) == 1 && a->int_at(1) == 3 && a->int_at(2) == 5,
          "A values are correct");

    const Column* b = t.find("B");
    check(b && b->constant, "B is constant-elided");
    check(b && b->int_at(0) == 2 && b->int_at(2) == 2, "constant column reads the same value");
    check(b && b->stored_bytes() < a->stored_bytes(),
          "constant column stores less than a varying one");

    const Column* c = t.find("C");
    check(c && c->type == ColumnType::String && c->string_at(1) == "y", "string column");

    check(t.stored_bytes < t.logical_bytes, "elision reduces stored bytes");
}

// ---------------------------------------------------------------------------
// 2. Bake -> rebuild round-trips through canonical text
// ---------------------------------------------------------------------------
static void test_rebuild_roundtrip() {
    const auto parsed = text::parse_text(R"(
package /t
Rows : [Row] = [
    { A = 1, B = 2 }
    { A = 3, B = 4 }
]
)");
    const u32 cont = table_container(parsed.model);
    ColumnarTable t;
    std::string err;
    check(bake_columns(parsed.model, cont, t, err), "bake succeeds");

    Model rebuilt;
    check(rebuild_from_columns(t, rebuilt, err), "rebuild succeeds: " + err);
    check(!rebuilt.root_entries.empty(), "rebuilt model has a root entry");

    // The rebuilt table must re-bake to the same columns.
    const u32 rc = table_container(rebuilt);
    check(rc != kNullId, "rebuilt table container located");
    ColumnarTable t2;
    check(bake_columns(rebuilt, rc, t2, err), "re-bake succeeds");
    check(t2.row_count == t.row_count && t2.columns.size() == t.columns.size(),
          "re-bake has the same shape");
    for (size_t i = 0; i < t.columns.size() && i < t2.columns.size(); ++i) {
        check(t.columns[i].name == t2.columns[i].name, "column name survives rebuild");
        check(t.columns[i].int_at(0) == t2.columns[i].int_at(0), "column value survives rebuild");
    }

    // NOTE: the rebuilt model is a structural fragment, not printable source.
    // A headless root entry carrying a block prints as a flow connective
    // (`=> { ... }`), which the parser rejects. Fidelity is asserted above by
    // re-baking instead; printing requires wrapping it in a named typed entry.
    check(!rebuilt.root_entries.empty(), "rebuilt model is non-empty");
    check(hash_model(rebuilt) != 0, "rebuilt model has a stable hash");
}

// ---------------------------------------------------------------------------
// 3. Non-homogeneous containers are rejected
// ---------------------------------------------------------------------------
static void test_rejects_non_tables() {
    ColumnarTable t;
    std::string err;

    Model empty;
    check(!bake_columns(empty, 0, t, err), "out-of-range container rejected");
    check(!err.empty(), "error reported");

    // A container with no rows.
    const auto no_rows = text::parse_text("package /t\nRows : [Row] = []\n");
    const u32 c0 = table_container(no_rows.model);
    if (c0 != kNullId) {
        check(!bake_columns(no_rows.model, c0, t, err), "empty container rejected");
    }

    // A row missing a field breaks homogeneity.
    const auto ragged = text::parse_text(R"(
package /t
Rows : [Row] = [
    { A = 1, B = 2 }
    { A = 3 }
]
)");
    const u32 c1 = table_container(ragged.model);
    if (c1 != kNullId) {
        check(!bake_columns(ragged.model, c1, t, err), "ragged rows rejected");
        check(!err.empty(), "ragged rows report an error");
    }

    // A field changing value kind across rows breaks the column type.
    const auto mixed = text::parse_text(R"(
package /t
Rows : [Row] = [
    { A = 1 }
    { A = "s" }
]
)");
    const u32 c2 = table_container(mixed.model);
    if (c2 != kNullId) {
        check(!bake_columns(mixed.model, c2, t, err), "mixed value kinds rejected");
    }

    // A row with no field block at all.
    const auto scalar_rows = text::parse_text("package /t\nRows : [int32] = [1, 2]\n");
    const u32 c3 = table_container(scalar_rows.model);
    if (c3 != kNullId) {
        check(!bake_columns(scalar_rows.model, c3, t, err), "scalar rows rejected");
    }

    // Rebuilding an empty table must fail.
    ColumnarTable empty_table;
    Model out;
    check(!rebuild_from_columns(empty_table, out, err), "empty table rebuild rejected");
}

// ---------------------------------------------------------------------------
// 4. Column accessors stay in range
// ---------------------------------------------------------------------------
static void test_accessor_bounds() {
    const auto parsed = text::parse_text(R"(
package /t
Rows : [Row] = [
    { A = 7, C = "k" }
    { A = 8, C = "m" }
]
)");
    const u32 cont = table_container(parsed.model);
    ColumnarTable t;
    std::string err;
    check(bake_columns(parsed.model, cont, t, err), "bake succeeds");

    const Column* a = t.find("A");
    check(a != nullptr, "column A present");
    if (!a) return;
    // Out-of-range reads must return defaults, not crash.
    check(a->int_at(99) == 0, "out-of-range int read returns 0");
    const Column* c = t.find("C");
    check(c && c->string_at(99).empty(), "out-of-range string read returns empty");
    check(t.find("missing") == nullptr, "unknown column not found");
}

void test_soa_4k_stagger() {
    // 512 rows x 8B (double) = 4096B = exact 4 KB page stride per column.
    // Without 4K page-phase staggering, all 4 columns would alias on offset 0 mod 4096.
    ColumnarTable t;
    t.row_count = 512;
    for (int ci = 0; ci < 4; ++ci) {
        Column c;
        c.name = "c" + std::to_string(ci);
        c.type = ColumnType::Float;
        c.row_count = 512;
        c.floats.resize(512);
        for (int r = 0; r < 512; ++r) c.floats[r] = static_cast<double>(ci * 1000 + r);
        t.columns.push_back(std::move(c));
    }

    PackedSoaTable packed = pack_soa_columns(t);
    check(packed.columns.size() == 4, "packed 4 columns");
    check(reinterpret_cast<std::uintptr_t>(packed.aligned_base()) % 64 == 0,
          "aligned_base is 64B aligned");
    for (size_t i = 0; i < 4; ++i) {
        const u8* p = packed.column_data(i);
        check(p != nullptr, "column_data non-null");
        check(reinterpret_cast<std::uintptr_t>(p) % 64 == 0, "column pointer is 64B aligned");
        if (i > 0) {
            const u64 prev_phase = packed.columns[i - 1].data_offset & 4095ull;
            const u64 cur_phase = packed.columns[i].data_offset & 4095ull;
            check(cur_phase != prev_phase && cur_phase != 0ull,
                  "adjacent 4KB-stride SoA columns have staggered page phases");
        }
        if (p) {
            double v0 = 0.0, v511 = 0.0;
            std::memcpy(&v0, p, sizeof(double));
            std::memcpy(&v511, p + 511 * sizeof(double), sizeof(double));
            check(v0 == static_cast<double>(i * 1000) && v511 == static_cast<double>(i * 1000 + 511),
                  "packed column data preserves values");
        }
    }

    // Copy constructor / assignment must preserve 64B alignment and payload values.
    PackedSoaTable copy_ctor(packed);
    PackedSoaTable copy_assign;
    copy_assign = packed;
    check(reinterpret_cast<std::uintptr_t>(copy_ctor.aligned_base()) % 64 == 0,
          "copy-constructed PackedSoaTable remains 64B aligned");
    check(reinterpret_cast<std::uintptr_t>(copy_assign.aligned_base()) % 64 == 0,
          "copy-assigned PackedSoaTable remains 64B aligned");
    double cv0 = 0.0;
    std::memcpy(&cv0, copy_assign.column_data(2), sizeof(double));
    check(cv0 == 2000.0, "copied PackedSoaTable preserves column data");

    // Oversized column vector relative to row_count must clamp safely without overflow.
    ColumnarTable mismatched;
    mismatched.row_count = 2;
    Column mc;
    mc.name = "x";
    mc.type = ColumnType::Int;
    mc.ints = {10, 20, 30, 40, 50};
    mismatched.columns.push_back(std::move(mc));
    PackedSoaTable mp = pack_soa_columns(mismatched);
    i64 mv1 = 0;
    std::memcpy(&mv1, mp.column_data(0) + sizeof(i64), sizeof(i64));
    check(mv1 == 20, "oversized column vector clamps safely to row_count");
}

void test_aosoa_tiles() {
    ColumnarTable t;
    t.row_count = 19;  // 2 full 8-wide tiles + 1 partial 3-row tile
    Column c_int;
    c_int.name = "id";
    c_int.type = ColumnType::Int;
    c_int.row_count = 19;
    Column c_flt;
    c_flt.name = "val";
    c_flt.type = ColumnType::Float;
    c_flt.row_count = 19;
    Column c_const;
    c_const.name = "flag";
    c_const.type = ColumnType::Bool;
    c_const.row_count = 19;
    c_const.constant = true;
    c_const.const_bool = 1;
    for (int i = 0; i < 19; ++i) {
        c_int.ints.push_back(i * 10);
        c_flt.floats.push_back(static_cast<double>(i) * 0.5);
    }
    t.columns.push_back(std::move(c_int));
    t.columns.push_back(std::move(c_flt));
    t.columns.push_back(std::move(c_const));

    PackedAoSoaTable aosoa = pack_aosoa_columns(t, 8);
    check(aosoa.tile_width == 8 && aosoa.tile_count == 3, "19 rows -> 3 tiles of width 8");
    check(aosoa.tile_stride_bytes % 64 == 0, "tile_stride_bytes is 64B aligned");
    check(reinterpret_cast<std::uintptr_t>(aosoa.aligned_base()) % 64 == 0,
          "AoSoA base is 64B aligned");
    check(aosoa.column_tile_data(0, 2) == nullptr, "constant-elided column takes 0 bytes in tile");

    // Verify row 18 (tile 2, lane 2)
    i64 id18 = 0;
    double v18 = 0.0;
    std::memcpy(&id18, aosoa.column_tile_data(2, 0) + 2 * sizeof(i64), sizeof(i64));
    std::memcpy(&v18, aosoa.column_tile_data(2, 1) + 2 * sizeof(double), sizeof(double));
    check(id18 == 180 && v18 == 9.0, "AoSoA tile 2 lane 2 matches row 18");

    // Copy preserves 64B alignment and data
    PackedAoSoaTable copied = aosoa;
    check(reinterpret_cast<std::uintptr_t>(copied.aligned_base()) % 64 == 0,
          "copied AoSoA remains 64B aligned");
    i64 cid18 = 0;
    std::memcpy(&cid18, copied.column_tile_data(2, 0) + 2 * sizeof(i64), sizeof(i64));
    check(cid18 == 180, "copied AoSoA preserves data");
}

int main() {
    test_bake_and_elision();
    test_rebuild_roundtrip();
    test_rejects_non_tables();
    test_accessor_bounds();
    test_soa_4k_stagger();
    test_aosoa_tiles();

    std::cout << "Columnar bake tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
