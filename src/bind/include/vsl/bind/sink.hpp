#pragma once

#include "vsl/bind/layout.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::bind {

struct SinkObjectView {
    ObjectId id = 0;
    TypeId type_id = 0;
    std::string_view type_name;
    InterestMask interest = kInterestAll;
    void* instance = nullptr;
};

using SinkFilterFn = std::function<bool(const SinkObjectView&)>;
using InstanceResolverFn = std::function<void*()>;

struct SinkBindOptions {
    InterestMask interest = kInterestAll;
    InstanceResolverFn instance_resolver;
};

enum class PreApplyDecision : u8 {
    Accept,
    Reject,
    Modified,
};

struct ApplyOptions {
    InterestMask interest = kInterestAll;
    GroupId required_group = 0;
    bool enforce_direction = true;
    bool record_inverse = false;
    u32 max_cascade_depth = 4;
    SinkFilterFn filter;
};

struct ApplyReport {
    size_t objects_touched = 0;
    size_t fields_applied = 0;
    size_t fields_rejected = 0;
    size_t fields_skipped = 0;
    size_t actions_invoked = 0;
    size_t derived_dirty_marked = 0;
    SyncDiff inverse_diff;
};

struct MutableColumnView {
    void* data = nullptr;
    size_t stride = 0;
    FieldKind kind = FieldKind::F32;
};

struct MutableChunkView {
    ChunkId chunk_id = 0;
    const ObjectId* entity_ids = nullptr;
    const MutableColumnView* columns = nullptr;
    size_t column_count = 0;
    size_t row_count = 0;
};

struct ChunkSyncEvent {
    ChunkId chunk_id = 0;
    TypeId layout_id = 0;
    ChangeMask changed_rows;
    size_t fields_applied = 0;
};

struct EchoHooks {
    std::function<void(ObjectId, u32 field_index)> on_field_written;
    std::function<void(ObjectId)> on_object_shadow_sync;
    std::function<void(ObjectId, u32 field_index)> on_derived_dirty;
};

class MemorySink;

class ApplyContext {
public:
    ApplyContext(MemorySink& sink, ApplyReport& report, u32 cascade_depth, u32 max_cascade_depth) noexcept;

    void* object_ptr(ObjectId id) const;
    bool sync_shadow(ObjectId id);
    bool sync_shadow_field(ObjectId id, u32 field_index);
    bool sync_shadow_field(ObjectId id, std::string_view field_path);
    bool mark_derived_dirty(ObjectId id, u32 field_index);
    bool mark_derived_dirty(ObjectId id, std::string_view field_path);
    bool invoke_action(std::string_view action_name, ObjectId id, const Value& payload = {});
    u32 cascade_depth() const noexcept { return cascade_depth_; }

private:
    MemorySink& sink_;
    ApplyReport& report_;
    u32 cascade_depth_ = 0;
    u32 max_cascade_depth_ = 4;
};

struct FieldChangeEvent {
    ObjectId object_id = 0;
    TypeId type_id = 0;
    void* instance = nullptr;
    const FieldBinding* field = nullptr;
    Value old_value;
    Value new_value;
};

struct PrefixChangeEvent {
    ObjectId object_id = 0;
    TypeId type_id = 0;
    void* instance = nullptr;
    std::string_view prefix;
    ChangeMask changed_mask;
};

struct ObjectSyncEvent {
    ObjectId object_id = 0;
    TypeId type_id = 0;
    void* instance = nullptr;
    const TypeLayout* layout = nullptr;
    ChangeMask changed_mask;
};

using PreApplyHookFn = std::function<PreApplyDecision(const FieldChangeEvent&, Value& mutable_new_value)>;
using FieldPostHookFn = std::function<void(const FieldChangeEvent&, ApplyContext&)>;
using PrefixPostHookFn = std::function<void(const PrefixChangeEvent&, ApplyContext&)>;
using ObjectPostHookFn = std::function<void(const ObjectSyncEvent&, ApplyContext&)>;
using CommitPostHookFn = std::function<void(const ApplyReport&, ApplyContext&)>;
using ChunkPostHookFn = std::function<void(const ChunkSyncEvent&)>;
using ActionFn = std::function<void(ObjectId, void*, const Value&, ApplyContext&)>;

class MemorySink {
public:
    MemorySink() = default;

    bool bind(ObjectId id, SharedTypeLayout layout, void* instance, SinkBindOptions opts = {});
    bool unbind(ObjectId id);
    bool has(ObjectId id) const noexcept;
    size_t object_count() const noexcept { return id_to_slot_.size(); }

    bool set_interest(ObjectId id, InterestMask interest);
    bool set_instance(ObjectId id, void* instance);

    bool add_to_group(ObjectId id, GroupId group);
    bool remove_from_group(ObjectId id, GroupId group);
    bool is_in_group(ObjectId id, GroupId group) const noexcept;
    void clear_group(GroupId group);

    void set_echo_hooks(EchoHooks hooks);

    ApplyReport apply(const SyncDiff& diff, const ApplyOptions& opts = {});
    ApplyReport apply_chunk(const ColumnLayout& layout,
                            const MutableChunkView& chunk,
                            const SyncDiff& diff,
                            const ApplyOptions& opts = {});

    bool is_applying() const noexcept { return applying_depth_ > 0; }

    void on_pre_apply(TypeId type_id, FieldId field_id, PreApplyHookFn hook);
    void on_field_changed(TypeId type_id, FieldId field_id, FieldPostHookFn hook);
    void on_prefix_changed(TypeId type_id, std::string prefix, PrefixPostHookFn hook);
    void on_object_synced(TypeId type_id, ObjectPostHookFn hook);
    void on_commit(CommitPostHookFn hook);
    void on_chunk_synced(TypeId layout_id, ChunkPostHookFn hook);
    void register_action(std::string name, ActionFn action);

    void* resolve_instance(ObjectId id) const;
    SharedTypeLayout object_layout(ObjectId id) const;

private:
    friend class ApplyContext;

    struct Slot {
        bool occupied = false;
        ObjectId id = 0;
        SharedTypeLayout layout;
        void* instance = nullptr;
        InstanceResolverFn instance_resolver;
        InterestMask interest = kInterestAll;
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
    };

    struct FieldHookKey {
        TypeId type_id = 0;
        FieldId field_id = 0;
        bool operator==(const FieldHookKey& other) const noexcept = default;
    };

    struct FieldHookKeyHash {
        size_t operator()(const FieldHookKey& k) const noexcept {
            return static_cast<size_t>(k.type_id ^ (k.field_id * 0x9E3779B97F4A7C15ull));
        }
    };

    struct PrefixHookEntry {
        TypeId type_id = 0;
        std::string prefix;
        PrefixPostHookFn hook;
    };

    struct ApplyingGuard {
        u32& depth;
        explicit ApplyingGuard(u32& d) noexcept : depth(d) { ++depth; }
        ~ApplyingGuard() { --depth; }
    };

    u32 find_slot(ObjectId id) const noexcept;
    void* resolve_slot_ptr(u32 slot) const;
    SinkObjectView make_view(u32 slot, void* ptr) const noexcept;
    PreApplyDecision run_pre_apply_hooks(const FieldChangeEvent& ev, Value& mutable_new_value) const;
    bool has_pre_hooks(TypeId type_id, FieldId field_id) const noexcept;
    bool has_field_post_hooks(TypeId type_id, FieldId field_id) const noexcept;

    std::vector<Slot> slots_;
    std::vector<u32> free_slots_;
    std::unordered_map<ObjectId, u32> id_to_slot_;
    std::unordered_map<GroupId, BitSet> groups_;

    u32 applying_depth_ = 0;
    EchoHooks echo_;

    std::unordered_map<FieldHookKey, std::vector<PreApplyHookFn>, FieldHookKeyHash> pre_apply_hooks_;
    std::unordered_map<FieldHookKey, std::vector<FieldPostHookFn>, FieldHookKeyHash> field_post_hooks_;
    std::vector<PrefixHookEntry> prefix_hooks_;
    std::unordered_map<TypeId, std::vector<ObjectPostHookFn>> object_post_hooks_;
    std::vector<CommitPostHookFn> commit_hooks_;
    std::unordered_map<TypeId, std::vector<ChunkPostHookFn>> chunk_post_hooks_;
    std::unordered_map<std::string, ActionFn> actions_;
};

}  // namespace vsl::bind
