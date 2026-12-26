#pragma once
#include "vsl/compose/edit_layer.hpp"
#include "vsl/live/frame.hpp"
#include <deque>
#include <functional>

namespace vsl::live {
using Packet = std::vector<u8>;
struct Ack {
    u64 stream = 0, epoch = 0, revision = 0, cursor = 0, hash = 0;
    bool operator==(const Ack&) const = default;
};
enum class Encoding { Named, Adaptive };
enum class SyncReason {
    None, WrongStream, EpochMismatch, MissingRevision, BaseMismatch, Diverged,
    SchemaMismatch, InvalidFrame, ChecksumMismatch, HistoryExpired, CheckpointRequired,
    StateChanged, BudgetExceeded, MissingChunk, ChunkConflict
};
using SharedPacket = std::shared_ptr<const Packet>;
struct ResumeBudget { size_t max_bytes, max_packets; };
struct ResumeBatch {
    Ack next;
    std::vector<SharedPacket> packets;
    size_t bytes = 0, required_bytes = 0;
    bool has_more = false;
    SyncReason reason = SyncReason::None;
};
class CheckpointWriter;
class Replica;
struct CheckpointLimits { size_t bytes = max_frame_bytes, items = max_frame_items; };
class Publisher {
public:
    Publisher(wire::ModelView schema, u64 stream, u64 epoch, size_t history_bytes);
    Publisher(compose::SharedSchema, u64 stream, u64 epoch, size_t history_bytes,
              Encoding = Encoding::Named, CheckpointLimits = {});
    Packet publish(compose::ChangeSet changes, u64 cursor);
    // A throwing hook aborts publication. It must not reenter this publisher.
    Packet publish(compose::ChangeSet changes, u64 cursor,
                   const std::function<void(const Packet&, Ack)>& before_commit);
    void restore(const Replica&);
    std::vector<Packet> resume(Ack peer) const;
    ResumeBatch resume(Ack peer, ResumeBudget) const;
    CheckpointWriter begin_checkpoint() const;
    size_t checkpoint_upper_bound(size_t max_bytes) const;
    Packet checkpoint() const;
    Ack head() const { return head_; }
    compose::ComposedView view() const & { return compose::ComposedView(layer_); }
    compose::ComposedView view() const && = delete;
    size_t retained_bytes() const { return bytes_; }
    size_t history_budget() const { return budget_; }
private:
    struct Record { Ack before; SharedPacket bytes; };
    std::shared_ptr<compose::EditLayer> layer_;
    Ack head_;
    size_t budget_, bytes_ = 0;
    std::deque<Record> history_;
    Encoding encoding_;
    CheckpointLimits limits_;
};

enum class Delivery { Applied, Duplicate, Stale, Resync };
struct ReceiveResult { Delivery delivery; SyncReason reason; Ack current; };
using FrameObserver = std::function<void(const Frame&)>;
class Replica {
public:
    Replica(wire::ModelView schema, u64 stream);
    Replica(compose::SharedSchema, u64 stream);
    Delivery receive(std::span<const u8> bytes);
    ReceiveResult receive_ex(std::span<const u8>, std::optional<u64> schema_hash = {});
    ReceiveResult receive_observed(std::span<const u8>, const FrameObserver& on_applied,
                                   std::optional<u64> schema_hash = {});
    ReceiveResult reset_from_checkpoint(std::span<const u8>, Ack expected, std::optional<u64> schema_hash = {});
    Ack ack() const { return ack_; }
    bool fits(CheckpointLimits limits) const {
        return layer_.budget_.bytes <= limits.bytes && layer_.budget_.items <= limits.items;
    }
    CheckpointWriter begin_checkpoint() const;
    compose::ComposedView view() const & { return layer_.view(); }
    compose::ComposedView view() const && = delete;
private:
    friend class CheckpointReader;
    friend class Publisher;
    ReceiveResult accept(const Frame&, bool reset, const FrameObserver* on_applied = nullptr);
    ReceiveResult checked(std::span<const u8>, bool reset, std::optional<u64>,
                          const FrameObserver* on_applied = nullptr);
    compose::EditLayer layer_;
    Ack ack_;
};
} // namespace vsl::live
