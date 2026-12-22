#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/model/hash.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vsl {

enum class PatchOpKind : u8 {
    SetPackage = 0,
    SetUsings = 1,
    InsertEntry = 2,
    DeleteEntry = 3,
    ReplaceEntry = 4,
    SetMounts = 5,
    SetTail = 6,
    Reorder = 7,
    /// Move an entry from one container to another without re-encoding it.
    ///
    /// A block move is otherwise emitted as N DeleteEntry plus N InsertEntry ops,
    /// which for a 1,500-child block produced 3,000 ops and a delta LARGER than
    /// the whole document. One MoveEntry replaces all of them.
    MoveEntry = 8,
    /// Change only an entry's declared type, keeping its body.
    ///
    /// A plain SetTail would re-encode the whole body, so changing the type on a
    /// 1,500-child block cost 174 KB.
    SetType = 9,
};

/// Sentinel for `PatchOp::shared_tail`: no sharing, the payload is complete.
inline constexpr u32 kNoSharedTail = 0xFFFFFFFFu;

struct PatchOp {
    PatchOpKind op = PatchOpKind::ReplaceEntry;
    std::string path;               // canonical container path, "" = root, "/Panel"
    std::string src_path;           // MoveEntry: container the entry comes from
    /// Base entry id the op targets (Delete / Replace / SetTail / SetType / SetMounts).
    ///
    /// apply_patch copies the base, so base entry ids stay valid for the whole run.
    /// Locating by id is ORDER-INDEPENDENT, which a container position is not: nested
    /// container recursion and move collapsing can run ops for another container
    /// first, shifting the positions this op was measured against.
    u32 entry_id = kNullId;
    /// MoveEntry: base entry id of the entry being moved (its source identity).
    u32 src_entry_id = kNullId;
    u32 index = 0;                  // insertion index
    u32 payload_id = 0;             // EntryId / TailId / Mounts container in Patch::arena
    u32 payload_cnt = 0;            // mounts count when op == SetMounts
    std::vector<std::string> order; // unused for Reorder
    /// Reorder: for each position in the new order, the index of that entry in the
    /// container as it exists immediately BEFORE the reorder runs.
    std::vector<u32> perm;
    /// When set, the entry's TAIL is taken from `Patch::shared_tails[shared_tail]`
    /// in the base model instead of from the payload arena. This is what lets a
    /// patch reuse structure the base already holds — copying or moving a large
    /// block costs a name and a reference, not a re-encoding of the block.
    u32 shared_tail = kNoSharedTail;
};

struct DiffStats {
    u64 skipped_subtrees = 0;
    u64 compared_entries = 0;
};

struct Patch {
    u64 base_hash = 0;
    u64 target_hash = 0;
    std::vector<PatchOp> ops;
    Model payload_arena;            // self-contained payloads for ops
    /// Base paths whose tails ops may reference through `PatchOp::shared_tail`.
    std::vector<std::string> shared_tails;
    DiffStats stats;

    /// Index a base path for sharing, returning its slot.
    u32 add_shared_tail(std::string path) {
        for (u32 i = 0; i < shared_tails.size(); ++i) {
            if (shared_tails[i] == path) return i;
        }
        shared_tails.push_back(std::move(path));
        return static_cast<u32>(shared_tails.size() - 1);
    }
};

/// Compute an identity-aligned O(changed) structural diff between two Models.
Patch diff_models(const Model& old_m, const Model& new_m);

/// Apply a Patch to `base`, returning the resulting Model.
/// Throws std::runtime_error on base_hash / target_hash mismatch.
Model apply_patch(const Model& base, const Patch& patch);

/// Build the inverse of `patch` so that applying it to the patched Model
/// restores `base` exactly. `base` must be the Model `patch` was computed from.
///
/// The inverse is derived op-by-op from a forward simulation rather than by
/// re-diffing, so it preserves the forward patch's granularity. `base_hash` and
/// `target_hash` are swapped, so `apply_patch` validation still applies.
Patch invert_patch(const Model& base, const Patch& patch);

std::string format_patch(const Patch& patch);

// ---------------------------------------------------------------------------
// Zero-Redundancy Structure-Shared Value Delta (`DLT3`)
// ---------------------------------------------------------------------------
// When both endpoints already hold an identical structural skeleton (verified
// by `hash_structure(m)`), every leaf value has a deterministic pre-order slot
// ordinal `0..N-1`. A `ValueDelta` encodes ONLY `(slot_id, new_value)` pairs —
// zero path strings, zero key names, zero type metadata, zero arena headers.

struct ValueDeltaEntry {
    u32 slot_id = 0;
    ValueKind kind = ValueKind::Null;
    i64 int_val = 0;        // Int
    double float_val = 0.0; // Float
    std::string str_val;    // String
    // Ref / Eval structured representation (100% lossless RefRec)
    RefScope ref_scope = RefScope::None;
    u32 ref_up_levels = 0;
    struct RefPartData {
        PartSep sep = PartSep::First;
        bool quoted = false;
        u32 ordinal = kNoOrdinal;
        std::string text;
    };
    std::vector<RefPartData> ref_parts;
};

enum class ContainerDeltaKind : u8 {
    Truncate = 0,         // shrink container to `new_count` entries (2 varints, zero arena)
    AppendBareLeaves = 1, // append bare leaf entries (e.g. list items `[10, 20]` -> `[10, 20, 30]`)
    ReplaceEntries = 2,   // replace container entries with `payload_arena` root entries (zero path string)
};

struct ContainerDeltaOp {
    u32 container_id = 0;  // deterministic pre-order container ordinal in base (0..C-1)
    ContainerDeltaKind kind = ContainerDeltaKind::Truncate;
    u32 new_count = 0;                       // for Truncate
    std::vector<ValueDeltaEntry> bare_items; // for AppendBareLeaves (slot_id unused)
    Model replacement_entries;               // for ReplaceEntries (stored in root_entries)
};

struct ValueDelta {
    u64 struct_hash = 0;  // hash_structure(base) — must match on apply
    u64 base_hash = 0;    // optional (0 = unchecked)
    u64 target_hash = 0;  // optional (0 = unchecked)
    std::vector<ValueDeltaEntry> changes;      // sorted by slot_id ascending
    std::vector<ContainerDeltaOp> container_ops; // optional nested container resizes/replacements (zero paths!)
};

/// Compute an XXH3-64 hash of `m`'s structural skeleton (package, usings, mounts,
/// entry heads, typeargs, params, container kinds/counts, tail kinds, declared types),
/// ignoring all leaf value payloads.
u64 hash_structure(const Model& m);

/// Compute a zero-redundancy value-only delta when `old_m` and `new_m` share the exact
/// same structure (`hash_structure` and leaf slot layout match).
/// Supports arbitrary nested structs, nested fixed-length containers, and mount values.
/// Returns `std::nullopt` if any structural change occurred (use `try_diff_compact` or `diff_models`).
std::optional<ValueDelta> try_diff_values(const Model& old_m, const Model& new_m);

/// Compute a zero-redundancy delta when `old_m` and `new_m` share the same outer skeleton,
/// ALSO supporting nested container resizes (append/truncate/replace) addressed by compact
/// pre-order `container_id` with zero path strings.
/// Returns `std::nullopt` only if the root frame (package/usings/root entry count) differs.
std::optional<ValueDelta> try_diff_compact(const Model& old_m, const Model& new_m);

/// Apply a `ValueDelta` (leaf updates + optional nested container ops) to `base`.
/// Throws `std::runtime_error` on struct_hash / base_hash / target_hash / slot mismatch.
Model apply_value_delta(const Model& base, const ValueDelta& delta);

/// Build the exact inverse of a leaf-only `ValueDelta` against `base` in O(changed).
ValueDelta invert_value_delta(const Model& base, const ValueDelta& delta);

}  // namespace vsl
