#include "vsl/live/sync.hpp"
#include <algorithm>
#include <stdexcept>

namespace vsl::live {
using namespace compose;
namespace {
// A list edit can destroy and recreate an ID. Never merge writes across it.
ChangeSet compact(ChangeSet& changes) {
    if (changes.size() == 1) return std::move(changes);
    ChangeSet out;
    std::map<std::pair<u64, std::string>, size_t> fields;
    for (auto& change : changes) {
        if (auto set = std::get_if<SetField>(&change)) {
            auto [it, fresh] = fields.try_emplace({set->id, set->field}, out.size());
            if (!fresh) {
                out[it->second] = std::move(change);
                continue;
            }
        } else fields.clear();
        out.push_back(std::move(change));
    }
    return out;
}
}

Publisher::Publisher(wire::ModelView schema, u64 stream, u64 epoch, size_t history_bytes)
    : Publisher(std::make_shared<Schema>(schema), stream, epoch, history_bytes) {}
Publisher::Publisher(SharedSchema schema, u64 stream, u64 epoch, size_t history_bytes,
                     Encoding encoding, CheckpointLimits limits)
    : layer_(std::make_shared<EditLayer>(std::move(schema))), head_{stream, epoch, 0, 0, layer_->hash()},
      budget_(history_bytes), encoding_(encoding), limits_(limits) {
    if (!stream || !epoch) throw std::invalid_argument("invalid stream identity");
    if (limits.bytes < layer_->budget_.bytes) throw std::invalid_argument("checkpoint budget below empty state");
}
void Publisher::restore(const Replica& replica) {
    const auto& src = replica.layer_;
    if (head_.revision || replica.ack_.stream != head_.stream || replica.ack_.epoch != head_.epoch ||
        src.schema()->hash() != layer_->schema()->hash() || src.schema()->base_hash() != layer_->schema()->base_hash() ||
        replica.ack_.hash != src.hash())
        throw std::invalid_argument("incompatible publisher baseline");
    if (src.budget_.bytes > limits_.bytes || src.budget_.items > limits_.items)
        throw std::length_error("restored state exceeds checkpoint budget");
    layer_ = std::make_shared<EditLayer>(src);
    head_ = replica.ack_;
}
Packet Publisher::publish(ChangeSet changes, u64 cursor) {
    return publish(std::move(changes), cursor, {});
}
Packet Publisher::publish(ChangeSet changes, u64 cursor,
                          const std::function<void(const Packet&, Ack)>& before_commit) {
    if (cursor <= head_.cursor || head_.revision == UINT64_MAX || changes.empty())
        throw std::invalid_argument("invalid commit");
    Packet bytes;
    if (layer_.use_count() > 1) layer_ = std::make_shared<EditLayer>(*layer_);
    layer_->commit(changes, [&](u64 target, auto size) {
        if (size.bytes > limits_.bytes || size.items > limits_.items)
            throw std::length_error("checkpoint exceeds frame budget");
        Ack next{head_.stream, head_.epoch, head_.revision+1, cursor, target};
        Frame frame{head_.stream, head_.epoch, head_.revision, next.revision,
                    cursor, head_.hash, target, false, compact(changes)};
        bytes = encoding_ == Encoding::Adaptive ? encode_frame(frame, *layer_->schema()) : encode_frame(frame);
        const bool retain = bytes.size() <= budget_;
        if (retain) history_.push_back({head_, std::make_shared<const Packet>(bytes)});
        try {
            if (before_commit) before_commit(bytes, next);
        } catch (...) {
            if (retain) history_.pop_back();
            throw;
        }
        if (retain) {
            while (bytes_ > budget_ - bytes.size()) {
                bytes_ -= history_.front().bytes->size();
                history_.pop_front();
            }
            bytes_ += bytes.size();
        } else {
            history_.clear();
            bytes_ = 0;
        }
        head_ = next;
    }, max_frame_bytes - EditLayer::Budget{}.bytes);
    return bytes;
}
Packet Publisher::checkpoint() const {
    if (layer_->budget_.bytes > max_frame_bytes || layer_->budget_.items > max_frame_items)
        throw std::length_error("use segmented checkpoint");
    return encode_frame({head_.stream, head_.epoch, 0, head_.revision, head_.cursor,
                         0, head_.hash, true, layer_->snapshot()});
}
std::vector<Packet> Publisher::resume(Ack peer) const {
    if (peer == head_) return {};
    auto start = std::find_if(history_.begin(), history_.end(), [&](const auto& item) {
        return item.before == peer;
    });
    if (start == history_.end()) return {checkpoint()};
    std::vector<Packet> result;
    for (; start != history_.end(); ++start) result.push_back(*start->bytes);
    return result;
}
ResumeBatch Publisher::resume(Ack peer, ResumeBudget budget) const {
    ResumeBatch out{};
    out.next = peer;
    if (peer == head_) return out;
    if (peer.stream != head_.stream) out.reason = SyncReason::WrongStream;
    else if (!peer.epoch) out.reason = SyncReason::CheckpointRequired;
    else if (peer.epoch != head_.epoch) out.reason = SyncReason::EpochMismatch;
    else if (peer.revision >= head_.revision) out.reason = SyncReason::Diverged;
    else if (head_.revision - peer.revision > history_.size()) out.reason = SyncReason::HistoryExpired;
    else {
        size_t i = history_.size() - (head_.revision - peer.revision);
        if (history_[i].before != peer) {
            out.reason = SyncReason::BaseMismatch;
            return out;
        }
        while (i < history_.size()) {
            const auto& packet = history_[i].bytes;
            if (out.packets.size() == budget.max_packets || packet->size() > budget.max_bytes - out.bytes) {
                out.required_bytes = packet->size();
                out.has_more = true;
                if (out.packets.empty()) out.reason = SyncReason::BudgetExceeded;
                break;
            }
            out.bytes += packet->size();
            out.packets.push_back(packet);
            ++i;
            out.next = i == history_.size() ? head_ : history_[i].before;
        }
    }
    return out;
}

Replica::Replica(wire::ModelView schema, u64 stream) : Replica(std::make_shared<Schema>(schema), stream) {}
Replica::Replica(SharedSchema schema, u64 stream) : layer_(std::move(schema)), ack_{stream} {
    if (!stream) throw std::invalid_argument("invalid stream");
}
Delivery Replica::receive(std::span<const u8> bytes) {
    return accept(decode_frame(bytes, *layer_.schema()), false).delivery;
}
ReceiveResult Replica::receive_ex(std::span<const u8> bytes, std::optional<u64> schema) {
    return checked(bytes, false, schema);
}
ReceiveResult Replica::receive_observed(std::span<const u8> bytes, const FrameObserver& on_applied,
                                        std::optional<u64> schema) {
    return checked(bytes, false, schema, on_applied ? &on_applied : nullptr);
}
ReceiveResult Replica::reset_from_checkpoint(std::span<const u8> bytes, Ack expected, std::optional<u64> schema) {
    if (expected != ack_) return {Delivery::Resync, SyncReason::StateChanged, ack_};
    return checked(bytes, true, schema);
}
ReceiveResult Replica::checked(std::span<const u8> bytes, bool reset, std::optional<u64> schema,
                               const FrameObserver* on_applied) {
    if (schema && *schema != layer_.schema()->hash()) return {Delivery::Resync, SyncReason::SchemaMismatch, ack_};
    try {
        auto f = decode_frame(bytes, *layer_.schema());
        if (f.stream != ack_.stream) return {Delivery::Resync, SyncReason::WrongStream, ack_};
        return accept(f, reset, on_applied);
    } catch (const ChecksumError&) {
        return {Delivery::Resync, SyncReason::ChecksumMismatch, ack_};
    } catch (const std::logic_error&) {
        return {Delivery::Resync, SyncReason::InvalidFrame, ack_};
    }
}
ReceiveResult Replica::accept(const Frame& f, bool reset, const FrameObserver* on_applied) {
    if (f.stream != ack_.stream || !f.epoch) throw std::invalid_argument("wrong stream");
    auto fail = [&](SyncReason why) { return ReceiveResult{Delivery::Resync, why, ack_}; };
    if (reset && !f.snapshot) return fail(SyncReason::InvalidFrame);
    Ack next{f.stream, f.epoch, f.revision, f.cursor, f.target_hash};
    if (f.epoch < ack_.epoch || (f.epoch == ack_.epoch && f.revision < ack_.revision))
        return {Delivery::Stale, SyncReason::None, ack_};
    if (next == ack_) return {Delivery::Duplicate, SyncReason::None, ack_};
    if (f.epoch == ack_.epoch && f.revision == ack_.revision && !reset) return fail(SyncReason::Diverged);
    if (f.snapshot) {
        if (f.base || f.base_hash || (!f.revision != !f.cursor)) return fail(SyncReason::InvalidFrame);
        if (f.epoch == ack_.epoch && (f.cursor < ack_.cursor ||
            (f.revision > ack_.revision && f.cursor == ack_.cursor))) return fail(SyncReason::Diverged);
        EditLayer replacement(layer_.schema());
        replacement.apply(f.changes, f.target_hash);
        layer_ = std::move(replacement);
    } else {
        if (f.epoch != ack_.epoch) return fail(SyncReason::EpochMismatch);
        if (f.base != ack_.revision) return fail(SyncReason::MissingRevision);
        if (f.base_hash != ack_.hash) return fail(SyncReason::BaseMismatch);
        if (f.revision <= f.base || f.revision - f.base != 1 || f.cursor <= ack_.cursor || f.changes.empty())
            return fail(SyncReason::InvalidFrame);
        layer_.apply(f.changes, f.target_hash);
    }
    ack_ = next;
    if (on_applied && *on_applied) (*on_applied)(f);
    return {Delivery::Applied, SyncReason::None, ack_};
}
} // namespace vsl::live
