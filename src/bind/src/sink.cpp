#include "vsl/bind/sink.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

namespace vsl::bind {

namespace {

template <class T>
T read_pod(const void* ptr) noexcept {
    T val{};
    std::memcpy(&val, ptr, sizeof(T));
    return val;
}

template <class T>
void write_pod(void* ptr, T val) noexcept {
    std::memcpy(ptr, &val, sizeof(T));
}

bool matches_prefix(std::string_view path, std::string_view prefix) noexcept {
    if (prefix.empty()) return false;
    if (path == prefix) return true;
    return path.size() > prefix.size() &&
           path.compare(0, prefix.size(), prefix) == 0 &&
           path[prefix.size()] == '.';
}

Value read_mut_column_value(const ColumnDesc& col, const MutableColumnView& view, size_t row) {
    if (col.kind == FieldKind::Custom) {
        if (!col.codec.read_row) return Value{};
        return col.codec.read_row(view.data, row, view.stride);
    }
    const auto* addr = static_cast<const u8*>(view.data) + row * view.stride;
    switch (col.kind) {
        case FieldKind::Bool: return Value{read_pod<u8>(addr) != 0};
        case FieldKind::I32: return Value{static_cast<i64>(read_pod<i32>(addr))};
        case FieldKind::I64: return Value{read_pod<i64>(addr)};
        case FieldKind::U32: return Value{static_cast<u64>(read_pod<u32>(addr))};
        case FieldKind::U64: return Value{read_pod<u64>(addr)};
        case FieldKind::F32: return Value{static_cast<double>(read_pod<float>(addr))};
        case FieldKind::F64: return Value{read_pod<double>(addr)};
        case FieldKind::String: return Value{*reinterpret_cast<const std::string*>(addr)};
        case FieldKind::Bytes: return Value{*reinterpret_cast<const std::vector<u8>*>(addr)};
        case FieldKind::Custom: return Value{};
    }
    return Value{};
}

bool write_mut_column_value(const ColumnDesc& col, const MutableColumnView& view, size_t row, const Value& value) {
    if (col.kind == FieldKind::Custom) {
        if (!col.codec.write_row) return false;
        return col.codec.write_row(view.data, row, view.stride, value);
    }
    auto* addr = static_cast<u8*>(view.data) + row * view.stride;
    switch (col.kind) {
        case FieldKind::Bool: {
            if (const auto* b = std::get_if<bool>(&value)) {
                write_pod<u8>(addr, *b ? 1u : 0u);
                return true;
            }
            if (const auto* i = std::get_if<i64>(&value)) {
                write_pod<u8>(addr, *i != 0 ? 1u : 0u);
                return true;
            }
            return false;
        }
        case FieldKind::I32: {
            if (const auto* i = std::get_if<i64>(&value)) {
                if (*i < std::numeric_limits<i32>::min() || *i > std::numeric_limits<i32>::max()) return false;
                write_pod<i32>(addr, static_cast<i32>(*i));
                return true;
            }
            return false;
        }
        case FieldKind::I64: {
            if (const auto* i = std::get_if<i64>(&value)) {
                write_pod<i64>(addr, *i);
                return true;
            }
            return false;
        }
        case FieldKind::U32: {
            if (const auto* u = std::get_if<u64>(&value)) {
                if (*u > std::numeric_limits<u32>::max()) return false;
                write_pod<u32>(addr, static_cast<u32>(*u));
                return true;
            }
            if (const auto* i = std::get_if<i64>(&value)) {
                if (*i < 0 || static_cast<u64>(*i) > std::numeric_limits<u32>::max()) return false;
                write_pod<u32>(addr, static_cast<u32>(*i));
                return true;
            }
            return false;
        }
        case FieldKind::U64: {
            if (const auto* u = std::get_if<u64>(&value)) {
                write_pod<u64>(addr, *u);
                return true;
            }
            if (const auto* i = std::get_if<i64>(&value)) {
                if (*i < 0) return false;
                write_pod<u64>(addr, static_cast<u64>(*i));
                return true;
            }
            return false;
        }
        case FieldKind::F32: {
            if (const auto* d = std::get_if<double>(&value)) {
                write_pod<float>(addr, static_cast<float>(*d));
                return true;
            }
            if (const auto* i = std::get_if<i64>(&value)) {
                write_pod<float>(addr, static_cast<float>(*i));
                return true;
            }
            return false;
        }
        case FieldKind::F64: {
            if (const auto* d = std::get_if<double>(&value)) {
                write_pod<double>(addr, *d);
                return true;
            }
            if (const auto* i = std::get_if<i64>(&value)) {
                write_pod<double>(addr, static_cast<double>(*i));
                return true;
            }
            return false;
        }
        case FieldKind::String: {
            if (const auto* s = std::get_if<std::string>(&value)) {
                *reinterpret_cast<std::string*>(addr) = *s;
                return true;
            }
            return false;
        }
        case FieldKind::Bytes: {
            if (const auto* b = std::get_if<std::vector<u8>>(&value)) {
                *reinterpret_cast<std::vector<u8>*>(addr) = *b;
                return true;
            }
            if (const auto* s = std::get_if<std::string>(&value)) {
                auto* dst = reinterpret_cast<std::vector<u8>*>(addr);
                dst->assign(reinterpret_cast<const u8*>(s->data()),
                            reinterpret_cast<const u8*>(s->data()) + s->size());
                return true;
            }
            return false;
        }
        case FieldKind::Custom:
            return false;
    }
    return false;
}

}  // namespace

ApplyContext::ApplyContext(MemorySink& sink,
                           ApplyReport& report,
                           u32 cascade_depth,
                           u32 max_cascade_depth) noexcept
    : sink_(sink),
      report_(report),
      cascade_depth_(cascade_depth),
      max_cascade_depth_(max_cascade_depth) {}

void* ApplyContext::object_ptr(ObjectId id) const {
    return sink_.resolve_instance(id);
}

bool ApplyContext::sync_shadow(ObjectId id) {
    if (!sink_.echo_.on_object_shadow_sync) return false;
    sink_.echo_.on_object_shadow_sync(id);
    return true;
}

bool ApplyContext::sync_shadow_field(ObjectId id, u32 field_index) {
    if (!sink_.echo_.on_field_written) return false;
    sink_.echo_.on_field_written(id, field_index);
    return true;
}

bool ApplyContext::sync_shadow_field(ObjectId id, std::string_view field_path) {
    auto layout = sink_.object_layout(id);
    if (!layout) return false;
    const u32 idx = layout->find_by_path(field_path);
    if (idx == kInvalidFieldIndex) return false;
    return sync_shadow_field(id, idx);
}

bool ApplyContext::mark_derived_dirty(ObjectId id, u32 field_index) {
    if (cascade_depth_ >= max_cascade_depth_) return false;
    if (!sink_.echo_.on_derived_dirty) return false;
    sink_.echo_.on_derived_dirty(id, field_index);
    ++report_.derived_dirty_marked;
    return true;
}

bool ApplyContext::mark_derived_dirty(ObjectId id, std::string_view field_path) {
    auto layout = sink_.object_layout(id);
    if (!layout) return false;
    const u32 idx = layout->find_by_path(field_path);
    if (idx == kInvalidFieldIndex) return false;
    return mark_derived_dirty(id, idx);
}

bool ApplyContext::invoke_action(std::string_view action_name, ObjectId id, const Value& payload) {
    auto it = sink_.actions_.find(std::string(action_name));
    if (it == sink_.actions_.end() || !it->second) return false;
    void* ptr = sink_.resolve_instance(id);
    ApplyContext child(sink_, report_, cascade_depth_ + 1u, max_cascade_depth_);
    it->second(id, ptr, payload, child);
    ++report_.actions_invoked;
    return true;
}

u32 MemorySink::find_slot(ObjectId id) const noexcept {
    auto it = id_to_slot_.find(id);
    return it == id_to_slot_.end() ? kInvalidSlotIndex : it->second;
}

void* MemorySink::resolve_slot_ptr(u32 slot) const {
    if (slots_[slot].instance_resolver) return slots_[slot].instance_resolver();
    return slots_[slot].instance;
}

SinkObjectView MemorySink::make_view(u32 slot, void* ptr) const noexcept {
    SinkObjectView v;
    v.id = slots_[slot].id;
    v.type_id = slots_[slot].layout->id();
    v.type_name = slots_[slot].layout->name();
    v.interest = slots_[slot].interest;
    v.instance = ptr;
    return v;
}

bool MemorySink::bind(ObjectId id, SharedTypeLayout layout, void* instance, SinkBindOptions opts) {
    if (id == 0 || !layout || layout->push_field_count() == 0) return false;
    if (id_to_slot_.contains(id)) return false;

    u32 slot = kInvalidSlotIndex;
    if (!free_slots_.empty()) {
        slot = free_slots_.back();
        free_slots_.pop_back();
    } else {
        slot = static_cast<u32>(slots_.size());
        slots_.emplace_back();
    }

    Slot& s = slots_[slot];
    s = Slot{};
    s.occupied = true;
    s.id = id;
    s.layout = std::move(layout);
    s.instance = instance;
    s.instance_resolver = std::move(opts.instance_resolver);
    s.interest = opts.interest;
    id_to_slot_.emplace(id, slot);
    return true;
}

bool MemorySink::unbind(ObjectId id) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    for (auto& [_, bits] : groups_) bits.reset(slot);
    slots_[slot] = Slot{};
    free_slots_.push_back(slot);
    id_to_slot_.erase(id);
    return true;
}

bool MemorySink::has(ObjectId id) const noexcept {
    return id_to_slot_.contains(id);
}

bool MemorySink::set_interest(ObjectId id, InterestMask interest) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    slots_[slot].interest = interest;
    return true;
}

bool MemorySink::set_instance(ObjectId id, void* instance) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    slots_[slot].instance = instance;
    return true;
}

bool MemorySink::add_to_group(ObjectId id, GroupId group) {
    if (group == 0) return false;
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    groups_[group].set(slot);
    return true;
}

bool MemorySink::remove_from_group(ObjectId id, GroupId group) {
    if (group == 0) return false;
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    auto it = groups_.find(group);
    if (it != groups_.end()) it->second.reset(slot);
    return true;
}

bool MemorySink::is_in_group(ObjectId id, GroupId group) const noexcept {
    if (group == 0) return false;
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    auto it = groups_.find(group);
    return it != groups_.end() && it->second.test(slot);
}

void MemorySink::clear_group(GroupId group) {
    groups_.erase(group);
}

void MemorySink::set_echo_hooks(EchoHooks hooks) {
    echo_ = std::move(hooks);
}

bool MemorySink::has_pre_hooks(TypeId type_id, FieldId field_id) const noexcept {
    auto it = pre_apply_hooks_.find(FieldHookKey{type_id, field_id});
    return it != pre_apply_hooks_.end() && !it->second.empty();
}

bool MemorySink::has_field_post_hooks(TypeId type_id, FieldId field_id) const noexcept {
    auto it = field_post_hooks_.find(FieldHookKey{type_id, field_id});
    return it != field_post_hooks_.end() && !it->second.empty();
}

PreApplyDecision MemorySink::run_pre_apply_hooks(const FieldChangeEvent& ev, Value& mutable_new_value) const {
    auto it = pre_apply_hooks_.find(FieldHookKey{ev.type_id, ev.field->id});
    if (it == pre_apply_hooks_.end()) return PreApplyDecision::Accept;
    PreApplyDecision result = PreApplyDecision::Accept;
    for (const auto& hook : it->second) {
        if (!hook) continue;
        const PreApplyDecision d = hook(ev, mutable_new_value);
        if (d == PreApplyDecision::Reject) return PreApplyDecision::Reject;
        if (d == PreApplyDecision::Modified) result = PreApplyDecision::Modified;
    }
    return result;
}

ApplyReport MemorySink::apply(const SyncDiff& diff, const ApplyOptions& opts) {
    ApplyReport report;
    ApplyingGuard guard(applying_depth_);
    ApplyContext ctx(*this, report, 0, opts.max_cascade_depth);

    const BitSet* group_bits = nullptr;
    if (opts.required_group != 0) {
        auto git = groups_.find(opts.required_group);
        if (git == groups_.end()) return report;
        group_bits = &git->second;
    }

    for (const auto& odiff : diff.objects) {
        const u32 slot = find_slot(odiff.object_id);
        if (slot == kInvalidSlotIndex) {
            report.fields_skipped += odiff.fields.size();
            continue;
        }
        const Slot& obj = slots_[slot];
        if (group_bits && !group_bits->test(slot)) {
            report.fields_skipped += odiff.fields.size();
            continue;
        }
        if ((obj.interest & opts.interest) == 0) {
            report.fields_skipped += odiff.fields.size();
            continue;
        }
        void* ptr = resolve_slot_ptr(slot);
        if (!ptr) {
            report.fields_skipped += odiff.fields.size();
            continue;
        }
        if (opts.filter && !opts.filter(make_view(slot, ptr))) {
            report.fields_skipped += odiff.fields.size();
            continue;
        }

        ChangeMask applied_mask(obj.layout->field_count());
        std::vector<FieldChangeEvent> field_events;
        ObjectDiff inv_obj;
        if (opts.record_inverse) {
            inv_obj.object_id = obj.id;
            inv_obj.type_id = obj.layout->id();
            inv_obj.mask.resize(obj.layout->field_count());
        }

        for (const auto& fd : odiff.fields) {
            u32 fidx = fd.field_index;
            if (fidx == kInvalidFieldIndex || fidx >= obj.layout->field_count()) {
                if (fd.field_id != 0) {
                    fidx = obj.layout->find_by_id(fd.field_id);
                } else if (!fd.field_path.empty()) {
                    fidx = obj.layout->find_by_path(fd.field_path);
                }
            }
            if (fidx == kInvalidFieldIndex || fidx >= obj.layout->field_count()) {
                ++report.fields_skipped;
                continue;
            }
            const auto& field = obj.layout->field(fidx);
            if (opts.enforce_direction && !field.can_push()) {
                ++report.fields_skipped;
                continue;
            }
            if ((field.interest & opts.interest) == 0) {
                ++report.fields_skipped;
                continue;
            }
            void* owner = field.resolve_owner(ptr);
            if (!owner) {
                ++report.fields_skipped;
                continue;
            }

            const bool pre_needed = has_pre_hooks(obj.layout->id(), field.id);
            const bool post_needed = has_field_post_hooks(obj.layout->id(), field.id);
            const bool need_old = opts.record_inverse || pre_needed || post_needed;

            Value old_val;
            if (need_old) old_val = field.read_value_from_owner(owner);

            Value target_value = fd.value;
            if (pre_needed) {
                FieldChangeEvent pre_ev;
                pre_ev.object_id = obj.id;
                pre_ev.type_id = obj.layout->id();
                pre_ev.instance = ptr;
                pre_ev.field = &field;
                pre_ev.old_value = old_val;
                pre_ev.new_value = fd.value;
                if (run_pre_apply_hooks(pre_ev, target_value) == PreApplyDecision::Reject) {
                    ++report.fields_rejected;
                    continue;
                }
            }

            if (!field.write_value_to_owner(owner, target_value)) {
                ++report.fields_rejected;
                continue;
            }

            if (echo_.on_field_written) echo_.on_field_written(obj.id, fidx);

            applied_mask.set(fidx);
            ++report.fields_applied;
            if (opts.record_inverse) {
                inv_obj.mask.set(fidx);
                inv_obj.fields.push_back(FieldDelta{fidx, field.id, field.path, old_val});
            }
            if (post_needed) {
                FieldChangeEvent post_ev;
                post_ev.object_id = obj.id;
                post_ev.type_id = obj.layout->id();
                post_ev.instance = ptr;
                post_ev.field = &field;
                post_ev.old_value = std::move(old_val);
                post_ev.new_value = std::move(target_value);
                field_events.push_back(std::move(post_ev));
            }
        }

        if (!applied_mask.any()) continue;
        ++report.objects_touched;
        if (opts.record_inverse && !inv_obj.fields.empty()) {
            report.inverse_diff.objects.push_back(std::move(inv_obj));
        }

        for (const auto& ev : field_events) {
            auto hit = field_post_hooks_.find(FieldHookKey{ev.type_id, ev.field->id});
            if (hit != field_post_hooks_.end()) {
                for (const auto& hook : hit->second) {
                    if (hook) hook(ev, ctx);
                }
            }
        }

        for (const auto& entry : prefix_hooks_) {
            if (entry.type_id != obj.layout->id() || !entry.hook) continue;
            ChangeMask sub_mask(obj.layout->field_count());
            applied_mask.for_each_set([&](size_t bit) {
                if (matches_prefix(obj.layout->field(static_cast<u32>(bit)).path, entry.prefix)) {
                    sub_mask.set(bit);
                }
            });
            if (sub_mask.any()) {
                PrefixChangeEvent pev;
                pev.object_id = obj.id;
                pev.type_id = obj.layout->id();
                pev.instance = ptr;
                pev.prefix = entry.prefix;
                pev.changed_mask = std::move(sub_mask);
                entry.hook(pev, ctx);
            }
        }

        auto oit = object_post_hooks_.find(obj.layout->id());
        if (oit != object_post_hooks_.end()) {
            ObjectSyncEvent oev;
            oev.object_id = obj.id;
            oev.type_id = obj.layout->id();
            oev.instance = ptr;
            oev.layout = obj.layout.get();
            oev.changed_mask = applied_mask;
            for (const auto& hook : oit->second) {
                if (hook) hook(oev, ctx);
            }
        }
    }

    if (report.objects_touched > 0) {
        for (const auto& hook : commit_hooks_) {
            if (hook) hook(report, ctx);
        }
    }
    return report;
}

ApplyReport MemorySink::apply_chunk(const ColumnLayout& layout,
                                    const MutableChunkView& chunk,
                                    const SyncDiff& diff,
                                    const ApplyOptions& opts) {
    ApplyReport report;
    if (chunk.row_count == 0 || !chunk.entity_ids || !chunk.columns || diff.empty()) {
        return report;
    }

    ApplyingGuard guard(applying_depth_);
    std::unordered_map<ObjectId, size_t> id_to_row;
    id_to_row.reserve(chunk.row_count);
    for (size_t r = 0; r < chunk.row_count; ++r) {
        id_to_row.emplace(chunk.entity_ids[r], r);
    }

    ChangeMask changed_rows(chunk.row_count);
    for (const auto& odiff : diff.objects) {
        auto rit = id_to_row.find(odiff.object_id);
        if (rit == id_to_row.end()) {
            report.fields_skipped += odiff.fields.size();
            continue;
        }
        const size_t row = rit->second;
        bool row_touched = false;
        ObjectDiff inv_obj;
        if (opts.record_inverse) {
            inv_obj.object_id = odiff.object_id;
            inv_obj.type_id = layout.id();
            inv_obj.mask.resize(layout.column_count());
        }

        for (const auto& fd : odiff.fields) {
            u32 col_idx = fd.field_index;
            if (col_idx == kInvalidFieldIndex || col_idx >= layout.column_count()) {
                if (fd.field_id != 0) col_idx = layout.find_by_id(fd.field_id);
                else if (!fd.field_path.empty()) col_idx = layout.find_by_path(fd.field_path);
            }
            if (col_idx == kInvalidFieldIndex || col_idx >= layout.column_count() ||
                col_idx >= chunk.column_count || !chunk.columns[col_idx].data) {
                ++report.fields_skipped;
                continue;
            }
            const auto& desc = layout.column(col_idx);
            const auto& col_view = chunk.columns[col_idx];
            if (col_view.kind != desc.kind ||
                (is_pod_field(desc.kind) && col_view.stride < field_element_size(desc.kind))) {
                ++report.fields_rejected;
                continue;
            }
            if (opts.enforce_direction && !desc.can_push()) {
                ++report.fields_skipped;
                continue;
            }
            if ((desc.interest & opts.interest) == 0) {
                ++report.fields_skipped;
                continue;
            }

            Value old_val;
            if (opts.record_inverse) {
                old_val = read_mut_column_value(desc, chunk.columns[col_idx], row);
            }
            if (!write_mut_column_value(desc, chunk.columns[col_idx], row, fd.value)) {
                ++report.fields_rejected;
                continue;
            }
            row_touched = true;
            ++report.fields_applied;
            if (opts.record_inverse) {
                inv_obj.mask.set(col_idx);
                inv_obj.fields.push_back(FieldDelta{col_idx, desc.id, desc.path, std::move(old_val)});
            }
        }

        if (row_touched) {
            changed_rows.set(row);
            ++report.objects_touched;
            if (opts.record_inverse && !inv_obj.fields.empty()) {
                report.inverse_diff.objects.push_back(std::move(inv_obj));
            }
        }
    }

    if (changed_rows.any()) {
        auto it = chunk_post_hooks_.find(layout.id());
        if (it != chunk_post_hooks_.end()) {
            ChunkSyncEvent ev;
            ev.chunk_id = chunk.chunk_id;
            ev.layout_id = layout.id();
            ev.changed_rows = std::move(changed_rows);
            ev.fields_applied = report.fields_applied;
            for (const auto& hook : it->second) {
                if (hook) hook(ev);
            }
        }
    }

    return report;
}

void MemorySink::on_pre_apply(TypeId type_id, FieldId field_id, PreApplyHookFn hook) {
    pre_apply_hooks_[FieldHookKey{type_id, field_id}].push_back(std::move(hook));
}

void MemorySink::on_field_changed(TypeId type_id, FieldId field_id, FieldPostHookFn hook) {
    field_post_hooks_[FieldHookKey{type_id, field_id}].push_back(std::move(hook));
}

void MemorySink::on_prefix_changed(TypeId type_id, std::string prefix, PrefixPostHookFn hook) {
    prefix_hooks_.push_back(PrefixHookEntry{type_id, std::move(prefix), std::move(hook)});
}

void MemorySink::on_object_synced(TypeId type_id, ObjectPostHookFn hook) {
    object_post_hooks_[type_id].push_back(std::move(hook));
}

void MemorySink::on_commit(CommitPostHookFn hook) {
    commit_hooks_.push_back(std::move(hook));
}

void MemorySink::on_chunk_synced(TypeId layout_id, ChunkPostHookFn hook) {
    chunk_post_hooks_[layout_id].push_back(std::move(hook));
}

void MemorySink::register_action(std::string name, ActionFn action) {
    actions_[std::move(name)] = std::move(action);
}

void* MemorySink::resolve_instance(ObjectId id) const {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return nullptr;
    return resolve_slot_ptr(slot);
}

SharedTypeLayout MemorySink::object_layout(ObjectId id) const {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return nullptr;
    return slots_[slot].layout;
}

}  // namespace vsl::bind
