#pragma once

#include "vsl/blob/blob.hpp"
#include "vsl/live/checkpoint.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::blob { class Store; }

namespace vsl::storage {
using live::Ack;
using live::Packet;
struct Error : std::runtime_error { using std::runtime_error::runtime_error; };
enum class Durability { Memory, FileCache, Durable };
enum class FaultPoint { BeforeCommit, AfterCommit, CheckpointChunk, AfterCompact };
using Hook = std::function<void(FaultPoint)>;

struct Transaction {
    virtual ~Transaction() = default;
    virtual std::optional<Packet> get(std::string_view key) = 0;
    virtual void put(std::string_view key, std::span<const u8> value) = 0;
    virtual void erase(std::string_view key) = 0;
    virtual bool empty() = 0;
    virtual u64 count(std::string_view prefix) = 0;
    // Keys are borrowed for the callback. Do not mutate the transaction while visiting.
    virtual void visit_keys(std::string_view, const std::function<void(std::string_view)>&) {
        throw Error("store does not support key enumeration");
    }
};
struct Store {
    virtual ~Store() = default;
    virtual Durability durability() const noexcept = 0;
    virtual void transaction(const std::function<void(Transaction&)>&) = 0;
    virtual void flush() = 0;
    virtual void signal(FaultPoint) {}
    virtual void read_transaction(const std::function<void(Transaction&)>&);
};
using Backend = std::shared_ptr<Store>;
Backend open_memory(Hook = {});
Backend open_sqlite(std::string path, Hook = {});

struct Scope {
    std::string host, user, subscription;
    u64 permission_version = 0;
};
struct Options {
    Scope scope;
    live::CheckpointLimits limits{1u << 30, 32u << 20};
    live::Encoding encoding = live::Encoding::Named;
    size_t segment_records = 256;
    size_t max_resume_records = SIZE_MAX;
    std::shared_ptr<blob::Store> blobs{};
    size_t blob_threshold = 65536;
    bool verify_blobs = false;
    bool incremental_blobs = false;
    u64 pack_bytes = 0;
    bool deduplicate_blobs = false;
};
struct Stats {
    u64 log_bytes, log_records, checkpoint_bytes, checkpoint_chunks, replayed_records;
    u64 receipt_count, receipt_bytes, oldest_receipt_cursor, released_through;
};
struct Commit {
    compose::ChangeSet changes;
    u64 cursor;
    std::string op_id;
};
struct Record {
    u64 sequence, cursor, schema_hash, base_hash;
    Ack before, after;
    std::string op_id;
    Packet payload;
};
struct JournalPage {
    std::vector<Record> records;
    u64 next = 0;
    size_t bytes = 0, required_bytes = 0;
    bool has_more = false, expired = false;
};

class Journal {
public:
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;
    virtual ~Journal();
    Stats stats() const;
    u64 watermark() const;
    Ack durable_ack() const;
    Ack flush();
    JournalPage read(u64 after_sequence, live::ResumeBudget) const;
    void compact(size_t retain_records = 0);
    void rotate(size_t retain_segments, size_t chunk_bytes = 65536);
    void checkpoint(size_t chunk_bytes = 65536);
    void start_checkpoint(size_t chunk_bytes = 65536);
    bool step_checkpoint(size_t max_chunks = 8);
    void cancel_checkpoint() noexcept;
    bool checkpoint_pending() const noexcept;
    std::vector<blob::BlobRef> checkpoint_blobs() const;
    virtual live::CheckpointWriter begin_checkpoint() const = 0;
protected:
    struct Impl;
    explicit Journal(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> p_;
};

class PersistentPublisher final : public Journal {
public:
    PersistentPublisher(Backend, compose::SharedSchema, u64 stream, u64 epoch, Options = {});
    Packet publish(compose::ChangeSet, u64 cursor, std::string_view op_id = {});
    std::vector<Packet> publish_batch(std::vector<Commit>);
    void advance(u64 cursor, std::string_view op_id = {});
    u64 release_receipts_through(u64 cursor);
    Ack head() const { return publisher_.head(); }
    Packet checkpoint_packet() const { return publisher_.checkpoint(); }
    compose::ComposedView view() const & { return publisher_.view(); }
    compose::ComposedView view() const && = delete;
    live::CheckpointWriter begin_checkpoint() const override { return publisher_.begin_checkpoint(); }
    live::ResumeBatch resume(Ack, live::ResumeBudget) const;
    JournalPage read_after_cursor(u64 cursor, live::ResumeBudget) const;
private:
    live::Publisher publisher_;
};

class PersistentReplica final : public Journal {
public:
    PersistentReplica(Backend, compose::SharedSchema, u64 stream, Options = {});
    live::ReceiveResult receive(std::span<const u8>);
    live::ReceiveResult install(live::CheckpointReader&);
    Ack ack() const { return replica_.ack(); }
    Ack received_ack() const { return received_; }
    Ack applied_ack() const { return ack(); }
    const live::Replica& replica() const & { return replica_; }
    const live::Replica& replica() const && = delete;
    compose::ComposedView view() const & { return replica_.view(); }
    compose::ComposedView view() const && = delete;
    live::CheckpointWriter begin_checkpoint() const override { return replica_.begin_checkpoint(); }
    live::CheckpointReader reader() const;
private:
    live::Replica replica_;
    Ack received_{};
};
}
