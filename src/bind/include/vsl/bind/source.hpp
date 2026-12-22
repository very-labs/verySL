#pragma once

#include "vsl/bind/layout.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::bind {

struct SourceObjectView {
    ObjectId id = 0;
    TypeId type_id = 0;
    std::string_view type_name;
    InterestMask interest = kInterestAll;
    u32 poll_interval_ticks = 1;
    float priority = 1.0f;
    bool dormant = false;
    const void* instance = nullptr;
};

using SourceFilterFn = std::function<bool(const SourceObjectView&)>;
using ConstInstanceResolverFn = std::function<const void*()>;

struct SourceBindOptions {
    InterestMask interest = kInterestAll;
    u32 poll_interval_ticks = 1;
    bool capture_initial_shadow = true;
    ConstInstanceResolverFn instance_resolver;
    float priority = 1.0f;
    bool dormant = false;
    u32 auto_dormant_after_idle_polls = 0;
    u32 max_backoff_ticks = 0;
};

struct PollOptions {
    InterestMask interest = kInterestAll;
    GroupId required_group = 0;
    u64 tick = 0;
    size_t max_watch_objects = 0;
    bool dirty_only = false;
    bool force_full_scan = false;
    SchedulePolicy schedule = SchedulePolicy::RoundRobin;
    float delta_time = 1.0f;
    SourceFilterFn filter;
};

struct ObserverConfig {
    InterestMask interest = kInterestAll;
    std::vector<GroupId> groups;
    SourceFilterFn filter;
};

struct ConstColumnView {
    const void* data = nullptr;
    size_t stride = 0;
    FieldKind kind = FieldKind::F32;
};

struct ConstChunkView {
    ChunkId chunk_id = 0;
    const ObjectId* entity_ids = nullptr;
    const ConstColumnView* columns = nullptr;
    size_t column_count = 0;
    size_t row_count = 0;
    std::optional<u64> chunk_version;
};

struct ChunkPollOptions {
    InterestMask interest = kInterestAll;
    bool capture_if_new = true;
    bool emit_initial_if_new = false;
};

class MemorySource {
public:
    MemorySource() = default;

    bool bind(ObjectId id, SharedTypeLayout layout, const void* instance, SourceBindOptions opts = {});
    bool unbind(ObjectId id);
    bool has(ObjectId id) const noexcept;
    size_t object_count() const noexcept { return id_to_slot_.size(); }
    size_t shadow_bytes_allocated() const noexcept;

    bool set_interest(ObjectId id, InterestMask interest);
    bool set_poll_interval(ObjectId id, u32 poll_interval_ticks);
    bool set_instance(ObjectId id, const void* instance);
    bool set_priority(ObjectId id, float priority);
    bool set_dormant(ObjectId id, bool dormant);
    bool wake(ObjectId id) { return set_dormant(id, false); }
    bool is_dormant(ObjectId id) const noexcept;

    bool add_to_group(ObjectId id, GroupId group);
    bool remove_from_group(ObjectId id, GroupId group);
    bool is_in_group(ObjectId id, GroupId group) const noexcept;
    void clear_group(GroupId group);

    ObserverId create_observer(ObserverConfig cfg = {});
    bool update_observer(ObserverId observer_id, ObserverConfig cfg);
    bool destroy_observer(ObserverId observer_id);
    SyncDiff drain_observer(ObserverId observer_id);

    void mark_dirty(ObjectId id, u32 field_index);
    void mark_dirty(ObjectId id, std::string_view field_path);
    void mark_object_dirty(ObjectId id);

    bool sync_shadow(ObjectId id);
    bool sync_shadow_field(ObjectId id, u32 field_index);
    bool sync_shadow_field(ObjectId id, std::string_view field_path);

    SyncDiff poll(const PollOptions& opts = {});

    SyncDiff poll_chunk(const ColumnLayout& layout,
                        const ConstChunkView& chunk,
                        const ChunkPollOptions& opts = {});
    bool sync_chunk_shadow(const ColumnLayout& layout, const ConstChunkView& chunk);
    bool remove_chunk(ChunkId chunk_id);
    u64 chunk_fast_skip_count() const noexcept { return chunk_fast_skips_; }

    const void* resolve_instance(ObjectId id) const;
    SharedTypeLayout object_layout(ObjectId id) const;

private:
    struct ShadowSlab {
        size_t stride = 0;
        std::vector<u8> bytes;
        std::vector<u32> free_indices;

        u32 allocate();
        void release(u32 idx);
        u8* ptr(u32 idx) noexcept { return bytes.data() + static_cast<size_t>(idx) * stride; }
        const u8* ptr(u32 idx) const noexcept { return bytes.data() + static_cast<size_t>(idx) * stride; }
    };

    struct HotSlot {
        bool occupied = false;
        ObjectId id = 0;
        TypeId type_id = 0;
        u32 slab_index = kInvalidSlotIndex;
        const void* instance = nullptr;
        InterestMask interest = kInterestAll;
        u32 effective_interval_ticks = 1;
        u32 idle_polls = 0;
        float priority = 1.0f;
        float accumulated_priority = 0.0f;
        u64 last_polled_tick = 0;
        bool has_polled = false;
        bool dormant = false;
        bool full_dirty = false;
    };

    struct ColdSlot {
        SharedTypeLayout layout;
        ConstInstanceResolverFn instance_resolver;
        u32 poll_interval_ticks = 1;
        u32 max_backoff_ticks = 0;
        u32 auto_dormant_after_idle_polls = 0;
        std::vector<u8> shadow_valid;
        std::vector<u64> span_versions;
        std::vector<u8> span_version_valid;
        ChangeMask dirty_mask;
        ChangeMask initial_synced_mask;
    };

    struct BitSet {
        std::vector<u64> words;

        void ensure(size_t idx) {
            const size_t w = idx / 64u;
            if (w >= words.size()) words.resize(w + 1u, 0u);
        }
        void set(size_t idx) {
            ensure(idx);
            words[idx / 64u] |= (u64{1} << (idx & 63u));
        }
        void reset(size_t idx) noexcept {
            const size_t w = idx / 64u;
            if (w < words.size()) words[w] &= ~(u64{1} << (idx & 63u));
        }
        bool test(size_t idx) const noexcept {
            const size_t w = idx / 64u;
            if (w >= words.size()) return false;
            return (words[w] & (u64{1} << (idx & 63u))) != 0;
        }
        void clear() noexcept {
            for (u64& w : words) w = 0;
        }
        bool any() const noexcept {
            for (u64 w : words) {
                if (w != 0) return true;
            }
            return false;
        }
        template <class Fn>
        void for_each_set(Fn&& fn) const {
            for (size_t wi = 0; wi < words.size(); ++wi) {
                u64 w = words[wi];
                const size_t base = wi * 64u;
                while (w != 0) {
                    const size_t bit = static_cast<size_t>(std::countr_zero(w));
                    fn(static_cast<u32>(base + bit));
                    w &= (w - 1u);
                }
            }
        }
    };

    struct ObserverState {
        ObserverId id = 0;
        ObserverConfig cfg;
        std::unordered_map<u32, ObjectDiff> pending_by_slot;
    };

    struct ChunkColumnShadow {
        FieldKind kind = FieldKind::F32;
        std::vector<u8> pod_bytes;
        std::vector<ShadowDigest> digests;
    };

    struct ChunkShadowState {
        TypeId layout_id = 0;
        size_t row_count = 0;
        std::vector<ObjectId> entity_ids;
        std::optional<u64> last_version;
        std::vector<ChunkColumnShadow> columns;
    };

    u32 find_slot(ObjectId id) const noexcept;
    const void* resolve_slot_ptr(u32 slot) const;
    SourceObjectView make_view(u32 slot, const void* ptr) const noexcept;
    u8* shadow_ptr(u32 slot) noexcept;
    const u8* shadow_ptr(u32 slot) const noexcept;

    void capture_field_from_owner(u32 slot, u8* slab_base, const FieldBinding& field, const void* owner);
    bool compare_and_update_field(u32 slot,
                                  u8* slab_base,
                                  const FieldBinding& field,
                                  const void* owner,
                                  bool force_emit,
                                  Value& out_value);
    void scan_slot(u32 slot,
                   InterestMask interest,
                   bool full_scan,
                   bool dirty_only,
                   u64 tick,
                   bool from_watch,
                   SyncDiff& out);
    void fanout_diff_to_observers(u32 slot, const ObjectDiff& diff);

    void capture_chunk_state(const ColumnLayout& layout,
                             const ConstChunkView& chunk,
                             ChunkShadowState& state);

    std::vector<HotSlot> hot_;
    std::vector<ColdSlot> cold_;
    std::vector<u32> free_slots_;
    std::unordered_map<ObjectId, u32> id_to_slot_;
    std::unordered_map<TypeId, ShadowSlab> slabs_;

    BitSet active_bits_;
    BitSet dirty_bits_;
    BitSet watch_bits_;
    BitSet scanned_bits_;

    u32 watch_cursor_ = 0;
    std::unordered_map<GroupId, BitSet> groups_;
    ObserverId next_observer_id_ = 1;
    std::unordered_map<ObserverId, ObserverState> observers_;

    std::unordered_map<ChunkId, ChunkShadowState> chunk_shadows_;
    std::vector<u32> chunk_diff_rows_scratch_;
    std::vector<u8> span_resolved_scratch_;
    std::vector<u8> span_skipped_scratch_;
    std::vector<const void*> span_owners_scratch_;
    u64 chunk_fast_skips_ = 0;
};

}  // namespace vsl::bind
