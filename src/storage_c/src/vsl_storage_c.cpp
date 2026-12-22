#include "storage_bridge.hpp"
#include "bridge.hpp"
#include "replica_view.hpp"

#include <memory>
#include <span>
#include <string>
#include <type_traits>
#include <utility>

using namespace vsl;
using namespace vsl::live_c;

namespace {
size_t checked_size(uint64_t n) {
    require(n <= SIZE_MAX);
    return static_cast<size_t>(n);
}

storage::Backend backend(const VslStorageOptions& config) {
    if (config.backend == VSL_STORAGE_MEMORY) {
        require(!config.path.size);
        return storage::open_memory();
    }
    require(config.backend == VSL_STORAGE_SQLITE);
    auto path = str(config.path);
    require(!path.empty() && path != ":memory:" && path.find('\0') == std::string::npos);
    return storage::open_sqlite(std::move(path));
}

template<class Handle>
void open_handle(const VslStorageOptions* config, const VslLiveSchema* schema, const VslStorageLimits* limits,
                 Handle** out, storage::Options options = {}) {
    require(out != nullptr);
    *out = nullptr;
    require(config && config->struct_size >= sizeof(VslStorageOptions), "missing or truncated storage options");
    if (config->version != VSL_STORAGE_ABI_VERSION)
        throw Failure{VSL_LIVE_UNSUPPORTED_VERSION, "unsupported storage options version"};
    require(!config->reserved && config->stream && schema);
    if (limits) {
        require(limits->struct_size >= sizeof(*limits), "truncated storage limits");
        if (limits->version != VSL_STORAGE_ABI_VERSION)
            throw Failure{VSL_LIVE_UNSUPPORTED_VERSION, "unsupported storage limits version"};
        require(!limits->reserved && limits->encoding <= VSL_LIVE_ADAPTIVE && limits->segment_records &&
                limits->max_resume_records && limits->checkpoint_bytes && limits->checkpoint_items);
        options.limits = {checked_size(limits->checkpoint_bytes), checked_size(limits->checkpoint_items)};
        options.segment_records = checked_size(limits->segment_records);
        options.max_resume_records = checked_size(limits->max_resume_records);
        options.encoding = static_cast<live::Encoding>(limits->encoding);
    }
    options.scope = {str(config->host), str(config->user), str(config->subscription), config->permission_version};
    if constexpr (std::is_same_v<Handle, VslStoragePublisher>) {
        require(config->epoch != 0, "missing publisher epoch");
        *out = new Handle{{backend(*config), schema->value, config->stream, config->epoch, std::move(options)}};
    } else {
        *out = new Handle{{backend(*config), schema->value, config->stream, std::move(options)}};
    }
}

template<class Handle>
VslLiveStatus get_field(Handle* h, uint64_t id, VslLiveString field, VslLiveScalar* out) {
    return guard([&] {
        require(h && out);
        h->scratch = h->value.view().get(id, view(field));
        *out = scalar(h->scratch);
    });
}

template<class Handle>
VslLiveStatus copy_ids(const Handle* h, VslLiveString list, uint64_t* dst, size_t capacity, size_t* required) {
    return guard([&] {
        require(h != nullptr);
        copy_to<uint64_t>(h->value.view().ids(view(list)), dst, capacity, required);
    });
}

template<class Produce>
VslLiveStatus make_packet(VslLivePacket** out, Produce produce) {
    return guard([&] {
        require(out != nullptr);
        *out = nullptr;
        auto packet = std::make_shared<live::Packet>();
        auto handle = std::make_unique<VslLivePacket>();
        handle->value = packet;
        // Allocate the result before committing a publication.
        *packet = produce();
        *out = handle.release();
    });
}

template<class Handle, class Member>
VslLiveStatus read_ack(Handle* h, VslLiveAck* out, Member method) {
    return guard([&] {
        require(h && out);
        *out = ack((h->value.*method)());
    });
}
}

namespace vsl::storage_c {
void open(const VslStorageOptions* c, const VslLiveSchema* s, const VslStorageLimits* l, VslStoragePublisher** out,
          storage::Options options) { open_handle(c,s,l,out,std::move(options)); }
void open(const VslStorageOptions* c, const VslLiveSchema* s, const VslStorageLimits* l, VslStorageReplica** out,
          storage::Options options) { open_handle(c,s,l,out,std::move(options)); }
}

extern "C" {
const VslReplicaView* vsl_storage_replica_view(const VslStorageReplica* h) {
    return h ? borrow(h->value.replica()) : nullptr;
}
uint32_t vsl_storage_abi_version(void) { return VSL_STORAGE_ABI_VERSION; }
VslLiveStatus vsl_storage_options_init(VslStorageOptions* c, uint32_t size) {
    return guard([&] {
        require(c && size >= sizeof(*c));
        *c = {};
        c->struct_size = sizeof(*c);
        c->version = VSL_STORAGE_ABI_VERSION;
        c->backend = VSL_STORAGE_SQLITE;
    });
}
VslLiveStatus vsl_storage_limits_init(VslStorageLimits* limits, uint32_t size) {
    return guard([&] {
        require(limits && size >= sizeof(*limits));
        const storage::Options defaults;
        *limits = {sizeof(*limits), VSL_STORAGE_ABI_VERSION, defaults.limits.bytes, defaults.limits.items,
                   defaults.segment_records, defaults.max_resume_records, static_cast<uint32_t>(defaults.encoding), 0};
    });
}
VslLiveStatus vsl_storage_publisher_open_ex(const VslStorageOptions* c, const VslLiveSchema* s,
                                             const VslStorageLimits* limits, VslStoragePublisher** out) {
    return guard([&] { open_handle(c, s, limits, out); });
}
VslLiveStatus vsl_storage_replica_open_ex(const VslStorageOptions* c, const VslLiveSchema* s,
                                          const VslStorageLimits* limits, VslStorageReplica** out) {
    return guard([&] { open_handle(c, s, limits, out); });
}
VslLiveStatus vsl_storage_publisher_open(const VslStorageOptions* c, const VslLiveSchema* s, VslStoragePublisher** out) {
    return vsl_storage_publisher_open_ex(c, s, nullptr, out);
}
VslLiveStatus vsl_storage_replica_open(const VslStorageOptions* c, const VslLiveSchema* s, VslStorageReplica** out) {
    return vsl_storage_replica_open_ex(c, s, nullptr, out);
}
VslLiveStatus vsl_storage_publisher_receipt_stats(const VslStoragePublisher* h, VslStorageReceiptStats* out) {
    return guard([&] {
        require(h && out && out->struct_size >= sizeof(*out));
        if (out->version != VSL_STORAGE_ABI_VERSION)
            throw Failure{VSL_LIVE_UNSUPPORTED_VERSION, "unsupported receipt stats version"};
        const auto stats = h->value.stats();
        *out = {out->struct_size, out->version, stats.receipt_count, stats.receipt_bytes,
                stats.oldest_receipt_cursor, stats.released_through};
    });
}
VslLiveStatus vsl_storage_publisher_release_receipts_through(VslStoragePublisher* h, uint64_t cursor, uint64_t* removed) {
    return guard([&] {
        require(h && removed);
        *removed = h->value.release_receipts_through(cursor);
    });
}
void vsl_storage_publisher_destroy(VslStoragePublisher* h) { delete h; }
void vsl_storage_replica_destroy(VslStorageReplica* h) { delete h; }

VslLiveStatus vsl_storage_publisher_head(const VslStoragePublisher* h, VslLiveAck* out) {
    return read_ack(h, out, &storage::PersistentPublisher::head);
}
VslLiveStatus vsl_storage_publisher_watermark(const VslStoragePublisher* h, uint64_t* out) {
    return guard([&] { require(h && out); *out = h->value.watermark(); });
}
VslLiveStatus vsl_storage_replica_ack(const VslStorageReplica* h, VslLiveAck* out) {
    return read_ack(h, out, &storage::PersistentReplica::applied_ack);
}
VslLiveStatus vsl_storage_replica_received_ack(const VslStorageReplica* h, VslLiveAck* out) {
    return read_ack(h, out, &storage::PersistentReplica::received_ack);
}
VslLiveStatus vsl_storage_publisher_durable_ack(const VslStoragePublisher* h, VslLiveAck* out) {
    return read_ack(h, out, &storage::Journal::durable_ack);
}
VslLiveStatus vsl_storage_replica_durable_ack(const VslStorageReplica* h, VslLiveAck* out) {
    return read_ack(h, out, &storage::Journal::durable_ack);
}
VslLiveStatus vsl_storage_publisher_flush(VslStoragePublisher* h, VslLiveAck* out) {
    return read_ack(h, out, &storage::Journal::flush);
}
VslLiveStatus vsl_storage_replica_flush(VslStorageReplica* h, VslLiveAck* out) {
    return read_ack(h, out, &storage::Journal::flush);
}

VslLiveStatus vsl_storage_publisher_publish(VslStoragePublisher* h, const VslLiveChanges* changes, uint64_t cursor,
                                            VslLiveString id, VslLivePacket** out) {
    return make_packet(out, [&] {
        require(h && changes);
        return h->value.publish(changes->value, cursor, view(id));
    });
}
VslLiveStatus vsl_storage_publisher_advance(VslStoragePublisher* h, uint64_t cursor, VslLiveString id) {
    return guard([&] { require(h != nullptr); h->value.advance(cursor, view(id)); });
}
VslLiveStatus vsl_storage_publisher_checkpoint_packet(const VslStoragePublisher* h, VslLivePacket** out) {
    return make_packet(out, [&] { require(h != nullptr); return h->value.checkpoint_packet(); });
}
VslLiveStatus vsl_storage_publisher_resume(const VslStoragePublisher* h, VslLiveAck peer, uint64_t bytes_limit,
                                           uint64_t packet_limit, VslLiveResumeBatch** out) {
    return guard([&] {
        require(out != nullptr);
        *out = nullptr;
        require(h != nullptr);
        *out = new VslLiveResumeBatch{h->value.resume(ack(peer), {checked_size(bytes_limit), checked_size(packet_limit)})};
    });
}
VslLiveStatus vsl_storage_replica_receive(VslStorageReplica* h, VslLiveBytes input, VslLiveReceiveResult* out) {
    return guard([&] { require(h && out); *out = result(h->value.receive(bytes(input))); });
}
VslLiveStatus vsl_storage_publisher_get(VslStoragePublisher* h, uint64_t id, VslLiveString field, VslLiveScalar* out) {
    return get_field(h, id, field, out);
}
VslLiveStatus vsl_storage_replica_get(VslStorageReplica* h, uint64_t id, VslLiveString field, VslLiveScalar* out) {
    return get_field(h, id, field, out);
}
VslLiveStatus vsl_storage_publisher_ids(const VslStoragePublisher* h, VslLiveString list, uint64_t* dst,
                                        size_t capacity, size_t* required) {
    return copy_ids(h, list, dst, capacity, required);
}
VslLiveStatus vsl_storage_replica_ids(const VslStorageReplica* h, VslLiveString list, uint64_t* dst,
                                      size_t capacity, size_t* required) {
    return copy_ids(h, list, dst, capacity, required);
}
VslLiveStatus vsl_storage_writer_create(const VslStoragePublisher* h, VslLiveWriter** out) {
    return guard([&] {
        require(out != nullptr);
        *out = nullptr;
        require(h != nullptr);
        *out = new VslLiveWriter{h->value.begin_checkpoint()};
    });
}
VslLiveStatus vsl_storage_reader_create(const VslStorageReplica* h, VslLiveReader** out) {
    return guard([&] {
        require(out != nullptr);
        *out = nullptr;
        require(h != nullptr);
        *out = new VslLiveReader{h->value.reader()};
    });
}
VslLiveStatus vsl_storage_reader_finish(VslLiveReader* reader, VslStorageReplica* h, VslLiveReceiveResult* out) {
    return guard([&] { require(reader && h && out); *out = result(h->value.install(reader->value)); });
}
VslLiveStatus vsl_storage_publisher_checkpoint(VslStoragePublisher* h, uint64_t n) {
    return guard([&] { require(h && n); h->value.checkpoint(checked_size(n)); });
}
VslLiveStatus vsl_storage_replica_checkpoint(VslStorageReplica* h, uint64_t n) {
    return guard([&] { require(h && n); h->value.checkpoint(checked_size(n)); });
}
VslLiveStatus vsl_storage_publisher_compact(VslStoragePublisher* h) {
    return guard([&] { require(h != nullptr); h->value.compact(); });
}
VslLiveStatus vsl_storage_replica_compact(VslStorageReplica* h) {
    return guard([&] { require(h != nullptr); h->value.compact(); });
}
}
