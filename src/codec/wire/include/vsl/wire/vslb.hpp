#pragma once
#include <vsl/runtime/mapping.hpp>
#include <optional>

#include "vsl/model/arena.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace vsl::wire {

inline constexpr u32 kFlagHasSource     = 1u << 0;
inline constexpr u32 kFlagHasSpans      = 1u << 1;
inline constexpr u32 kFlagHasIndex      = 1u << 2;
inline constexpr u32 kFlagPositionIndex = 1u << 6;
inline constexpr u32 kFlagHasHashes     = 1u << 4;
inline constexpr u32 kFlagAlignedArrays = 1u << 5;  // 16B-aligned section starts for zero-copy views

bool is_vslb(std::span<const u8> bytes);
bool is_vsld(std::span<const u8> bytes);

enum class IndexKind : u8 {
    Sorted = 0,  // IDX1: deterministic sorted array, O(log n)
    Hash = 1,    // IDX2: open-addressed hash, O(1) average
};

struct EncodeOptions {
    bool include_hashes = true;
    bool include_spans = false;
    bool include_source = false;
    bool include_index = false;
    bool lowered_root_paths = false;  // flat lowered graph heads already carry canonical paths
    IndexKind index_kind = IndexKind::Sorted;
    bool aligned_arrays = true;  // align section starts to 16 bytes & set kFlagAlignedArrays
};

/// Deterministically encode an L0 Model into VSLB binary format.
/// Same logical Model -> identical bytes (independent of arena allocation order).
std::vector<u8> encode(const Model& m, const EncodeOptions& opts = {});

/// Backwards-compatible overload: encode(m, true/false) controls HASH only.
std::vector<u8> encode(const Model& m, bool include_hashes);

/// What to materialise when decoding.
///
/// A "full" artifact carries diagnostic data that most readers never look at: source
/// spans, the original UTF-8 source, file names. Loading those costs a copy each time,
/// so a reader that only wants the tree can skip them. This is the decode-side half of
/// the hot/cold split (the encode side already controls what gets written).
struct DecodeOptions {
    bool decode_spans = true;
    bool decode_source = true;
    u64 max_nodes = ValidateLimits{}.max_nodes;
};

/// Decode a VSLB binary buffer back into an L0 Model.
Model decode(std::span<const u8> bytes);
Model decode(std::span<const u8> bytes, const DecodeOptions& opts);

/// O(1) header + HASH section reader without reconstructing the full Model.
HashTable read_hashes(std::span<const u8> bytes);

/// Zero-copy read-only view over a VSLB buffer (mmap-ready, O(1) open, zero allocations).
class VslbView {
public:
    static VslbView open(std::span<const u8> bytes);

    /// Pre-verify all sections, indices, string bounds, and entry-tree acyclicity in O(n),
    /// returning a verified view ready for check-free traversal. Throws on invalid buffers.
    static VslbView open_verified(std::span<const u8> bytes);

    /// Verify all sections, record indices, string bounds, and DAG acyclicity in O(n).
    /// Returns true on success (marking `verified() == true`); on failure fills `err_out`.
    bool verify(std::string* err_out = nullptr);
    bool verified() const { return verified_; }
    u32 flags() const { return flags_; }
    /// True when the buffer carries `kFlagAlignedArrays` and its base pointer is 16B-aligned.
    bool is_aligned() const { return aligned_; }

    u64 model_hash() const { return model_hash_; }
    u32 string_count() const { return str_count_; }
    u32 entry_count() const { return entry_count_; }
    u32 container_count() const { return container_count_; }
    u32 root_entry_count() const { return root_entry_cnt_; }
    u32 metadata_decl_count() const { return metadata_count_; }
    u32 metadata_decl_id(u32 index) const;
    u32 ref_count() const { return ref_count_; }
    u32 type_count() const { return type_count_; }
    u32 mount_count() const { return mount_count_; }
    u32 package_ref() const { return package_ref_; }
    bool has_hashes() const { return !hash_sec_.empty(); }
    bool has_spans() const { return !span_sec_.empty(); }
    bool has_source() const { return !srce_sec_.empty(); }
    bool has_index() const { return !indx_sec_.empty(); }

    u32 span_count() const;
    Span span_at(u32 span_id) const;

    std::string_view source() const;

    u32 index_count() const;
    /// Binary-search INDX by canonical address; 0 if absent.
    u32 find_entry(std::string_view address) const;

    /// O(1) zero-copy string slice directly into the VSLB buffer.
    std::string_view string_at(u32 string_id) const;

    /// O(1) zero-copy leaf name of a RefId (empty if headless or out of range).
    std::string_view ref_leaf_name(u32 ref_id) const;

    /// Match exactly one named part in the requested scope, including quoted names.
    bool ref_is_single_name(u32 ref_id, RefScope scope) const;

    /// O(1) zero-copy leaf name of an Entry's head RefId (empty if headless).
    std::string_view entry_name(u32 entry_id) const;
    bool entry_has_local_name(u32 entry_id) const;

    /// O(1) zero-copy type name for a Typed entry with a Named type (empty otherwise).
    std::string_view entry_type_name(u32 entry_id) const;

    /// O(1) direct read of Entry's mount count.
    u32 entry_mount_count(u32 entry_id) const;

    /// O(1) direct read of Entry's `index`-th MountId (kNullId if out of range).
    u32 entry_mount_at(u32 entry_id, u32 index) const;

    /// O(1) zero-copy leaf name of a MountId's decorator path (empty for default `#[{...}]`).
    std::string_view mount_name(u32 mount_id) const;
    bool mount_is_ref(u32 mount_id) const;

    /// Zero-copy check whether `entry_id` carries a decorator whose leaf name equals `name`.
    bool entry_has_mount(u32 entry_id, std::string_view name) const;

    /// O(1) direct read of Entry's primary ValueId (following Typed -> init tail if present).
    u32 entry_value_id(u32 entry_id) const;

    /// O(1) direct read of Entry Merkle hash from HASH section (0 if unavailable).
    u64 entry_hash_at(u32 entry_id) const;

    /// O(1) direct read of root entry ID at `idx`.
    u32 root_entry_id(u32 idx) const;

    /// O(1) direct read of Entry's head RefId.
    u32 entry_head_ref(u32 entry_id) const;

    // --- Traversal -----------------------------------------------------------
    // All ids here are LOCAL TO THIS BUFFER. The encoder numbers tails/values in
    // traversal order, so a tail id returned here is not a TailId of a Model built from
    // the same source. Walk the view entirely in its own id space.
    u32 entry_tail(u32 entry_id) const;
    u32 entry_params_container(u32 entry_id) const;

    /// Tail / value / container record counts (view-local ids are 1-based).
    u32 tail_count() const { return tail_count_; }
    u32 value_count() const { return value_count_; }

    u32 tail_kind(u32 tail_id) const;
    u32 tail_field_a(u32 tail_id) const;
    u32 tail_field_b(u32 tail_id) const;
    u32 value_kind(u32 value_id) const;
    u64 value_payload(u32 value_id) const;
    /// Body container reachable from `tail_id`, following Typed into its init tail and
    /// Bind/In/Bare into a Container value. kNullId when there is no body.
    u32 tail_body_container(u32 tail_id) const;

    ContainerKind container_kind(u32 container_id) const;
    u32 container_entry_count(u32 container_id) const;
    u32 container_entry_at(u32 container_id, u32 index) const;

    /// Pre-order entry traversal over all roots and body containers.
    /// Uses a check-free fast path when `verified() == true`; returns false if unverified
    /// (caller should call `verify()` first) or if `fn(entry_id, depth)` returns false to stop early.
    template <typename Fn>
    bool for_each_entry_preorder_verified(Fn&& fn) const {
        if (!verified_) return false;
        struct Frame { u32 entry_id; u32 depth; };
        std::vector<Frame> stack;
        stack.reserve(64);
        for (u32 i = root_entry_cnt_; i > 0; --i) {
            stack.push_back({unchecked_chld_at(root_entry_off_ + i - 1), 0});
        }
        while (!stack.empty()) {
            const Frame cur = stack.back();
            stack.pop_back();
            if (!fn(cur.entry_id, cur.depth)) return false;
            const u32 body = unchecked_entry_body_container(cur.entry_id);
            if (body != kNullId) {
                u32 off = 0;
                u32 cnt = 0;
                unchecked_container_span(body, off, cnt);
                for (u32 j = cnt; j > 0; --j) {
                    stack.push_back({unchecked_chld_at(off + j - 1), cur.depth + 1});
                }
            }
        }
        return true;
    }

private:
    u32 unchecked_chld_at(u32 idx) const noexcept;
    u32 unchecked_entry_body_container(u32 entry_id) const noexcept;
    void unchecked_container_span(u32 container_id, u32& out_off, u32& out_cnt) const noexcept;

    u64 model_hash_ = 0;
    u32 str_count_ = 0;
    u32 str_blob_len_ = 0;
    u32 entry_count_ = 0;
    u32 container_count_ = 0;
    u32 root_entry_off_ = 0;
    u32 root_entry_cnt_ = 0;
    u32 metadata_count_ = 0;
    u32 package_ref_ = 0;
    u32 ref_count_ = 0;
    u32 part_count_ = 0;
    size_t parts_base_ = 0;
    u32 type_count_ = 0;
    u32 mount_count_ = 0;
    u32 chld_count_ = 0;
    u32 flags_ = 0;
    bool verified_ = false;
    bool aligned_ = false;
    std::span<const u8> strt_sec_;
    std::span<const u8> refs_sec_;
    std::span<const u8> type_sec_;
    std::span<const u8> moun_sec_;
    std::span<const u8> entr_sec_;
    std::span<const u8> chld_sec_;
    std::span<const u8> cont_sec_;
    std::span<const u8> tail_sec_;
    std::span<const u8> valu_sec_;
    std::span<const u8> root_sec_;
    std::span<const u8> metadata_sec_;
    u32 tail_count_ = 0;
    u32 value_count_ = 0;
    std::span<const u8> hash_sec_;
    std::span<const u8> span_sec_;
    std::span<const u8> srce_sec_;
    std::span<const u8> indx_sec_;
};

/// Zero-copy cross-platform read-only file mapping (POSIX mmap / Win32 MapViewOfFile).
class MmapFile {
public:
    MmapFile() = default;
    static MmapFile open(const std::string& path);
    bool valid() const { return !bytes().empty(); }
    std::span<const u8> bytes() const { return mapping_ ? mapping_->bytes() : std::span<const u8>{}; }
    size_t size() const { return bytes().size(); }
    void close() { mapping_.reset(); }
private:
    std::optional<runtime::Mapping> mapping_;
};

/// Encode an L0 structural Patch into the compact binary DELT format.
std::vector<u8> encode_patch(const Patch& patch);

/// Decode a binary DELT buffer back into an L0 structural Patch.
Patch decode_patch(std::span<const u8> bytes);

struct ValueDeltaEncodeOptions {
    /// Include `base_hash` and `target_hash` in the DLT3 header (29B header).
    /// Set false for minimal-wire mode (13B header: magic + flags + struct_hash only).
    bool include_hashes = true;
};

/// Check whether `bytes` starts with the zero-redundancy ValueDelta magic ("DLT3").
bool is_value_delta(std::span<const u8> bytes);

/// Encode a structure-shared `ValueDelta` into zero-redundancy binary format ("DLT3"):
/// delta-encoded ULEB128 slot ordinals + compact tagged values (zero paths/keys/types/arena).
std::vector<u8> encode_value_delta(const ValueDelta& delta,
                                   ValueDeltaEncodeOptions opts = {});

/// Decode a binary "DLT3" buffer back into a `ValueDelta`.
ValueDelta decode_value_delta(std::span<const u8> bytes);

}  // namespace vsl::wire
