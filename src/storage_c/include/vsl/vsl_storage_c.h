#ifndef VSL_STORAGE_C_H
#define VSL_STORAGE_C_H

#include <stddef.h>
#include <stdint.h>
#include <vsl/vsl_live_c.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_STORAGE_ABI_VERSION 1u
#define VSL_STORAGE_SQLITE 1u
#define VSL_STORAGE_MEMORY 2u

typedef struct VslStoragePublisher VslStoragePublisher;
typedef struct VslStorageReplica VslStorageReplica;

/* Initialize with vsl_storage_options_init, then set identity and path. */
typedef struct VslStorageOptions {
    uint32_t struct_size, version;
    uint32_t backend, reserved;
    uint64_t stream, epoch;
    VslLiveString path, host, user, subscription;
    uint64_t permission_version;
} VslStorageOptions;

typedef struct VslStorageLimits {
    uint32_t struct_size, version;
    uint64_t checkpoint_bytes, checkpoint_items, segment_records, max_resume_records;
    uint32_t encoding, reserved;
} VslStorageLimits;

typedef struct VslStorageReceiptStats {
    uint32_t struct_size, version;
    uint64_t count, bytes, oldest_cursor, released_through;
} VslStorageReceiptStats;

uint32_t vsl_storage_abi_version(void);
VslLiveStatus vsl_storage_options_init(VslStorageOptions*, uint32_t struct_size);
VslLiveStatus vsl_storage_limits_init(VslStorageLimits*, uint32_t struct_size);

/* Inputs are borrowed for the call. Serialize access to each handle and database. */
VslLiveStatus vsl_storage_publisher_open(const VslStorageOptions*, const VslLiveSchema*, VslStoragePublisher**);
VslLiveStatus vsl_storage_replica_open(const VslStorageOptions*, const VslLiveSchema*, VslStorageReplica**);
VslLiveStatus vsl_storage_publisher_open_ex(const VslStorageOptions*, const VslLiveSchema*,
                                             const VslStorageLimits*, VslStoragePublisher**);
VslLiveStatus vsl_storage_replica_open_ex(const VslStorageOptions*, const VslLiveSchema*,
                                          const VslStorageLimits*, VslStorageReplica**);
void vsl_storage_publisher_destroy(VslStoragePublisher*);
void vsl_storage_replica_destroy(VslStorageReplica*);
/* Borrowed until replica destruction. Reads only the applied state, including after recovery. */
const VslReplicaView* vsl_storage_replica_view(const VslStorageReplica*);

VslLiveStatus vsl_storage_publisher_head(const VslStoragePublisher*, VslLiveAck*);
VslLiveStatus vsl_storage_publisher_watermark(const VslStoragePublisher*, uint64_t*);
VslLiveStatus vsl_storage_replica_ack(const VslStorageReplica*, VslLiveAck*);
VslLiveStatus vsl_storage_replica_received_ack(const VslStorageReplica*, VslLiveAck*);
VslLiveStatus vsl_storage_publisher_durable_ack(const VslStoragePublisher*, VslLiveAck*);
VslLiveStatus vsl_storage_replica_durable_ack(const VslStorageReplica*, VslLiveAck*);
VslLiveStatus vsl_storage_publisher_flush(VslStoragePublisher*, VslLiveAck*);
VslLiveStatus vsl_storage_replica_flush(VslStorageReplica*, VslLiveAck*);

/* Successful packet and batch outputs are owned by the caller. Use the Live C destructors. */
VslLiveStatus vsl_storage_publisher_publish(VslStoragePublisher*, const VslLiveChanges*, uint64_t cursor,
                                            VslLiveString op_id, VslLivePacket**);
VslLiveStatus vsl_storage_publisher_advance(VslStoragePublisher*, uint64_t cursor, VslLiveString op_id);
VslLiveStatus vsl_storage_publisher_checkpoint_packet(const VslStoragePublisher*, VslLivePacket**);
VslLiveStatus vsl_storage_publisher_resume(const VslStoragePublisher*, VslLiveAck peer, uint64_t max_bytes,
                                           uint64_t max_packets, VslLiveResumeBatch**);
VslLiveStatus vsl_storage_replica_receive(VslStorageReplica*, VslLiveBytes, VslLiveReceiveResult*);

/* Text from get is borrowed until the next get, mutation or destruction on this handle. */
VslLiveStatus vsl_storage_publisher_get(VslStoragePublisher*, uint64_t id, VslLiveString field, VslLiveScalar*);
VslLiveStatus vsl_storage_replica_get(VslStorageReplica*, uint64_t id, VslLiveString field, VslLiveScalar*);
VslLiveStatus vsl_storage_publisher_ids(const VslStoragePublisher*, VslLiveString list, uint64_t* dst,
                                        size_t capacity, size_t* required);
VslLiveStatus vsl_storage_replica_ids(const VslStorageReplica*, VslLiveString list, uint64_t* dst,
                                      size_t capacity, size_t* required);

/* Transfer large checkpoints using the Live C writer/reader operations. */
VslLiveStatus vsl_storage_writer_create(const VslStoragePublisher*, VslLiveWriter**);
VslLiveStatus vsl_storage_reader_create(const VslStorageReplica*, VslLiveReader**);
VslLiveStatus vsl_storage_reader_finish(VslLiveReader*, VslStorageReplica*, VslLiveReceiveResult*);

/* Local storage maintenance. Checkpoint sizes are in bytes. */
VslLiveStatus vsl_storage_publisher_checkpoint(VslStoragePublisher*, uint64_t chunk_bytes);
VslLiveStatus vsl_storage_replica_checkpoint(VslStorageReplica*, uint64_t chunk_bytes);
VslLiveStatus vsl_storage_publisher_compact(VslStoragePublisher*);
VslLiveStatus vsl_storage_replica_compact(VslStorageReplica*);

/* Initialize stats.struct_size and stats.version before calling. */
VslLiveStatus vsl_storage_publisher_receipt_stats(const VslStoragePublisher*, VslStorageReceiptStats*);
/* Irreversible. Release only source cursors outside the retry window. */
VslLiveStatus vsl_storage_publisher_release_receipts_through(VslStoragePublisher*, uint64_t cursor, uint64_t* removed);

#ifdef __cplusplus
}
#endif
#endif
