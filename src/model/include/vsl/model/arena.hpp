#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i64 = std::int64_t;

inline constexpr u32 kNullId = 0;
inline constexpr u32 kNoOrdinal = 0xFFFFFFFFu;

enum class RefScope : u8 {
    None = 0,       // bare: Health, A.B
    Abs = 1,        // /A/B
    Self = 2,       // .Member
    Outer = 3,      // ..Parent
    RelSelf = 4,    // ./A/B
    RelParent = 5,  // ../P, ../../P (up_levels >= 1)
};

enum class PartSep : u8 {
    First = 0,
    Slash = 1,
    Dot = 2,
};

enum class ContainerKind : u8 {
    Brace = 0,
    Bracket = 1,
    Paren = 2,
};

enum class ContainerRole : u8 {
    Block = 0,
    Object = 1,
    List = 2,
    Params = 3,
    Bag = 4,
};

enum class TailKind : u8 {
    Typed = 0,
    Bind = 1,
    In = 2,
    Out = 3,
    InOut = 4,
    Body = 5,
    Bare = 6,
};

enum class TypeKind : u8 {
    Named = 0,
    Seq = 1,
    Apply = 2,
    Columns = 3,
    Function = 4,
};

enum class ValueKind : u8 {
    Null = 0,
    Int = 1,
    Float = 2,
    String = 3,
    NaN = 4,
    Inf = 5,
    NegInf = 6,
    Ref = 7,
    Container = 8,
    Mount = 9,
    Entry = 10,
    Eval = 11,       // `${ref}` value-position evaluation reference
    DataRef = 12,    // `@...` textual raw data reference with optional digest
};

enum class MountPayloadKind : u8 {
    None = 0,
    Value = 1,
    Container = 2,
    Mount = 3,
};

enum class RefRole : u8 { Head, Type, Value, Eval, Decorator, Target, Metadata };

struct EntryReference {
    u32 ref_id;
    RefRole role;
};

struct Span {
    u32 file = 0;
    u32 offset = 0;
    u32 length = 0;
    u32 line = 0;
};

// Compact source positions after parsing. Mutable access restores the full table.
class SpanTable {
    static constexpr size_t block = 64;
    std::vector<Span> rows_, bases_, overflow_;
    std::vector<u32> codes_;
    void unpack();
public:
    void pack();
    size_t size() const { return codes_.empty() ? rows_.size() : codes_.size(); }
    size_t storage_bytes() const;
    Span operator[](size_t i) const;
    Span& operator[](size_t i) { if (!codes_.empty()) unpack(); return rows_[i]; }
    auto begin() { if (!codes_.empty()) unpack(); return rows_.begin(); }
    auto end() { if (!codes_.empty()) unpack(); return rows_.end(); }
    void resize(size_t n) { if (!codes_.empty()) unpack(); rows_.resize(n); }
    void reserve(size_t n) { if (!codes_.empty()) unpack(); rows_.reserve(n); }
    void emplace_back() { if (!codes_.empty()) unpack(); rows_.emplace_back(); }
    void push_back(Span s) { if (!codes_.empty()) unpack(); rows_.push_back(s); }
};

class StringTable {
    std::string bytes_;
    std::vector<u32> ends_;
public:
    size_t size() const { return ends_.size(); }
    bool empty() const { return ends_.empty(); }
    void clear() { bytes_.clear(); ends_.clear(); }
    void reserve(size_t n) { ends_.reserve(n); }
    void shrink_to_fit() { ends_.shrink_to_fit(); bytes_.shrink_to_fit(); }
    size_t storage_bytes() const { return bytes_.capacity() + ends_.capacity()*sizeof(u32); }
    void emplace_back(std::string_view s);
    void emplace_back(const char* p, size_t n) { emplace_back(std::string_view(p, n)); }
    std::string_view operator[](size_t i) const {
        const auto start = i ? ends_[i-1] : 0;
        return {bytes_.data() + start, ends_[i] - start};
    }
};

struct PartRec {
    PartSep sep = PartSep::First;
    bool quoted = false;
    u32 name = 0;        // StringId (0 = "" for anonymous #N)
    u32 ordinal = kNoOrdinal;
};

struct RefRec {
    RefScope scope = RefScope::None;
    u32 parts_off = 0;   // CHLD offset of PartId
    u32 parts_cnt = 0;
    u32 up_levels = 0;   // >= 1 when scope == RelParent
    u32 span = 0;
};

struct TypeRec {
    TypeKind kind = TypeKind::Named;
    u32 a = 0;
    u32 b = 0;
    u32 c = 0;
    u32 span = 0;
};

struct DataRefRec {
    u32 locator = 0;      // StringId: "#0" | "a9858ab4..." | "textures/icon.png"
    u32 params = 0;       // ContainerId (ContainerKind::Paren), or 0
    u32 digest_algo = 0;  // StringId: "blake3" | "iohash" | "sha256", or 0
    u32 digest_hex = 0;   // StringId: hex digest, or 0
    u32 span = 0;
};

struct ValueRec {
    u64 payload = 0;     // i64 bits / double bits / u32 id
    u32 span = 0;
    ValueKind kind = ValueKind::Null;
};
static_assert(sizeof(ValueRec) == 16, "ValueRec must remain 16 bytes (4 per 64B cache line)");

struct TailRec {
    TailKind kind = TailKind::Bare;
    u32 a = 0;           // TypeId / ValueId / RefId / ContainerId / targets off
    u32 b = 0;           // init TailId / targets cnt
    u32 c = 0;           // out block ContainerId
    u32 span = 0;
};

struct MountRec {
    bool is_ref = false;
    MountPayloadKind payload_kind = MountPayloadKind::None;
    u32 path = 0;        // RefId (0 = default `#[{...}]`)
    u32 payload = 0;     // ValueId / ContainerId / MountId
    u32 span = 0;
};

struct ContainerRec {
    ContainerKind kind = ContainerKind::Brace;
    ContainerRole role = ContainerRole::Block;
    u32 entries_off = 0; // CHLD offset of EntryId
    u32 entries_cnt = 0;
    u32 span = 0;
};

struct EntryRec {
    u32 head = 0;        // RefId (0 = headless)
    u32 typeargs_off = 0;
    u32 typeargs_cnt = 0;
    u32 params = 0;      // ContainerId (0 = no parens)
    u32 tail = 0;        // TailId (0 = none)
    u32 mounts_off = 0;  // CHLD offset of MountId
    u32 mounts_cnt = 0;
    u32 span = 0;
};
static_assert(sizeof(MountRec) == 16, "MountRec must remain 16 bytes");
static_assert(sizeof(ContainerRec) == 16, "ContainerRec must remain 16 bytes");
static_assert(sizeof(EntryRec) == 32, "EntryRec must remain 32 bytes (2 per 64B cache line)");

struct UsingRec {
    u32 ref = 0;         // RefId
    u32 mounts_off = 0;  // CHLD offset of MountId
    u32 mounts_cnt = 0;
};

/// Flat Arena L0 Core Model.
/// All entity arrays reserve index 0 as kNullId.
/// Optional deduplication for clones into a patch payload arena.
///
/// A payload carrying 1,200 edited leaves otherwise stores 1,200 identical type
/// records, tails and values — the arena was 70% of a delta whose op records were
/// only 19%. With this attached, `clone_tail_from` / `clone_value_from` /
/// `clone_type_from` reuse an identical existing object instead of appending a
/// duplicate. Keyed by structural hash, which is what a Merkle hash already is,
/// so the lookup needs no deep comparison.
struct CloneInterner {
    std::unordered_map<u64, u32> tails;
    std::unordered_map<u64, u32> values;
    std::unordered_map<u64, u32> types;
};

class Model {
public:
    /// Set only while building a patch payload; null means plain cloning.
    CloneInterner* clone_interner = nullptr;

public:
    Model();

    u32 intern_string(std::string_view s);
    std::string_view str(u32 id) const;

    /// Register a source file name and return its index for `Span::file`.
    ///
    /// Span carries only a u32 file index, so a Model that spans several files needs a
    /// table to interpret it. Index 0 is the unnamed document and is what a
    /// single-file parse uses; interning "" keeps that slot stable.
    u32 intern_file(std::string_view path);
    std::string_view file_name(u32 file_index) const;

    u32 add_span(const Span& sp);
    u32 add_part(const PartRec& p);
    u32 add_ref(const RefRec& r);
    u32 add_type(const TypeRec& t);
    u32 add_value(const ValueRec& v);
    u32 add_data_ref(const DataRefRec& d);
    u32 add_tail(const TailRec& t);
    u32 add_mount(const MountRec& m);
    u32 add_container(const ContainerRec& c);
    u32 add_entry(const EntryRec& e);

    // Reserve a slot in pre-order before populating children.
    u32 reserve_entry();
    u32 reserve_container();

    // Append a slice of u32 IDs into CHLD, returning (offset, count).
    std::pair<u32, u32> push_chld(const std::vector<u32>& ids);

    // Format a Ref as text (used by logical identity & diagnostics).
    std::string format_ref(u32 ref_id) const;

    /// Non-allocating fast path for the overwhelmingly common reference shape:
    /// a single unquoted bare part with no ordinal, whose text is exactly the
    /// name in the string pool.
    ///
    /// Returns nullopt when the reference needs composition (`A.B`, `/A`,
    /// `../A`, quoted or ordinal parts); the caller must then use `format_ref`.
    /// Hot paths use this to avoid a `std::string` allocation per reference.
    std::optional<std::string_view> ref_simple_name(u32 ref_id) const;

    // Deep clone an Entry (and its entire subtree) from `src` into `this`.
    u32 clone_entry_from(const Model& src, u32 src_entry_id);

    /// Clone everything about an entry EXCEPT its tail, leaving `tail = kNullId`.
    /// A patch that reuses a base tail needs the head, type arguments, params and
    /// mounts in its payload but not the tail.
    u32 clone_entry_shell_from(const Model& src, u32 src_entry_id);
    u32 clone_tail_from(const Model& src, u32 src_tail_id);
    /// The un-interned clone behind `clone_tail_from`.
    u32 clone_tail_from_raw(const Model& src, u32 src_tail_id);
    u32 clone_mount_from(const Model& src, u32 src_mount_id);
    u32 clone_container_from(const Model& src, u32 src_cont_id);
    u32 clone_value_from(const Model& src, u32 src_val_id);
    u32 clone_value_from_raw(const Model& src, u32 src_val_id);
    u32 clone_type_from(const Model& src, u32 src_type_id);
    u32 clone_type_from_raw(const Model& src, u32 src_type_id);
    u32 clone_ref_from(const Model& src, u32 src_ref_id);
    u32 clone_data_ref_from(const Model& src, u32 src_data_ref_id);

    // Structural equality (ignores spans and arena allocation order).
    bool frame_equals(const Model& other) const;
    bool metadata_equals(const Model& other) const;
    void replace_metadata_from(const Model& source_model);
    void disambiguate_metadata(const Model& previous);
    void materialize_metadata(const std::unordered_map<std::string, u32>& imports = {});
    std::vector<u32> expanded_mounts(u32 off, u32 cnt) const;
    std::vector<std::string> metadata_errors() const;
    bool structural_equals(const Model& other) const;

    /// Drop detached entries/containers/spans by cloning only reachable content
    /// into a fresh Model. Preserves package/usings/root order and spans.
    Model compact() const;

    // Keeps all IDs, source positions and detached records. Invalidates borrowed views.
    void trim_storage();
    size_t string_index_bytes() const { return str_index_.capacity()*sizeof(u32); }

    /// Rebuild `str_index_` after bulk-populating `strings` directly (e.g. wire decode).
    void rebuild_str_index();

    /// Unwrap typed initializers. Body includes object/list values and Out blocks.
    u32 initializer_of(const EntryRec& entry) const;
    u32 value_of_entry(const EntryRec& entry) const;
    u32 value_of_entry(u32 entry_id) const;
    u32 body_container_of(const EntryRec& entry) const;
    u32 body_container_of(u32 entry_id) const;
    /// Borrowed view, invalidated by changes to chld. Invalid ranges yield an empty view.
    std::span<const u32> container_entries(u32 container_id) const;

    struct ScopeEntry {
        u32 entry_id;
        u32 parent_id;  // kNullId for document roots
        u32 ordinal;    // list position or kNoOrdinal
    };
    std::string address_segment(u32 entry_id, ContainerKind kind, u32 index) const;
    std::string format_part(const PartRec& part) const;
    std::vector<ScopeEntry> scope_children(std::span<const u32> ids, u32 parent) const;
    std::string scope_name(const ScopeEntry& entry) const;
    /// Preorder over declared entries, excluding metadata bags and argument labels.
    std::vector<ScopeEntry> scope_entries() const;
    /// References belonging to a scope entry, including nested metadata and arguments.
    /// Child declarations are visited separately via scope_entries(). Pass 0 for frame mounts.
    std::vector<EntryReference> entry_references(u32 entry_id) const;

    /// Find the first MountId on `entry_id` matching `mount_name` (empty matches `#[{...}]`).
    /// Returns kNullId when absent.
    u32 find_entry_mount(u32 entry_id, std::string_view mount_name) const;

    /// Single-call canonical metadata lookup: resolve a string field `field_name` inside
    /// decorator `#[Name{ field_name = "..." }]` attached to `entry_id`.
    std::optional<std::string_view> find_mount_string_field(u32 entry_id,
                                                            std::string_view mount_name,
                                                            std::string_view field_name) const;

    // Optional original UTF-8 source (SRCE); never part of structural equality/hash.
    std::string source;

    // Document root fields
    u32 package_ref = 0;
    u32 package_mounts_off = 0;
    u32 package_mounts_cnt = 0;
    std::vector<UsingRec> usings;
    std::vector<u32> metadata_decls;
    std::vector<u32> root_entries;

    // Flat arenas (index 0 = null sentinel)
    StringTable strings;
    /// Source file names indexed by `Span::file`. Empty means single-file.
    std::vector<std::string> files;
    SpanTable spans;
    std::vector<PartRec> parts;
    std::vector<RefRec> refs;
    std::vector<TypeRec> types;
    std::vector<ValueRec> values;
    std::vector<DataRefRec> data_refs;
    std::vector<TailRec> tails;
    std::vector<MountRec> mounts;
    std::vector<ContainerRec> containers;
    std::vector<EntryRec> entries;
    std::vector<u32> chld;

private:
    std::vector<u32> str_index_;
    size_t string_slot(std::string_view s) const;

    bool eq_ref(u32 a, const Model& o, u32 b) const;
    bool eq_type(u32 a, const Model& o, u32 b) const;
    bool eq_value(u32 a, const Model& o, u32 b) const;
    bool eq_data_ref(u32 a, const Model& o, u32 b) const;
    bool eq_tail(u32 a, const Model& o, u32 b) const;
    bool eq_mount(u32 a, const Model& o, u32 b) const;
    bool eq_container(u32 a, const Model& o, u32 b) const;
    bool eq_entry(u32 a, const Model& o, u32 b) const;
};

}  // namespace vsl
