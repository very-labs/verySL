#pragma once
#include "vsl/live/sync.hpp"
#include <functional>
#include <memory>

namespace vsl::live {
class CheckpointWriter {
public:
    static constexpr size_t overhead = 85;
    using Persist = std::function<blob::BlobRef(const blob::Reader&)>;
    using PersistWithSource = std::function<blob::BlobRef(const blob::Reader&,std::weak_ptr<const void>,u32)>;
    void externalize(size_t threshold, Persist);
    void externalize_with_source(size_t threshold, PersistWithSource);
    using PersistField = std::function<blob::BlobRef(const blob::Reader&,std::weak_ptr<const void>,u64,u32)>;
    void externalize_fields(size_t threshold, PersistField);
    using VisitField = std::function<void(const blob::Reader&,std::weak_ptr<const void>,u64,u32)>;
    void visit_fields(size_t threshold, const VisitField&) const;
    Packet next(size_t max_bytes);
    bool done() const { return !source_; }
    Ack target() const { return target_; }
    u64 position() const { return sequence_; }
    size_t estimated_bytes(size_t max_bytes) const;
private:
    friend class Publisher;
    friend class Replica;
    CheckpointWriter(std::shared_ptr<const compose::EditLayer>, Ack);
    void fill();
    std::shared_ptr<const compose::EditLayer> source_;
    Ack target_;
    size_t list_ = 0, row_ = 0;
    size_t index_ = 0, field_ = 0, offset_ = 0, text_offset_ = 0;
    u64 sequence_ = 0;
    Packet page_;
    size_t threshold_ = 0;
    bool exact_owner_ = false;
    PersistField persist_;
};

class CheckpointReader {
public:
    explicit CheckpointReader(const Replica&, CheckpointLimits = {});
    using Resolve = std::function<blob::Reader(blob::BlobRef)>;
    void resolve(Resolve);
    using ResolveField = std::function<blob::Reader(blob::BlobRef,u64,u32)>;
    void resolve_fields(ResolveField);
    ReceiveResult append(std::span<const u8>);
    ReceiveResult finish(Replica&, bool authoritative = false);
    u64 position() const { return sequence_; }
    bool complete() const { return complete_; }
private:
    compose::EditLayer staged_;
    CheckpointLimits limits_;
    Ack expected_, target_{};
    Packet page_;
    u64 sequence_ = 0;
    size_t last_size_ = 0;
    u64 last_digest_ = 0;
    bool complete_ = false, consumed_ = false;
    ResolveField resolve_;
};
} // namespace vsl::live
