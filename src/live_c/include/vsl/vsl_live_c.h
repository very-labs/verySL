#ifndef VSL_LIVE_C_H
#define VSL_LIVE_C_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_LIVE_ABI_VERSION 1u
/* Serialize calls on mutable handles. Destroy each successful handle output once.
   Views are length-delimited. Input pointers may be null only for empty ranges. */
typedef int32_t VslLiveStatus;
enum { VSL_LIVE_OK = 0, VSL_LIVE_INVALID_ARGUMENT, VSL_LIVE_OUT_OF_MEMORY, VSL_LIVE_ERROR,
       VSL_LIVE_NOT_FOUND, VSL_LIVE_BUFFER_TOO_SMALL, VSL_LIVE_UNSUPPORTED_VERSION, VSL_LIVE_LIMIT };
enum { VSL_LIVE_INT = 1, VSL_LIVE_FLOAT, VSL_LIVE_STRING };
enum { VSL_LIVE_NAMED = 0, VSL_LIVE_ADAPTIVE };
enum { VSL_LIVE_APPLIED = 0, VSL_LIVE_DUPLICATE, VSL_LIVE_STALE, VSL_LIVE_RESYNC };
enum { VSL_LIVE_NONE = 0, VSL_LIVE_WRONG_STREAM, VSL_LIVE_EPOCH_MISMATCH, VSL_LIVE_MISSING_REVISION,
       VSL_LIVE_BASE_MISMATCH, VSL_LIVE_DIVERGED, VSL_LIVE_SCHEMA_MISMATCH, VSL_LIVE_INVALID_FRAME,
       VSL_LIVE_CHECKSUM_MISMATCH, VSL_LIVE_HISTORY_EXPIRED, VSL_LIVE_CHECKPOINT_REQUIRED,
       VSL_LIVE_STATE_CHANGED, VSL_LIVE_BUDGET_EXCEEDED, VSL_LIVE_MISSING_CHUNK, VSL_LIVE_CHUNK_CONFLICT };

typedef struct VslModel VslModel;
typedef struct VslView VslView;
typedef struct VslLiveSchema VslLiveSchema;
typedef struct VslLiveChanges VslLiveChanges;
typedef struct VslLivePublisher VslLivePublisher;
typedef struct VslLiveReplica VslLiveReplica;
typedef struct VslReplicaView VslReplicaView;
typedef struct VslLivePacket VslLivePacket;
typedef struct VslLiveResumeBatch VslLiveResumeBatch;
typedef struct VslLiveWriter VslLiveWriter;
typedef struct VslLiveReader VslLiveReader;

typedef struct VslLiveString { const char* data; size_t size; } VslLiveString;
typedef struct VslLiveBytes { const uint8_t* data; size_t size; } VslLiveBytes;
typedef struct VslLiveScalar { uint32_t kind; int64_t integer; double real; VslLiveString text; } VslLiveScalar;
typedef struct VslLiveInstance { uint64_t id; VslLiveString prototype; } VslLiveInstance;
typedef struct VslLiveAck { uint64_t stream, epoch, revision, cursor, hash; } VslLiveAck;
typedef struct VslLiveReceiveResult { uint32_t delivery, reason; VslLiveAck current; } VslLiveReceiveResult;
typedef struct VslLiveField { uint64_t id; uint32_t index, kind; VslLiveString name; } VslLiveField;
typedef struct VslLiveOptions {
    uint32_t struct_size, version, encoding;
    uint64_t history_bytes, checkpoint_bytes, checkpoint_items;
} VslLiveOptions;
typedef struct VslLiveResumeInfo {
    VslLiveAck next;
    uint64_t count, bytes, required_bytes;
    uint32_t has_more, reason;
} VslLiveResumeInfo;

uint32_t vsl_live_abi_version(void);
/* Diagnostic is thread-local and valid until the next status-returning call. */
const char* vsl_live_last_error(void);
VslLiveStatus vsl_live_options_init(VslLiveOptions* options, uint32_t struct_size);

/* Borrowed until replica destruction. Reads always reflect the latest applied state. */
const VslReplicaView* vsl_live_replica_view(const VslLiveReplica*);
VslLiveStatus vsl_replica_view_ack(const VslReplicaView*, VslLiveAck*);

/* Source handles and buffers can be released immediately after construction. */
VslLiveStatus vsl_live_schema_from_model(const VslModel*, VslLiveSchema**);
VslLiveStatus vsl_live_schema_from_vslb(VslLiveBytes, VslLiveSchema**);
VslLiveStatus vsl_live_schema_from_view(const VslView*, VslLiveSchema**);
VslLiveStatus vsl_live_schema_retain(const VslLiveSchema*, VslLiveSchema**);
void vsl_live_schema_destroy(VslLiveSchema*);
VslLiveStatus vsl_live_schema_hash(const VslLiveSchema*, uint64_t* hash, uint64_t* base_hash);
/* Type and field names borrow the schema until destruction. */
VslLiveStatus vsl_live_schema_type_count(const VslLiveSchema*, uint64_t*);
VslLiveStatus vsl_live_schema_type_at(const VslLiveSchema*, uint64_t index, VslLiveString* name, uint64_t* field_count);
VslLiveStatus vsl_live_schema_field_at(const VslLiveSchema*, VslLiveString type, uint64_t index, VslLiveField*);
VslLiveStatus vsl_live_schema_field(const VslLiveSchema*, VslLiveString type, VslLiveString field, VslLiveField*);

/* Each operation copies its inputs. Publish leaves the batch available for retry or reuse. */
VslLiveStatus vsl_live_changes_create(VslLiveChanges**);
void vsl_live_changes_destroy(VslLiveChanges*);
VslLiveStatus vsl_live_changes_clear(VslLiveChanges*);
VslLiveStatus vsl_live_changes_set(VslLiveChanges*, uint64_t id, VslLiveString field, VslLiveScalar);
VslLiveStatus vsl_live_changes_reset(VslLiveChanges*, uint64_t id, VslLiveString field);
VslLiveStatus vsl_live_changes_splice(VslLiveChanges*, VslLiveString list, uint32_t start, uint32_t remove,
                                     const VslLiveInstance* insert, size_t count);
VslLiveStatus vsl_live_changes_move(VslLiveChanges*, uint64_t id, VslLiveString list, uint32_t index);
VslLiveStatus vsl_live_changes_append(VslLiveChanges*, uint64_t id, VslLiveString field, uint64_t offset, VslLiveString suffix);

VslLiveStatus vsl_live_publisher_create(const VslLiveSchema*, uint64_t stream, uint64_t epoch, const VslLiveOptions*, VslLivePublisher**);
void vsl_live_publisher_destroy(VslLivePublisher*);
VslLiveStatus vsl_live_publisher_head(const VslLivePublisher*, VslLiveAck*);
VslLiveStatus vsl_live_publisher_history(const VslLivePublisher*, uint64_t* budget, uint64_t* retained);
VslLiveStatus vsl_live_publisher_publish(VslLivePublisher*, const VslLiveChanges*, uint64_t cursor, VslLivePacket**);
VslLiveStatus vsl_live_publisher_checkpoint(const VslLivePublisher*, VslLivePacket**);
VslLiveStatus vsl_live_publisher_resume(const VslLivePublisher*, VslLiveAck peer, uint64_t max_bytes, uint64_t max_packets, VslLiveResumeBatch**);
void vsl_live_resume_destroy(VslLiveResumeBatch*);
VslLiveStatus vsl_live_resume_info(const VslLiveResumeBatch*, VslLiveResumeInfo*);
VslLiveStatus vsl_live_resume_packet(const VslLiveResumeBatch*, uint64_t index, VslLivePacket**);

/* Retain produces an independent handle sharing the immutable bytes. */
VslLiveStatus vsl_live_packet_retain(const VslLivePacket*, VslLivePacket**);
void vsl_live_packet_destroy(VslLivePacket*);
/* Borrow until packet destruction. copy and ids report required capacity even on BUFFER_TOO_SMALL. */
VslLiveStatus vsl_live_packet_bytes(const VslLivePacket*, VslLiveBytes*);
VslLiveStatus vsl_live_packet_copy(const VslLivePacket*, uint8_t* dst, size_t capacity, size_t* required);

VslLiveStatus vsl_live_replica_create(const VslLiveSchema*, uint64_t stream, VslLiveReplica**);
void vsl_live_replica_destroy(VslLiveReplica*);
VslLiveStatus vsl_live_replica_ack(const VslLiveReplica*, VslLiveAck*);
/* A successful call can report RESYNC. schema_hash is optional. */
VslLiveStatus vsl_live_replica_receive(VslLiveReplica*, VslLiveBytes, const uint64_t* schema_hash, VslLiveReceiveResult*);
/* Opt-in applied change observer (additive ABI). String/array views are borrowed only for the callback duration. */
enum {
    VSL_LIVE_OP_SET_FIELD = 1,
    VSL_LIVE_OP_RESET_FIELD,
    VSL_LIVE_OP_SPLICE,
    VSL_LIVE_OP_MOVE,
    VSL_LIVE_OP_APPEND_TEXT,
    VSL_LIVE_OP_REPLACE_RANGE,
    VSL_LIVE_OP_INSERT_RANGE,
    VSL_LIVE_OP_ERASE_RANGE
};
typedef struct VslLiveChange {
    uint32_t op;
    uint32_t is_snapshot;
    uint64_t id;
    VslLiveString list;
    VslLiveString field;
    VslLiveScalar value;
    uint32_t start;
    uint32_t remove_count;
    const VslLiveInstance* insert;
    size_t insert_count;
    uint32_t target_index;
    uint64_t offset;
    uint64_t erase_count;
    VslLiveString text;
} VslLiveChange;
typedef void (*VslLiveChangeFn)(void* ctx, const VslLiveChange* change, const VslLiveAck* ack);
/* Invokes on_change only when delivery == VSL_LIVE_APPLIED (never for DUPLICATE/STALE/RESYNC). */
VslLiveStatus vsl_live_replica_receive_observed(VslLiveReplica*, VslLiveBytes, const uint64_t* schema_hash,
                                                VslLiveReceiveResult*, VslLiveChangeFn on_change, void* ctx);
VslLiveStatus vsl_live_replica_reset(VslLiveReplica*, VslLiveBytes, VslLiveAck expected, const uint64_t* schema_hash, VslLiveReceiveResult*);
VslLiveStatus vsl_live_replica_ids(const VslLiveReplica*, VslLiveString list, uint64_t* ids, size_t capacity, size_t* required);
/* Returned text is borrowed until the next get, receive, reset, reader finish or destruction. */
VslLiveStatus vsl_live_replica_get(VslLiveReplica*, uint64_t id, VslLiveString field, VslLiveScalar*);
VslLiveStatus vsl_live_replica_text_size(const VslLiveReplica*, uint64_t id, VslLiveString field, uint64_t*);
VslLiveStatus vsl_live_replica_read_text(const VslLiveReplica*, uint64_t id, VslLiveString field, uint64_t offset,
                                         char* dst, size_t capacity, size_t* written);

VslLiveStatus vsl_live_writer_create(const VslLivePublisher*, VslLiveWriter**);
void vsl_live_writer_destroy(VslLiveWriter*);
VslLiveStatus vsl_live_writer_state(const VslLiveWriter*, VslLiveAck* target, uint64_t* position, uint32_t* done);
VslLiveStatus vsl_live_writer_estimate(const VslLiveWriter*, uint64_t max_bytes, uint64_t* estimated);
VslLiveStatus vsl_live_writer_next(VslLiveWriter*, uint64_t max_bytes, VslLivePacket**);
VslLiveStatus vsl_live_reader_create(const VslLiveReplica*, const VslLiveOptions*, VslLiveReader**);
void vsl_live_reader_destroy(VslLiveReader*);
VslLiveStatus vsl_live_reader_state(const VslLiveReader*, uint64_t* position, uint32_t* complete);
VslLiveStatus vsl_live_reader_append(VslLiveReader*, VslLiveBytes, VslLiveReceiveResult*);
VslLiveStatus vsl_live_reader_finish(VslLiveReader*, VslLiveReplica*, uint32_t authoritative, VslLiveReceiveResult*);

#ifdef __cplusplus
}
#endif
#endif
