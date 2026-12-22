#include "vsl/bind/source.hpp"
#include "hal/column_diff_simd.hpp"

#include <algorithm>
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

bool float_differs(double a, double b, ComparePolicy policy, double eps) noexcept {
    if (policy == ComparePolicy::Epsilon) {
        if (std::isnan(a) && std::isnan(b)) return false;
        if (std::isnan(a) || std::isnan(b)) return true;
        return std::fabs(a - b) > eps;
    }
    u64 ba = 0;
    u64 bb = 0;
    std::memcpy(&ba, &a, sizeof(ba));
    std::memcpy(&bb, &b, sizeof(bb));
    return ba != bb;
}

bool f32_differs(float a, float b, ComparePolicy policy, double eps) noexcept {
    if (policy == ComparePolicy::Epsilon) {
        if (std::isnan(a) && std::isnan(b)) return false;
        if (std::isnan(a) || std::isnan(b)) return true;
        return std::fabs(static_cast<double>(a) - static_cast<double>(b)) > eps;
    }
    u32 ba = 0;
    u32 bb = 0;
    std::memcpy(&ba, &a, sizeof(ba));
    std::memcpy(&bb, &b, sizeof(bb));
    return ba != bb;
}

Value read_column_value(const ColumnDesc& col, const ConstColumnView& view, size_t row) {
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

ShadowDigest read_column_digest(const ColumnDesc& col, const ConstColumnView& view, size_t row) {
    ShadowDigest d{};
    if (col.kind == FieldKind::Custom) {
        if (col.codec.digest_row) {
            d = col.codec.digest_row(view.data, row, view.stride);
            d.initialized = true;
            return d;
        }
        if (col.codec.read_row) {
            Value v = col.codec.read_row(view.data, row, view.stride);
            if (const auto* s = std::get_if<std::string>(&v)) {
                d.size = s->size();
                d.hash = xxh3_64(s->data(), s->size(), 0x56534C434F4C3131ull);
                d.initialized = true;
            } else if (const auto* b = std::get_if<std::vector<u8>>(&v)) {
                d.size = b->size();
                d.hash = xxh3_64(b->data(), b->size(), 0x56534C434F4C3132ull);
                d.initialized = true;
            } else if (const auto* i = std::get_if<i64>(&v)) {
                d.size = sizeof(i64);
                d.hash = xxh3_64(i, sizeof(i64), 0x56534C434F4C3133ull);
                d.initialized = true;
            }
        }
        return d;
    }
    const auto* addr = static_cast<const u8*>(view.data) + row * view.stride;
    if (col.kind == FieldKind::String) {
        const auto* s = reinterpret_cast<const std::string*>(addr);
        d.size = s->size();
        d.hash = xxh3_64(s->data(), s->size(), 0x56534C535452494Eull);
        d.initialized = true;
    } else if (col.kind == FieldKind::Bytes) {
        const auto* b = reinterpret_cast<const std::vector<u8>*>(addr);
        d.size = b->size();
        d.hash = xxh3_64(b->data(), b->size(), 0x56534C4259544553ull);
        d.initialized = true;
    }
    return d;
}

}  // namespace

u32 MemorySource::ShadowSlab::allocate() {
    if (!free_indices.empty()) {
        const u32 idx = free_indices.back();
        free_indices.pop_back();
        if (stride > 0) std::memset(ptr(idx), 0, stride);
        return idx;
    }
    const u32 idx = stride > 0 ? static_cast<u32>(bytes.size() / stride) : 0u;
    if (stride > 0) bytes.resize(bytes.size() + stride, 0u);
    return idx;
}

void MemorySource::ShadowSlab::release(u32 idx) {
    if (stride > 0) free_indices.push_back(idx);
}

u32 MemorySource::find_slot(ObjectId id) const noexcept {
    auto it = id_to_slot_.find(id);
    return it == id_to_slot_.end() ? kInvalidSlotIndex : it->second;
}

const void* MemorySource::resolve_slot_ptr(u32 slot) const {
    if (cold_[slot].instance_resolver) return cold_[slot].instance_resolver();
    return hot_[slot].instance;
}

SourceObjectView MemorySource::make_view(u32 slot, const void* ptr) const noexcept {
    SourceObjectView v;
    v.id = hot_[slot].id;
    v.type_id = hot_[slot].type_id;
    v.type_name = cold_[slot].layout->name();
    v.interest = hot_[slot].interest;
    v.poll_interval_ticks = cold_[slot].poll_interval_ticks;
    v.priority = hot_[slot].priority;
    v.dormant = hot_[slot].dormant;
    v.instance = ptr;
    return v;
}

u8* MemorySource::shadow_ptr(u32 slot) noexcept {
    auto it = slabs_.find(hot_[slot].type_id);
    if (it == slabs_.end() || it->second.stride == 0) return nullptr;
    return it->second.ptr(hot_[slot].slab_index);
}

const u8* MemorySource::shadow_ptr(u32 slot) const noexcept {
    auto it = slabs_.find(hot_[slot].type_id);
    if (it == slabs_.end() || it->second.stride == 0) return nullptr;
    return it->second.ptr(hot_[slot].slab_index);
}

size_t MemorySource::shadow_bytes_allocated() const noexcept {
    size_t total = 0;
    for (const auto& [_, slab] : slabs_) total += slab.bytes.size();
    for (const auto& [_, st] : chunk_shadows_) {
        for (const auto& c : st.columns) {
            total += c.pod_bytes.size() + c.digests.size() * sizeof(ShadowDigest);
        }
    }
    return total;
}

bool MemorySource::bind(ObjectId id, SharedTypeLayout layout, const void* instance, SourceBindOptions opts) {
    if (id == 0 || !layout || layout->pull_field_count() == 0) return false;
    if (id_to_slot_.contains(id)) return false;

    u32 slot = kInvalidSlotIndex;
    if (!free_slots_.empty()) {
        slot = free_slots_.back();
        free_slots_.pop_back();
    } else {
        slot = static_cast<u32>(hot_.size());
        hot_.emplace_back();
        cold_.emplace_back();
    }

    auto& slab = slabs_[layout->id()];
    if (slab.stride == 0) slab.stride = layout->shadow_bytes();
    const u32 slab_idx = slab.allocate();

    HotSlot& h = hot_[slot];
    h = HotSlot{};
    h.occupied = true;
    h.id = id;
    h.type_id = layout->id();
    h.slab_index = slab_idx;
    h.instance = instance;
    h.interest = opts.interest;
    h.effective_interval_ticks = opts.poll_interval_ticks == 0 ? 1u : opts.poll_interval_ticks;
    h.priority = opts.priority <= 0.0f ? 1.0f : opts.priority;
    h.dormant = opts.dormant;

    ColdSlot& c = cold_[slot];
    c = ColdSlot{};
    c.layout = std::move(layout);
    c.instance_resolver = std::move(opts.instance_resolver);
    c.poll_interval_ticks = h.effective_interval_ticks;
    c.max_backoff_ticks = opts.max_backoff_ticks;
    c.auto_dormant_after_idle_polls = opts.auto_dormant_after_idle_polls;
    c.shadow_valid.assign(c.layout->pull_field_count(), 0u);
    c.span_versions.assign(c.layout->span_count(), 0u);
    c.span_version_valid.assign(c.layout->span_count(), 0u);
    c.dirty_mask.resize(c.layout->field_count());
    c.initial_synced_mask.resize(c.layout->field_count());

    id_to_slot_.emplace(id, slot);
    active_bits_.set(slot);
    if (!h.dormant) watch_bits_.set(slot);

    if (opts.capture_initial_shadow) {
        sync_shadow(id);
    }
    return true;
}

bool MemorySource::unbind(ObjectId id) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;

    auto slab_it = slabs_.find(hot_[slot].type_id);
    if (slab_it != slabs_.end()) slab_it->second.release(hot_[slot].slab_index);

    active_bits_.reset(slot);
    dirty_bits_.reset(slot);
    watch_bits_.reset(slot);
    scanned_bits_.reset(slot);
    for (auto& [_, bits] : groups_) bits.reset(slot);
    for (auto& [_, obs] : observers_) obs.pending_by_slot.erase(slot);

    hot_[slot] = HotSlot{};
    cold_[slot] = ColdSlot{};
    free_slots_.push_back(slot);
    id_to_slot_.erase(id);
    return true;
}

bool MemorySource::has(ObjectId id) const noexcept {
    return id_to_slot_.contains(id);
}

bool MemorySource::set_interest(ObjectId id, InterestMask interest) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    hot_[slot].interest = interest;
    return true;
}

bool MemorySource::set_poll_interval(ObjectId id, u32 poll_interval_ticks) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    const u32 v = poll_interval_ticks == 0 ? 1u : poll_interval_ticks;
    cold_[slot].poll_interval_ticks = v;
    hot_[slot].effective_interval_ticks = v;
    return true;
}

bool MemorySource::set_instance(ObjectId id, const void* instance) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    hot_[slot].instance = instance;
    return true;
}

bool MemorySource::set_priority(ObjectId id, float priority) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    hot_[slot].priority = priority <= 0.0f ? 1.0f : priority;
    return true;
}

bool MemorySource::set_dormant(ObjectId id, bool dormant) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    hot_[slot].dormant = dormant;
    if (dormant) {
        watch_bits_.reset(slot);
    } else {
        hot_[slot].idle_polls = 0;
        hot_[slot].effective_interval_ticks = cold_[slot].poll_interval_ticks;
        watch_bits_.set(slot);
    }
    return true;
}

bool MemorySource::is_dormant(ObjectId id) const noexcept {
    const u32 slot = find_slot(id);
    return slot != kInvalidSlotIndex && hot_[slot].dormant;
}

bool MemorySource::add_to_group(ObjectId id, GroupId group) {
    if (group == 0) return false;
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    groups_[group].set(slot);
    return true;
}

bool MemorySource::remove_from_group(ObjectId id, GroupId group) {
    if (group == 0) return false;
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    auto it = groups_.find(group);
    if (it != groups_.end()) it->second.reset(slot);
    return true;
}

bool MemorySource::is_in_group(ObjectId id, GroupId group) const noexcept {
    if (group == 0) return false;
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    auto it = groups_.find(group);
    return it != groups_.end() && it->second.test(slot);
}

void MemorySource::clear_group(GroupId group) {
    groups_.erase(group);
}

ObserverId MemorySource::create_observer(ObserverConfig cfg) {
    const ObserverId id = next_observer_id_++;
    ObserverState st;
    st.id = id;
    st.cfg = std::move(cfg);
    observers_.emplace(id, std::move(st));
    return id;
}

bool MemorySource::update_observer(ObserverId observer_id, ObserverConfig cfg) {
    auto it = observers_.find(observer_id);
    if (it == observers_.end()) return false;
    it->second.cfg = std::move(cfg);
    return true;
}

bool MemorySource::destroy_observer(ObserverId observer_id) {
    return observers_.erase(observer_id) > 0;
}

SyncDiff MemorySource::drain_observer(ObserverId observer_id) {
    SyncDiff out;
    auto it = observers_.find(observer_id);
    if (it == observers_.end()) return out;
    auto& pending = it->second.pending_by_slot;
    out.objects.reserve(pending.size());
    for (auto& [_, diff] : pending) {
        if (!diff.fields.empty()) out.objects.push_back(std::move(diff));
    }
    pending.clear();
    std::sort(out.objects.begin(), out.objects.end(),
              [](const ObjectDiff& a, const ObjectDiff& b) { return a.object_id < b.object_id; });
    return out;
}

void MemorySource::mark_dirty(ObjectId id, u32 field_index) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return;
    if (field_index >= cold_[slot].layout->field_count()) return;
    if (!cold_[slot].layout->field(field_index).can_pull()) return;
    cold_[slot].dirty_mask.set(field_index);
    dirty_bits_.set(slot);
    if (hot_[slot].dormant) wake(id);
}

void MemorySource::mark_dirty(ObjectId id, std::string_view field_path) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return;
    const u32 idx = cold_[slot].layout->find_by_path(field_path);
    if (idx != kInvalidFieldIndex) mark_dirty(id, idx);
}

void MemorySource::mark_object_dirty(ObjectId id) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return;
    hot_[slot].full_dirty = true;
    dirty_bits_.set(slot);
    if (hot_[slot].dormant) wake(id);
}

void MemorySource::capture_field_from_owner(u32 slot,
                                            u8* slab_base,
                                            const FieldBinding& field,
                                            const void* owner) {
    if (!field.can_pull() || !slab_base) return;
    const u32 p_idx = field.pull_index;
    if (!owner) {
        cold_[slot].shadow_valid[p_idx] = 0u;
        return;
    }
    u8* dst = slab_base + field.shadow_offset;
    if (field.is_pod_scalar()) {
        const auto* src = static_cast<const u8*>(owner) + field.byte_offset;
        std::memcpy(dst, src, field.shadow_size);
    } else {
        ShadowDigest d = field.read_digest_from_owner(owner);
        write_pod<ShadowDigest>(dst, d);
    }
    cold_[slot].shadow_valid[p_idx] = 1u;
}

bool MemorySource::sync_shadow(ObjectId id) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    const void* ptr = resolve_slot_ptr(slot);
    if (!ptr) return false;
    const TypeLayout& layout = *cold_[slot].layout;

    const auto& spans = layout.spans();
    std::vector<const void*> span_owners(spans.size(), nullptr);
    for (size_t s = 0; s < spans.size(); ++s) {
        span_owners[s] = spans[s].resolve_const(ptr);
        if (span_owners[s] && spans[s].version_fn) {
            cold_[slot].span_versions[s] = spans[s].version_fn(span_owners[s]);
            cold_[slot].span_version_valid[s] = 1u;
        } else {
            cold_[slot].span_version_valid[s] = 0u;
        }
    }

    u8* slab_base = shadow_ptr(slot);
    for (u32 fidx : layout.pull_fields()) {
        const auto& field = layout.field(fidx);
        const void* owner = (field.span_index != kInvalidFieldIndex) ? span_owners[field.span_index] : ptr;
        capture_field_from_owner(slot, slab_base, field, owner);
    }
    return true;
}

bool MemorySource::sync_shadow_field(ObjectId id, u32 field_index) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    if (field_index >= cold_[slot].layout->field_count()) return false;
    const auto& field = cold_[slot].layout->field(field_index);
    if (!field.can_pull()) return true;
    const void* ptr = resolve_slot_ptr(slot);
    if (!ptr) return false;
    const void* owner = field.resolve_owner_const(ptr);
    capture_field_from_owner(slot, shadow_ptr(slot), field, owner);
    if (field.span_index != kInvalidFieldIndex && owner) {
        const auto& sp = cold_[slot].layout->span(field.span_index);
        if (sp.version_fn) {
            cold_[slot].span_versions[field.span_index] = sp.version_fn(owner);
            cold_[slot].span_version_valid[field.span_index] = 1u;
        }
    }
    return true;
}

bool MemorySource::sync_shadow_field(ObjectId id, std::string_view field_path) {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return false;
    const u32 idx = cold_[slot].layout->find_by_path(field_path);
    if (idx == kInvalidFieldIndex) return false;
    return sync_shadow_field(id, idx);
}

bool MemorySource::compare_and_update_field(u32 slot,
                                            u8* slab_base,
                                            const FieldBinding& field,
                                            const void* owner,
                                            bool force_emit,
                                            Value& out_value) {
    if (!owner || !slab_base || !field.can_pull()) return false;
    const u32 p_idx = field.pull_index;
    u8* sh = slab_base + field.shadow_offset;
    const bool had_shadow = cold_[slot].shadow_valid[p_idx] != 0;

    if (field.is_pod_scalar()) {
        const auto* src = static_cast<const u8*>(owner) + field.byte_offset;
        bool changed = force_emit || !had_shadow;
        if (!changed) {
            switch (field.kind) {
                case FieldKind::Bool:
                    changed = read_pod<u8>(src) != read_pod<u8>(sh);
                    break;
                case FieldKind::I32:
                    changed = read_pod<i32>(src) != read_pod<i32>(sh);
                    break;
                case FieldKind::I64:
                    changed = read_pod<i64>(src) != read_pod<i64>(sh);
                    break;
                case FieldKind::U32:
                    changed = read_pod<u32>(src) != read_pod<u32>(sh);
                    break;
                case FieldKind::U64:
                    changed = read_pod<u64>(src) != read_pod<u64>(sh);
                    break;
                case FieldKind::F32:
                    changed = f32_differs(read_pod<float>(src), read_pod<float>(sh), field.compare, field.epsilon);
                    break;
                case FieldKind::F64:
                    changed = float_differs(read_pod<double>(src), read_pod<double>(sh), field.compare, field.epsilon);
                    break;
                default:
                    break;
            }
        }
        if (!changed) return false;
        std::memcpy(sh, src, field.shadow_size);
        cold_[slot].shadow_valid[p_idx] = 1u;
        out_value = field.read_value_from_owner(owner);
        return true;
    }

    const ShadowDigest cur_digest = field.read_digest_from_owner(owner);
    if (!cur_digest.initialized) return false;
    bool changed = force_emit || !had_shadow;
    if (!changed) {
        const ShadowDigest prev = read_pod<ShadowDigest>(sh);
        changed = (!prev.initialized || prev.size != cur_digest.size || prev.hash != cur_digest.hash);
    }
    if (!changed) return false;
    write_pod<ShadowDigest>(sh, cur_digest);
    cold_[slot].shadow_valid[p_idx] = 1u;
    out_value = field.read_value_from_owner(owner);
    return true;
}

void MemorySource::fanout_diff_to_observers(u32 slot, const ObjectDiff& diff) {
    if (observers_.empty() || diff.fields.empty()) return;
    const void* ptr = resolve_slot_ptr(slot);
    const SourceObjectView view = make_view(slot, ptr);

    for (auto& [_, obs] : observers_) {
        if ((hot_[slot].interest & obs.cfg.interest) == 0) continue;
        if (!obs.cfg.groups.empty()) {
            bool in_any = false;
            for (GroupId g : obs.cfg.groups) {
                auto git = groups_.find(g);
                if (git != groups_.end() && git->second.test(slot)) {
                    in_any = true;
                    break;
                }
            }
            if (!in_any) continue;
        }
        if (obs.cfg.filter && !obs.cfg.filter(view)) continue;

        auto& pending = obs.pending_by_slot[slot];
        if (pending.object_id == 0) {
            pending.object_id = diff.object_id;
            pending.type_id = diff.type_id;
            pending.mask.resize(cold_[slot].layout->field_count());
        }
        for (const auto& fd : diff.fields) {
            const auto& field = cold_[slot].layout->field(fd.field_index);
            if ((field.interest & obs.cfg.interest) == 0) continue;
            pending.mask.set(fd.field_index);
            bool replaced = false;
            for (auto& existing : pending.fields) {
                if (existing.field_index == fd.field_index) {
                    existing.value = fd.value;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) pending.fields.push_back(fd);
        }
    }
}

void MemorySource::scan_slot(u32 slot,
                             InterestMask interest,
                             bool full_scan,
                             bool dirty_only,
                             u64 tick,
                             bool from_watch,
                             SyncDiff& out) {
    const void* ptr = resolve_slot_ptr(slot);
    if (!ptr) return;

    const TypeLayout& layout = *cold_[slot].layout;
    const auto& spans = layout.spans();
    u8* slab_base = shadow_ptr(slot);

    ObjectDiff odiff;
    odiff.object_id = hot_[slot].id;
    odiff.type_id = hot_[slot].type_id;
    odiff.mask.resize(layout.field_count());

    auto emit_field = [&](u32 fidx, const void* owner, bool explicit_dirty) {
        const auto& field = layout.field(fidx);
        if (!field.can_pull()) return;
        if ((field.interest & interest) == 0) return;
        if (has_flag(field.flags, FieldFlags::InitialOnly) && cold_[slot].initial_synced_mask.test(fidx)) {
            return;
        }
        if (!explicit_dirty && has_flag(field.flags, FieldFlags::NoPoll)) return;

        Value val;
        if (compare_and_update_field(slot, slab_base, field, owner, false, val)) {
            if (has_flag(field.flags, FieldFlags::InitialOnly)) {
                cold_[slot].initial_synced_mask.set(fidx);
            }
            odiff.mask.set(fidx);
            odiff.fields.push_back(FieldDelta{fidx, field.id, field.path, std::move(val)});
        }
    };

    const bool use_dirty_subset = !full_scan && !hot_[slot].full_dirty &&
                                  (dirty_only || cold_[slot].dirty_mask.any());
    if (use_dirty_subset && dirty_only) {
        cold_[slot].dirty_mask.for_each_set([&](size_t bit) {
            const u32 fidx = static_cast<u32>(bit);
            const auto& field = layout.field(fidx);
            const void* owner = field.resolve_owner_const(ptr);
            emit_field(fidx, owner, true);
        });
    } else {
        span_resolved_scratch_.assign(spans.size(), 0u);
        span_skipped_scratch_.assign(spans.size(), 0u);
        span_owners_scratch_.assign(spans.size(), nullptr);

        auto resolve_span = [&](u32 sp_idx) -> const void* {
            if (span_resolved_scratch_[sp_idx]) {
                return span_skipped_scratch_[sp_idx] ? nullptr : span_owners_scratch_[sp_idx];
            }
            span_resolved_scratch_[sp_idx] = 1u;
            const auto& sp = spans[sp_idx];
            const void* owner = sp.resolve_const(ptr);
            span_owners_scratch_[sp_idx] = owner;
            if (!owner) {
                span_skipped_scratch_[sp_idx] = 1u;
                return nullptr;
            }
            if (sp.version_fn && !full_scan) {
                const u64 ver = sp.version_fn(owner);
                if (cold_[slot].span_version_valid[sp_idx] && cold_[slot].span_versions[sp_idx] == ver) {
                    span_skipped_scratch_[sp_idx] = 1u;
                    return nullptr;
                }
                cold_[slot].span_versions[sp_idx] = ver;
                cold_[slot].span_version_valid[sp_idx] = 1u;
            }
            return owner;
        };

        for (u32 fidx : layout.pull_fields()) {
            const auto& field = layout.field(fidx);
            const bool is_dirty = hot_[slot].full_dirty || cold_[slot].dirty_mask.test(fidx);
            const void* owner = ptr;
            if (field.span_index != kInvalidFieldIndex) {
                owner = is_dirty ? field.resolve_owner_const(ptr) : resolve_span(field.span_index);
                if (!owner) continue;
            }
            emit_field(fidx, owner, is_dirty);
        }
    }

    cold_[slot].dirty_mask.clear();
    hot_[slot].full_dirty = false;
    dirty_bits_.reset(slot);
    hot_[slot].last_polled_tick = tick;
    hot_[slot].has_polled = true;

    if (!odiff.fields.empty()) {
        hot_[slot].idle_polls = 0;
        hot_[slot].effective_interval_ticks = cold_[slot].poll_interval_ticks;
        fanout_diff_to_observers(slot, odiff);
        out.objects.push_back(std::move(odiff));
    } else if (from_watch) {
        ++hot_[slot].idle_polls;
        if (cold_[slot].max_backoff_ticks > cold_[slot].poll_interval_ticks) {
            const u64 doubled = static_cast<u64>(hot_[slot].effective_interval_ticks) * 2u;
            hot_[slot].effective_interval_ticks = static_cast<u32>(
                std::min<u64>(doubled, cold_[slot].max_backoff_ticks));
        }
        if (cold_[slot].auto_dormant_after_idle_polls > 0 &&
            hot_[slot].idle_polls >= cold_[slot].auto_dormant_after_idle_polls) {
            hot_[slot].dormant = true;
            watch_bits_.reset(slot);
        }
    }
}

SyncDiff MemorySource::poll(const PollOptions& opts) {
    SyncDiff result;
    if (hot_.empty()) return result;

    const BitSet* group_bits = nullptr;
    if (opts.required_group != 0) {
        auto git = groups_.find(opts.required_group);
        if (git == groups_.end()) return result;
        group_bits = &git->second;
    }

    scanned_bits_.clear();

    auto passes_filter = [&](u32 slot) -> bool {
        if (!hot_[slot].occupied) return false;
        if (group_bits && !group_bits->test(slot)) return false;
        if ((hot_[slot].interest & opts.interest) == 0) return false;
        if (opts.filter) {
            const void* ptr = resolve_slot_ptr(slot);
            if (!opts.filter(make_view(slot, ptr))) return false;
        }
        return true;
    };

    if (dirty_bits_.any()) {
        std::vector<u32> dirty_slots;
        dirty_bits_.for_each_set([&](u32 slot) {
            if (passes_filter(slot)) dirty_slots.push_back(slot);
        });
        for (u32 slot : dirty_slots) {
            scanned_bits_.set(slot);
            scan_slot(slot, opts.interest, opts.force_full_scan, opts.dirty_only, opts.tick, false, result);
        }
    }

    if (opts.dirty_only) return result;

    const u32 slot_count = static_cast<u32>(hot_.size());
    if (opts.schedule == SchedulePolicy::Priority) {
        const float dt = opts.delta_time > 0.0f ? opts.delta_time : 1.0f;
        std::vector<u32> candidates;
        watch_bits_.for_each_set([&](u32 slot) {
            if (scanned_bits_.test(slot)) return;
            if (!passes_filter(slot)) return;
            hot_[slot].accumulated_priority += hot_[slot].priority * dt;
            if (!opts.force_full_scan && hot_[slot].has_polled && hot_[slot].effective_interval_ticks > 1u &&
                opts.tick > hot_[slot].last_polled_tick &&
                (opts.tick - hot_[slot].last_polled_tick) < hot_[slot].effective_interval_ticks) {
                return;
            }
            candidates.push_back(slot);
        });

        const size_t limit = (opts.max_watch_objects > 0 && opts.max_watch_objects < candidates.size())
                                 ? opts.max_watch_objects
                                 : candidates.size();
        if (limit < candidates.size()) {
            std::partial_sort(candidates.begin(), candidates.begin() + static_cast<ptrdiff_t>(limit), candidates.end(),
                              [&](u32 a, u32 b) {
                                  if (hot_[a].accumulated_priority != hot_[b].accumulated_priority) {
                                      return hot_[a].accumulated_priority > hot_[b].accumulated_priority;
                                  }
                                  return hot_[a].id < hot_[b].id;
                              });
        } else {
            std::sort(candidates.begin(), candidates.end(),
                      [&](u32 a, u32 b) {
                          if (hot_[a].accumulated_priority != hot_[b].accumulated_priority) {
                              return hot_[a].accumulated_priority > hot_[b].accumulated_priority;
                          }
                          return hot_[a].id < hot_[b].id;
                      });
        }
        for (size_t i = 0; i < limit; ++i) {
            const u32 slot = candidates[i];
            hot_[slot].accumulated_priority = 0.0f;
            scanned_bits_.set(slot);
            scan_slot(slot, opts.interest, opts.force_full_scan, false, opts.tick, true, result);
        }
        return result;
    }

    size_t watched = 0;
    const size_t budget = opts.max_watch_objects;
    u32 start = (watch_cursor_ < slot_count) ? watch_cursor_ : 0u;
    u32 idx = start;
    u32 visited = 0;
    while (visited < slot_count) {
        if (budget > 0 && watched >= budget) break;
        const u32 slot = idx;
        idx = (idx + 1u == slot_count) ? 0u : (idx + 1u);
        ++visited;

        if (!watch_bits_.test(slot) || scanned_bits_.test(slot)) continue;
        if (!passes_filter(slot)) continue;
        if (!opts.force_full_scan && hot_[slot].has_polled && hot_[slot].effective_interval_ticks > 1u &&
            opts.tick > hot_[slot].last_polled_tick &&
            (opts.tick - hot_[slot].last_polled_tick) < hot_[slot].effective_interval_ticks) {
            continue;
        }
        scanned_bits_.set(slot);
        scan_slot(slot, opts.interest, opts.force_full_scan, false, opts.tick, true, result);
        ++watched;
    }
    watch_cursor_ = idx;
    return result;
}

void MemorySource::capture_chunk_state(const ColumnLayout& layout,
                                       const ConstChunkView& chunk,
                                       ChunkShadowState& state) {
    state.layout_id = layout.id();
    state.row_count = chunk.row_count;
    state.entity_ids.assign(chunk.entity_ids, chunk.entity_ids + chunk.row_count);
    if (chunk.chunk_version.has_value()) {
        state.last_version = chunk.chunk_version;
    }
    state.columns.resize(layout.pull_column_count());

    for (u32 col_idx : layout.pull_columns()) {
        const auto& desc = layout.column(col_idx);
        auto& col_sh = state.columns[desc.pull_index];
        col_sh.kind = desc.kind;
        if (col_idx >= chunk.column_count || !chunk.columns[col_idx].data ||
            chunk.columns[col_idx].kind != desc.kind) {
            col_sh.pod_bytes.clear();
            col_sh.digests.clear();
            continue;
        }
        const auto& view = chunk.columns[col_idx];
        if (is_pod_field(desc.kind)) {
            const size_t elem_sz = field_element_size(desc.kind);
            if (view.stride < elem_sz) {
                col_sh.pod_bytes.clear();
                continue;
            }
            col_sh.digests.clear();
            col_sh.pod_bytes.resize(chunk.row_count * elem_sz);
            if (view.stride == elem_sz) {
                std::memcpy(col_sh.pod_bytes.data(), view.data, chunk.row_count * elem_sz);
            } else {
                const auto* base = static_cast<const u8*>(view.data);
                for (size_t r = 0; r < chunk.row_count; ++r) {
                    std::memcpy(col_sh.pod_bytes.data() + r * elem_sz, base + r * view.stride, elem_sz);
                }
            }
        } else {
            col_sh.pod_bytes.clear();
            col_sh.digests.resize(chunk.row_count);
            for (size_t r = 0; r < chunk.row_count; ++r) {
                col_sh.digests[r] = read_column_digest(desc, view, r);
            }
        }
    }
}

bool MemorySource::sync_chunk_shadow(const ColumnLayout& layout, const ConstChunkView& chunk) {
    if (chunk.chunk_id == 0 || !chunk.entity_ids || !chunk.columns) return false;
    auto& state = chunk_shadows_[chunk.chunk_id];
    capture_chunk_state(layout, chunk, state);
    return true;
}

bool MemorySource::remove_chunk(ChunkId chunk_id) {
    return chunk_shadows_.erase(chunk_id) > 0;
}

SyncDiff MemorySource::poll_chunk(const ColumnLayout& layout,
                                  const ConstChunkView& chunk,
                                  const ChunkPollOptions& opts) {
    SyncDiff result;
    if (chunk.chunk_id == 0 || chunk.row_count == 0 || !chunk.entity_ids || !chunk.columns) {
        return result;
    }

    auto it = chunk_shadows_.find(chunk.chunk_id);
    bool needs_init = (it == chunk_shadows_.end());
    if (!needs_init) {
        const auto& st = it->second;
        if (st.layout_id != layout.id() || st.row_count != chunk.row_count ||
            std::memcmp(st.entity_ids.data(), chunk.entity_ids, chunk.row_count * sizeof(ObjectId)) != 0) {
            needs_init = true;
        }
    }

    if (needs_init) {
        if (opts.capture_if_new) {
            auto& st = chunk_shadows_[chunk.chunk_id];
            capture_chunk_state(layout, chunk, st);
        }
        if (opts.emit_initial_if_new) {
            result.objects.reserve(chunk.row_count);
            for (size_t r = 0; r < chunk.row_count; ++r) {
                ObjectDiff od;
                od.object_id = chunk.entity_ids[r];
                od.type_id = layout.id();
                od.mask.resize(layout.column_count());
                for (u32 col_idx : layout.pull_columns()) {
                    const auto& desc = layout.column(col_idx);
                    if ((desc.interest & opts.interest) == 0) continue;
                    if (col_idx >= chunk.column_count || !chunk.columns[col_idx].data) continue;
                    od.mask.set(col_idx);
                    od.fields.push_back(FieldDelta{
                        col_idx, desc.id, desc.path,
                        read_column_value(desc, chunk.columns[col_idx], r)});
                }
                if (!od.fields.empty()) result.objects.push_back(std::move(od));
            }
        }
        return result;
    }

    ChunkShadowState& state = it->second;
    if (chunk.chunk_version.has_value() && state.last_version.has_value() &&
        *chunk.chunk_version == *state.last_version) {
        ++chunk_fast_skips_;
        return result;
    }
    state.last_version = chunk.chunk_version;

    std::unordered_map<u32, size_t> row_to_diff_idx;

    auto emit_row_col = [&](u32 row, u32 col_idx, const ColumnDesc& desc, const ConstColumnView& view) {
        auto rit = row_to_diff_idx.find(row);
        size_t diff_idx = 0;
        if (rit == row_to_diff_idx.end()) {
            diff_idx = result.objects.size();
            row_to_diff_idx.emplace(row, diff_idx);
            ObjectDiff od;
            od.object_id = chunk.entity_ids[row];
            od.type_id = layout.id();
            od.mask.resize(layout.column_count());
            result.objects.push_back(std::move(od));
        } else {
            diff_idx = rit->second;
        }
        auto& od = result.objects[diff_idx];
        od.mask.set(col_idx);
        od.fields.push_back(FieldDelta{col_idx, desc.id, desc.path, read_column_value(desc, view, row)});
    };

    for (u32 col_idx : layout.pull_columns()) {
        const auto& desc = layout.column(col_idx);
        if ((desc.interest & opts.interest) == 0) continue;
        if (has_flag(desc.flags, FieldFlags::NoPoll)) continue;
        if (col_idx >= chunk.column_count || !chunk.columns[col_idx].data ||
            chunk.columns[col_idx].kind != desc.kind) {
            continue;
        }

        const auto& view = chunk.columns[col_idx];
        auto& col_sh = state.columns[desc.pull_index];
        chunk_diff_rows_scratch_.clear();

        if (is_pod_field(desc.kind)) {
            const size_t elem_sz = field_element_size(desc.kind);
            if (view.stride < elem_sz || col_sh.pod_bytes.size() < chunk.row_count * elem_sz) continue;
            if (view.stride == elem_sz) {
                switch (desc.kind) {
                    case FieldKind::Bool:
                        hal::diff_u8_exact(view.data, col_sh.pod_bytes.data(), chunk.row_count, chunk_diff_rows_scratch_);
                        break;
                    case FieldKind::I32:
                    case FieldKind::U32:
                        hal::diff_u32_exact(view.data, col_sh.pod_bytes.data(), chunk.row_count, chunk_diff_rows_scratch_);
                        break;
                    case FieldKind::I64:
                    case FieldKind::U64:
                        hal::diff_u64_exact(view.data, col_sh.pod_bytes.data(), chunk.row_count, chunk_diff_rows_scratch_);
                        break;
                    case FieldKind::F32:
                        if (desc.compare == ComparePolicy::Epsilon) {
                            hal::diff_f32_epsilon(view.data, col_sh.pod_bytes.data(), chunk.row_count,
                                                  static_cast<float>(desc.epsilon), chunk_diff_rows_scratch_);
                        } else {
                            hal::diff_u32_exact(view.data, col_sh.pod_bytes.data(), chunk.row_count, chunk_diff_rows_scratch_);
                        }
                        break;
                    case FieldKind::F64:
                        if (desc.compare == ComparePolicy::Epsilon) {
                            hal::diff_f64_epsilon(view.data, col_sh.pod_bytes.data(), chunk.row_count,
                                                  desc.epsilon, chunk_diff_rows_scratch_);
                        } else {
                            hal::diff_u64_exact(view.data, col_sh.pod_bytes.data(), chunk.row_count, chunk_diff_rows_scratch_);
                        }
                        break;
                    default:
                        break;
                }
            } else {
                const auto* base = static_cast<const u8*>(view.data);
                for (size_t r = 0; r < chunk.row_count; ++r) {
                    const u8* cur = base + r * view.stride;
                    u8* sh = col_sh.pod_bytes.data() + r * elem_sz;
                    bool differs = false;
                    if (desc.kind == FieldKind::F32) {
                        differs = f32_differs(read_pod<float>(cur), read_pod<float>(sh), desc.compare, desc.epsilon);
                    } else if (desc.kind == FieldKind::F64) {
                        differs = float_differs(read_pod<double>(cur), read_pod<double>(sh), desc.compare, desc.epsilon);
                    } else {
                        differs = std::memcmp(cur, sh, elem_sz) != 0;
                    }
                    if (differs) {
                        std::memcpy(sh, cur, elem_sz);
                        chunk_diff_rows_scratch_.push_back(static_cast<u32>(r));
                    }
                }
            }
        } else {
            for (size_t r = 0; r < chunk.row_count; ++r) {
                const ShadowDigest cur = read_column_digest(desc, view, r);
                if (!cur.initialized) continue;
                const ShadowDigest& prev = col_sh.digests[r];
                if (!prev.initialized || prev.size != cur.size || prev.hash != cur.hash) {
                    col_sh.digests[r] = cur;
                    chunk_diff_rows_scratch_.push_back(static_cast<u32>(r));
                }
            }
        }

        for (u32 row : chunk_diff_rows_scratch_) {
            emit_row_col(row, col_idx, desc, view);
        }
    }

    return result;
}

const void* MemorySource::resolve_instance(ObjectId id) const {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return nullptr;
    return resolve_slot_ptr(slot);
}

SharedTypeLayout MemorySource::object_layout(ObjectId id) const {
    const u32 slot = find_slot(id);
    if (slot == kInvalidSlotIndex) return nullptr;
    return cold_[slot].layout;
}

}  // namespace vsl::bind
