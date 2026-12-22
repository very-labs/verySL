#include "vsl/bind/keyed_list.hpp"

#include <utility>

namespace vsl::bind {

KeyedListTracker::KeyedListTracker(KeyedListAdapter adapter) : adapter_(std::move(adapter)) {}

void KeyedListTracker::capture(const void* container) {
    item_versions_.clear();
    last_container_version_.reset();
    if (!container || !adapter_.count || !adapter_.item_key) return;
    if (adapter_.container_version) {
        last_container_version_ = adapter_.container_version(container);
    }
    const size_t n = adapter_.count(container);
    item_versions_.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const auto [id, ver] = adapter_.item_key(container, i);
        item_versions_[id] = ver;
    }
}

KeyedListDiff KeyedListTracker::diff_and_update(const void* container) {
    KeyedListDiff diff;
    if (!container || !adapter_.count || !adapter_.item_key) return diff;

    if (adapter_.container_version) {
        const auto cur_ver = adapter_.container_version(container);
        if (cur_ver.has_value() && last_container_version_.has_value() && *cur_ver == *last_container_version_) {
            ++fast_skips_;
            return diff;
        }
        last_container_version_ = cur_ver;
    }

    seen_scratch_.clear();
    const size_t n = adapter_.count(container);
    seen_scratch_.reserve(n);

    for (size_t i = 0; i < n; ++i) {
        const auto [id, ver] = adapter_.item_key(container, i);
        seen_scratch_[id] = ver;
        auto it = item_versions_.find(id);
        if (it == item_versions_.end()) {
            Value payload = adapter_.read_item ? adapter_.read_item(container, i) : Value{std::monostate{}};
            diff.ops.push_back(KeyedListOp{KeyedListOpKind::Add, id, ver, std::move(payload)});
        } else if (it->second != ver) {
            Value payload = adapter_.read_item ? adapter_.read_item(container, i) : Value{std::monostate{}};
            diff.ops.push_back(KeyedListOp{KeyedListOpKind::Change, id, ver, std::move(payload)});
        }
    }

    for (const auto& [old_id, old_ver] : item_versions_) {
        (void)old_ver;
        if (!seen_scratch_.contains(old_id)) {
            diff.ops.push_back(KeyedListOp{KeyedListOpKind::Remove, old_id, 0u, Value{std::monostate{}}});
        }
    }

    item_versions_.swap(seen_scratch_);
    return diff;
}

size_t KeyedListTracker::apply(void* container, const KeyedListDiff& diff, const KeyedListCallbacks& cbs) {
    if (!container || diff.empty()) return 0;
    size_t applied = 0;

    for (const auto& op : diff.ops) {
        if (op.kind != KeyedListOpKind::Remove) continue;
        if (adapter_.remove_item && adapter_.remove_item(container, op.id)) {
            item_versions_.erase(op.id);
            ++applied;
            if (cbs.on_removed) cbs.on_removed(op.id);
        }
    }
    for (const auto& op : diff.ops) {
        if (op.kind != KeyedListOpKind::Add) continue;
        if (adapter_.add_item && adapter_.add_item(container, op.id, op.payload)) {
            item_versions_[op.id] = op.version;
            ++applied;
            if (cbs.on_added) cbs.on_added(op.id, op.payload);
        }
    }
    for (const auto& op : diff.ops) {
        if (op.kind != KeyedListOpKind::Change) continue;
        if (adapter_.update_item && adapter_.update_item(container, op.id, op.payload)) {
            item_versions_[op.id] = op.version;
            ++applied;
            if (cbs.on_changed) cbs.on_changed(op.id, op.payload);
        }
    }

    if (adapter_.container_version) {
        last_container_version_ = adapter_.container_version(container);
    }
    return applied;
}

}  // namespace vsl::bind
