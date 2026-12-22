#include "vsl/bind/bridge.hpp"

#include <utility>
#include <vector>

namespace vsl::bind {

SyncBridge::SyncBridge() {
    EchoHooks hooks;
    hooks.on_field_written = [this](ObjectId id, u32 field_index) {
        source_.sync_shadow_field(id, field_index);
    };
    hooks.on_object_shadow_sync = [this](ObjectId id) {
        source_.sync_shadow(id);
    };
    hooks.on_derived_dirty = [this](ObjectId id, u32 field_index) {
        source_.mark_dirty(id, field_index);
    };
    sink_.set_echo_hooks(std::move(hooks));
}

bool SyncBridge::bind(ObjectId id, SharedTypeLayout layout, void* instance, BridgeBindOptions opts) {
    if (id == 0 || !layout) return false;
    if (source_.has(id) || sink_.has(id)) return false;

    const bool bind_source = has_direction(opts.direction, SyncDirection::MemoryToVsl) &&
                             layout->pull_field_count() > 0;
    const bool bind_sink = has_direction(opts.direction, SyncDirection::VslToMemory) &&
                           layout->push_field_count() > 0;
    if (!bind_source && !bind_sink) return false;

    if (bind_source) {
        SourceBindOptions sopts;
        sopts.interest = opts.interest;
        sopts.poll_interval_ticks = opts.poll_interval_ticks;
        sopts.capture_initial_shadow = opts.capture_initial_shadow;
        sopts.priority = opts.priority;
        sopts.dormant = opts.dormant;
        sopts.auto_dormant_after_idle_polls = opts.auto_dormant_after_idle_polls;
        sopts.max_backoff_ticks = opts.max_backoff_ticks;
        if (opts.instance_resolver) {
            sopts.instance_resolver = [r = opts.instance_resolver]() -> const void* { return r(); };
        }
        if (!source_.bind(id, layout, instance, std::move(sopts))) return false;
    }

    if (bind_sink) {
        SinkBindOptions kopts;
        kopts.interest = opts.interest;
        kopts.instance_resolver = std::move(opts.instance_resolver);
        if (!sink_.bind(id, layout, instance, std::move(kopts))) {
            if (bind_source) source_.unbind(id);
            return false;
        }
    }
    return true;
}

bool SyncBridge::bind(ObjectId id, std::string_view type_name, void* instance, BridgeBindOptions opts) {
    auto layout = types_.find(type_name);
    if (!layout) return false;
    return bind(id, std::move(layout), instance, std::move(opts));
}

bool SyncBridge::unbind(ObjectId id) {
    const bool a = source_.unbind(id);
    const bool b = sink_.unbind(id);
    return a || b;
}

bool SyncBridge::add_to_group(ObjectId id, GroupId group) {
    const bool a = source_.add_to_group(id, group);
    const bool b = sink_.add_to_group(id, group);
    return a || b;
}

bool SyncBridge::remove_from_group(ObjectId id, GroupId group) {
    const bool a = source_.remove_from_group(id, group);
    const bool b = sink_.remove_from_group(id, group);
    return a || b;
}

void SyncBridge::mark_dirty(ObjectId id, u32 field_index) {
    if (sink_.is_applying()) return;
    source_.mark_dirty(id, field_index);
}

void SyncBridge::mark_dirty(ObjectId id, std::string_view field_path) {
    if (sink_.is_applying()) return;
    source_.mark_dirty(id, field_path);
}

void SyncBridge::mark_object_dirty(ObjectId id) {
    if (sink_.is_applying()) return;
    source_.mark_object_dirty(id);
}

SyncDiff SyncBridge::poll(const PollOptions& opts) {
    return source_.poll(opts);
}

ApplyReport SyncBridge::apply(const SyncDiff& diff, const ApplyOptions& opts) {
    return sink_.apply(diff, opts);
}

SyncDiff SyncBridge::poll_chunk(const ColumnLayout& layout,
                                const ConstChunkView& chunk,
                                const ChunkPollOptions& opts) {
    return source_.poll_chunk(layout, chunk, opts);
}

ApplyReport SyncBridge::apply_chunk(const ColumnLayout& layout,
                                    const MutableChunkView& chunk,
                                    const SyncDiff& diff,
                                    const ApplyOptions& opts) {
    ApplyReport report = sink_.apply_chunk(layout, chunk, diff, opts);
    if (report.fields_applied > 0 && layout.pull_column_count() > 0 && chunk.chunk_id != 0) {
        std::vector<ConstColumnView> const_cols(chunk.column_count);
        for (size_t i = 0; i < chunk.column_count; ++i) {
            const_cols[i] = ConstColumnView{chunk.columns[i].data, chunk.columns[i].stride, chunk.columns[i].kind};
        }
        ConstChunkView cv;
        cv.chunk_id = chunk.chunk_id;
        cv.entity_ids = chunk.entity_ids;
        cv.columns = const_cols.data();
        cv.column_count = const_cols.size();
        cv.row_count = chunk.row_count;
        source_.sync_chunk_shadow(layout, cv);
    }
    return report;
}

SharedTypeLayout SyncBridge::object_layout(ObjectId id) const {
    if (auto l = sink_.object_layout(id)) return l;
    return source_.object_layout(id);
}

}  // namespace vsl::bind
