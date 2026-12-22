#pragma once

#include "vsl/bind/bridge.hpp"
#include "vsl/bind/keyed_list.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::bind {

enum class MergeStrategy : u8 {
    LastWriteWins,
    FirstWriteWins,
};

struct ListBatchEntry {
    ObjectId object_id = 0;
    FieldId field_id = 0;
    std::string field_path;
    KeyedListDiff diff;
};

using FieldMergeFn = std::function<Value(ObjectId, const FieldDelta& existing, const FieldDelta& incoming)>;
using BatchFilterFn = std::function<bool(ObjectId, TypeId, const FieldDelta&)>;
using BatchTransformFn = std::function<void(SyncDiff&)>;
using BatchConsumerFn = std::function<void(const SyncDiff&, const std::vector<ListBatchEntry>&)>;

struct BatchExtension {
    std::string name;
    BatchTransformFn before_flush;
    BatchConsumerFn on_flush;
    std::function<void(const ApplyReport&)> after_apply;
    i32 priority = 0;
};

class SyncBatch {
public:
    explicit SyncBatch(MergeStrategy strategy = MergeStrategy::LastWriteWins) noexcept;

    void set_default_strategy(MergeStrategy strategy) noexcept { default_strategy_ = strategy; }
    void set_field_merger(FieldId field_id, FieldMergeFn merger);
    void set_field_merger(std::string_view field_path, FieldMergeFn merger);
    void clear_field_mergers() { field_mergers_.clear(); }

    void append(const SyncDiff& diff);
    void append(SyncDiff&& diff);
    void append_field(ObjectId object_id, TypeId type_id, FieldDelta delta);
    void append_list_diff(ObjectId object_id, FieldId field_id, std::string field_path, KeyedListDiff diff);

    void filter(const BatchFilterFn& predicate);
    void clear();

    bool empty() const noexcept { return objects_.empty() && list_entries_.empty(); }
    size_t object_count() const noexcept { return objects_.size(); }
    size_t field_count() const noexcept;
    size_t list_diff_count() const noexcept { return list_entries_.size(); }
    size_t coalesced_count() const noexcept { return coalesced_count_; }

    const SyncDiff& peek_diff() const noexcept { return diff_view_; }
    const std::vector<ListBatchEntry>& list_entries() const noexcept { return list_entries_; }

    SyncDiff build() const;
    SyncDiff take();
    std::vector<ListBatchEntry> take_list_entries();

private:
    struct ObjectSlot {
        size_t diff_index = 0;
        std::unordered_map<u64, size_t> field_slot;
    };

    static u64 field_merge_key(const FieldDelta& fd) noexcept;
    void merge_delta(ObjectId object_id, ObjectSlot& oslot, ObjectDiff& odiff, FieldDelta&& delta);

    MergeStrategy default_strategy_ = MergeStrategy::LastWriteWins;
    std::unordered_map<FieldId, FieldMergeFn> field_mergers_;
    SyncDiff diff_view_;
    std::unordered_map<ObjectId, ObjectSlot> objects_;
    std::vector<ListBatchEntry> list_entries_;
    size_t coalesced_count_ = 0;
};

class BatchDispatcher {
public:
    SyncBatch& batch() noexcept { return batch_; }
    const SyncBatch& batch() const noexcept { return batch_; }

    void register_extension(BatchExtension ext);
    bool remove_extension(std::string_view name);
    bool has_extension(std::string_view name) const;
    std::vector<std::string> extension_names() const;
    void clear_extensions() { extensions_.clear(); }
    size_t extension_count() const noexcept { return extensions_.size(); }

    void enqueue(const SyncDiff& diff) { batch_.append(diff); }
    void enqueue(SyncDiff&& diff) { batch_.append(std::move(diff)); }
    void enqueue_list(ObjectId object_id, FieldId field_id, std::string path, KeyedListDiff diff) {
        batch_.append_list_diff(object_id, field_id, std::move(path), std::move(diff));
    }

    ApplyReport flush_to_sink(MemorySink& sink, const ApplyOptions& opts = {});
    ApplyReport flush_to_bridge(SyncBridge& bridge, const ApplyOptions& opts = {});
    void flush_to_extensions();

private:
    SyncBatch batch_;
    std::vector<BatchExtension> extensions_;
};

}  // namespace vsl::bind
