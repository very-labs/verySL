#include "vsl/bind/batch.hpp"

#include <algorithm>
#include <utility>

namespace vsl::bind {

SyncBatch::SyncBatch(MergeStrategy strategy) noexcept : default_strategy_(strategy) {}

void SyncBatch::set_field_merger(FieldId field_id, FieldMergeFn merger) {
    field_mergers_[field_id] = std::move(merger);
}

void SyncBatch::set_field_merger(std::string_view field_path, FieldMergeFn merger) {
    set_field_merger(make_field_id(field_path), std::move(merger));
}

u64 SyncBatch::field_merge_key(const FieldDelta& fd) noexcept {
    if (fd.field_id != 0) return fd.field_id;
    if (!fd.field_path.empty()) return make_field_id(fd.field_path);
    return (u64{1} << 63) | static_cast<u64>(fd.field_index);
}

void SyncBatch::merge_delta(ObjectId object_id, ObjectSlot& oslot, ObjectDiff& odiff, FieldDelta&& delta) {
    const u64 key = field_merge_key(delta);
    auto fit = oslot.field_slot.find(key);
    if (fit == oslot.field_slot.end()) {
        const size_t pos = odiff.fields.size();
        if (delta.field_index != kInvalidFieldIndex) odiff.mask.set(delta.field_index);
        oslot.field_slot.emplace(key, pos);
        odiff.fields.push_back(std::move(delta));
        return;
    }

    ++coalesced_count_;
    FieldDelta& existing = odiff.fields[fit->second];
    FieldId fid = existing.field_id != 0 ? existing.field_id : delta.field_id;
    if (fid == 0) {
        if (!existing.field_path.empty()) fid = make_field_id(existing.field_path);
        else if (!delta.field_path.empty()) fid = make_field_id(delta.field_path);
    }
    auto mit = field_mergers_.find(fid);
    if (mit != field_mergers_.end() && mit->second) {
        existing.value = mit->second(object_id, existing, delta);
        return;
    }
    if (default_strategy_ == MergeStrategy::LastWriteWins) {
        existing.value = std::move(delta.value);
        if (existing.field_index == kInvalidFieldIndex && delta.field_index != kInvalidFieldIndex) {
            existing.field_index = delta.field_index;
            odiff.mask.set(delta.field_index);
        }
        if (existing.field_id == 0) existing.field_id = delta.field_id;
        if (existing.field_path.empty()) existing.field_path = std::move(delta.field_path);
    }
}

void SyncBatch::append_field(ObjectId object_id, TypeId type_id, FieldDelta delta) {
    auto [it, inserted] = objects_.emplace(object_id, ObjectSlot{});
    if (inserted) {
        it->second.diff_index = diff_view_.objects.size();
        ObjectDiff od;
        od.object_id = object_id;
        od.type_id = type_id;
        diff_view_.objects.push_back(std::move(od));
    }
    ObjectDiff& odiff = diff_view_.objects[it->second.diff_index];
    if (odiff.type_id == 0 && type_id != 0) odiff.type_id = type_id;
    merge_delta(object_id, it->second, odiff, std::move(delta));
}

void SyncBatch::append(const SyncDiff& diff) {
    for (const auto& obj : diff.objects) {
        for (const auto& fd : obj.fields) {
            append_field(obj.object_id, obj.type_id, fd);
        }
    }
}

void SyncBatch::append(SyncDiff&& diff) {
    for (auto& obj : diff.objects) {
        for (auto& fd : obj.fields) {
            append_field(obj.object_id, obj.type_id, std::move(fd));
        }
    }
}

void SyncBatch::append_list_diff(ObjectId object_id, FieldId field_id, std::string field_path, KeyedListDiff diff) {
    if (diff.empty()) return;
    for (auto& entry : list_entries_) {
        if (entry.object_id == object_id && entry.field_id == field_id && entry.field_path == field_path) {
            entry.diff.ops.insert(entry.diff.ops.end(),
                                  std::make_move_iterator(diff.ops.begin()),
                                  std::make_move_iterator(diff.ops.end()));
            return;
        }
    }
    list_entries_.push_back(ListBatchEntry{object_id, field_id, std::move(field_path), std::move(diff)});
}

void SyncBatch::filter(const BatchFilterFn& predicate) {
    if (!predicate) return;
    SyncDiff rebuilt;
    std::unordered_map<ObjectId, ObjectSlot> new_objects;
    for (auto& obj : diff_view_.objects) {
        ObjectDiff kept;
        kept.object_id = obj.object_id;
        kept.type_id = obj.type_id;
        ObjectSlot oslot;
        for (auto& fd : obj.fields) {
            if (!predicate(obj.object_id, obj.type_id, fd)) continue;
            const u64 key = field_merge_key(fd);
            oslot.field_slot.emplace(key, kept.fields.size());
            if (fd.field_index != kInvalidFieldIndex) kept.mask.set(fd.field_index);
            kept.fields.push_back(std::move(fd));
        }
        if (!kept.fields.empty()) {
            oslot.diff_index = rebuilt.objects.size();
            new_objects.emplace(kept.object_id, std::move(oslot));
            rebuilt.objects.push_back(std::move(kept));
        }
    }
    diff_view_ = std::move(rebuilt);
    objects_ = std::move(new_objects);
}

void SyncBatch::clear() {
    diff_view_.objects.clear();
    objects_.clear();
    list_entries_.clear();
    coalesced_count_ = 0;
}

size_t SyncBatch::field_count() const noexcept {
    return diff_view_.field_count();
}

SyncDiff SyncBatch::build() const {
    return diff_view_;
}

SyncDiff SyncBatch::take() {
    SyncDiff out = std::move(diff_view_);
    diff_view_.objects.clear();
    objects_.clear();
    coalesced_count_ = 0;
    return out;
}

std::vector<ListBatchEntry> SyncBatch::take_list_entries() {
    std::vector<ListBatchEntry> out = std::move(list_entries_);
    list_entries_.clear();
    return out;
}

void BatchDispatcher::register_extension(BatchExtension ext) {
    if (!ext.name.empty()) {
        auto it = std::find_if(extensions_.begin(), extensions_.end(),
                               [&](const BatchExtension& e) { return e.name == ext.name; });
        if (it != extensions_.end()) {
            *it = std::move(ext);
        } else {
            extensions_.push_back(std::move(ext));
        }
    } else {
        extensions_.push_back(std::move(ext));
    }
    std::stable_sort(extensions_.begin(), extensions_.end(),
                     [](const BatchExtension& a, const BatchExtension& b) {
                         return a.priority > b.priority;
                     });
}

bool BatchDispatcher::has_extension(std::string_view name) const {
    return std::any_of(extensions_.begin(), extensions_.end(),
                       [&](const BatchExtension& e) { return e.name == name; });
}

std::vector<std::string> BatchDispatcher::extension_names() const {
    std::vector<std::string> out;
    out.reserve(extensions_.size());
    for (const auto& e : extensions_) out.push_back(e.name);
    return out;
}

bool BatchDispatcher::remove_extension(std::string_view name) {
    const auto old_size = extensions_.size();
    extensions_.erase(
        std::remove_if(extensions_.begin(), extensions_.end(),
                       [&](const BatchExtension& e) { return e.name == name; }),
        extensions_.end());
    return extensions_.size() != old_size;
}

ApplyReport BatchDispatcher::flush_to_sink(MemorySink& sink, const ApplyOptions& opts) {
    SyncDiff diff = batch_.take();
    auto lists = batch_.take_list_entries();
    for (auto& ext : extensions_) {
        if (ext.before_flush) ext.before_flush(diff);
    }
    for (auto& ext : extensions_) {
        if (ext.on_flush) ext.on_flush(diff, lists);
    }
    ApplyReport report = sink.apply(diff, opts);
    for (auto& ext : extensions_) {
        if (ext.after_apply) ext.after_apply(report);
    }
    return report;
}

ApplyReport BatchDispatcher::flush_to_bridge(SyncBridge& bridge, const ApplyOptions& opts) {
    SyncDiff diff = batch_.take();
    auto lists = batch_.take_list_entries();
    for (auto& ext : extensions_) {
        if (ext.before_flush) ext.before_flush(diff);
    }
    for (auto& ext : extensions_) {
        if (ext.on_flush) ext.on_flush(diff, lists);
    }
    ApplyReport report = bridge.apply(diff, opts);
    for (auto& ext : extensions_) {
        if (ext.after_apply) ext.after_apply(report);
    }
    return report;
}

void BatchDispatcher::flush_to_extensions() {
    SyncDiff diff = batch_.take();
    auto lists = batch_.take_list_entries();
    for (auto& ext : extensions_) {
        if (ext.before_flush) ext.before_flush(diff);
    }
    for (auto& ext : extensions_) {
        if (ext.on_flush) ext.on_flush(diff, lists);
    }
}

}  // namespace vsl::bind
