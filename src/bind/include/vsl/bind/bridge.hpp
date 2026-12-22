#pragma once

#include "vsl/bind/sink.hpp"
#include "vsl/bind/source.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace vsl::bind {

struct BridgeBindOptions {
    SyncDirection direction = SyncDirection::Bidirectional;
    InterestMask interest = kInterestAll;
    u32 poll_interval_ticks = 1;
    bool capture_initial_shadow = true;
    InstanceResolverFn instance_resolver;
    float priority = 1.0f;
    bool dormant = false;
    u32 auto_dormant_after_idle_polls = 0;
    u32 max_backoff_ticks = 0;
};

class SyncBridge {
public:
    SyncBridge();

    TypeRegistry& types() noexcept { return types_; }
    const TypeRegistry& types() const noexcept { return types_; }

    MemorySource& source() noexcept { return source_; }
    const MemorySource& source() const noexcept { return source_; }

    MemorySink& sink() noexcept { return sink_; }
    const MemorySink& sink() const noexcept { return sink_; }

    bool bind(ObjectId id, SharedTypeLayout layout, void* instance, BridgeBindOptions opts = {});
    bool bind(ObjectId id, std::string_view type_name, void* instance, BridgeBindOptions opts = {});
    bool unbind(ObjectId id);

    bool add_to_group(ObjectId id, GroupId group);
    bool remove_from_group(ObjectId id, GroupId group);

    void mark_dirty(ObjectId id, u32 field_index);
    void mark_dirty(ObjectId id, std::string_view field_path);
    void mark_object_dirty(ObjectId id);

    SyncDiff poll(const PollOptions& opts = {});
    ApplyReport apply(const SyncDiff& diff, const ApplyOptions& opts = {});

    SyncDiff poll_chunk(const ColumnLayout& layout,
                        const ConstChunkView& chunk,
                        const ChunkPollOptions& opts = {});
    ApplyReport apply_chunk(const ColumnLayout& layout,
                            const MutableChunkView& chunk,
                            const SyncDiff& diff,
                            const ApplyOptions& opts = {});

    bool is_bound(ObjectId id) const noexcept { return source_.has(id) || sink_.has(id); }
    bool is_applying() const noexcept { return sink_.is_applying(); }
    SharedTypeLayout object_layout(ObjectId id) const;

private:
    TypeRegistry types_;
    MemorySource source_;
    MemorySink sink_;
};

}  // namespace vsl::bind
