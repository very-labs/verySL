#pragma once

#include "vsl/bind/types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::bind {

enum class KeyedListOpKind : u8 {
    Add,
    Remove,
    Change,
};

struct KeyedListOp {
    KeyedListOpKind kind = KeyedListOpKind::Change;
    u64 id = 0;
    u64 version = 0;
    Value payload;
};

struct KeyedListDiff {
    std::vector<KeyedListOp> ops;

    bool empty() const noexcept { return ops.empty(); }
    size_t size() const noexcept { return ops.size(); }
};

struct KeyedListAdapter {
    std::function<std::optional<u64>(const void*)> container_version;
    std::function<size_t(const void*)> count;
    std::function<std::pair<u64, u64>(const void*, size_t)> item_key;
    std::function<Value(const void*, size_t)> read_item;
    std::function<bool(void*, u64, const Value&)> add_item;
    std::function<bool(void*, u64, const Value&)> update_item;
    std::function<bool(void*, u64)> remove_item;
};

struct KeyedListCallbacks {
    std::function<void(u64, const Value&)> on_added;
    std::function<void(u64)> on_removed;
    std::function<void(u64, const Value&)> on_changed;
};

class KeyedListTracker {
public:
    explicit KeyedListTracker(KeyedListAdapter adapter);

    void capture(const void* container);
    KeyedListDiff diff_and_update(const void* container);
    size_t apply(void* container, const KeyedListDiff& diff, const KeyedListCallbacks& cbs = {});

    size_t tracked_count() const noexcept { return item_versions_.size(); }
    u64 fast_skip_count() const noexcept { return fast_skips_; }

private:
    KeyedListAdapter adapter_;
    std::optional<u64> last_container_version_;
    std::unordered_map<u64, u64> item_versions_;
    std::unordered_map<u64, u64> seen_scratch_;
    u64 fast_skips_ = 0;
};

}  // namespace vsl::bind
