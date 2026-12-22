#ifndef VSL_BLOB_C_H
#define VSL_BLOB_C_H
#include <stddef.h>
#include <stdint.h>
#include <vsl/vsl_live_c.h>
#ifdef VSL_BLOB_C_HAS_WINDOW
#include <vsl/vsl_window_c.h>
#endif
#ifdef VSL_BLOB_C_HAS_CACHE
#include <vsl/vsl_window_cache_c.h>
#endif
#ifdef VSL_BLOB_C_HAS_STORAGE
#include <vsl/vsl_storage_c.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_BLOB_ABI_VERSION 1u
typedef struct VslBlobReader VslBlobReader;
typedef struct VslBlobWriter VslBlobWriter;
typedef struct VslBlobView VslBlobView;
typedef struct VslBlobRef { uint64_t id, revision, size, hash; } VslBlobRef;
typedef struct VslBlobReadRange { uint64_t offset; size_t size; uint32_t priority; } VslBlobReadRange;

uint32_t vsl_blob_abi_version(void);
/* Inputs are borrowed for the call. Successful handles own independent lifetimes. */
VslLiveStatus vsl_blob_reader_from_bytes(VslLiveBytes, VslBlobReader**);
VslLiveStatus vsl_blob_reader_from_replica(const VslReplicaView*, uint64_t id, VslLiveString field, VslBlobReader**);
void vsl_blob_reader_destroy(VslBlobReader*);
VslLiveStatus vsl_blob_reader_ref(const VslBlobReader*, VslBlobRef*);
VslLiveStatus vsl_blob_reader_read_at(const VslBlobReader*, uint64_t offset, uint8_t* dst, size_t count);
/* OK with null output means no direct view. Out-of-range requests fail. */
VslLiveStatus vsl_blob_reader_try_view(const VslBlobReader*, uint64_t offset, size_t count, VslBlobView**);
VslLiveStatus vsl_blob_reader_prefetch(const VslBlobReader*, const VslBlobReadRange* ranges, size_t count,
    size_t budget, size_t gap, VslBlobView** views, size_t* reads, uint64_t* bytes);
VslLiveStatus vsl_blob_reader_verify(const VslBlobReader*, size_t block, uint32_t* valid);
VslLiveStatus vsl_blob_view_from_packet(const VslLivePacket*, VslBlobView**);
VslLiveStatus vsl_blob_view_slice(const VslBlobView*, size_t offset, size_t count, VslBlobView**);
/* Returned bytes are borrowed until this view is destroyed. */
VslLiveStatus vsl_blob_view_bytes(const VslBlobView*, VslLiveBytes*);
void vsl_blob_view_destroy(VslBlobView*);

VslLiveStatus vsl_blob_writer_memory(uint64_t limit, VslBlobWriter**);
VslLiveStatus vsl_blob_writer_append(VslBlobWriter*, VslLiveBytes);
VslLiveStatus vsl_blob_writer_size(const VslBlobWriter*, uint64_t*);
/* A finished writer must still be destroyed. Serialize operations on each handle. */
VslLiveStatus vsl_blob_writer_finish(VslBlobWriter*, VslBlobReader**);
void vsl_blob_writer_destroy(VslBlobWriter*);

#ifdef VSL_BLOB_C_HAS_STORE
typedef struct VslBlobStore VslBlobStore;
typedef struct VslBlobStoreOptions {
    uint32_t struct_size, version, use_mmap, reserved;
    uint64_t max_bytes, max_mapping_bytes;
} VslBlobStoreOptions;
VslLiveStatus vsl_blob_store_options_init(VslBlobStoreOptions*, uint32_t struct_size);
VslLiveStatus vsl_blob_store_open(VslLiveString directory, const VslBlobStoreOptions*, VslBlobStore**);
void vsl_blob_store_destroy(VslBlobStore*);
VslLiveStatus vsl_blob_store_begin(const VslBlobStore*, VslBlobWriter**);
VslLiveStatus vsl_blob_store_reader(const VslBlobStore*, VslBlobRef, VslBlobReader**);
/* Retire a segment only after removing all durable references. */
VslLiveStatus vsl_blob_store_erase(const VslBlobStore*, VslBlobRef, uint32_t* erased);
VslLiveStatus vsl_blob_store_stage(const VslBlobStore*, VslBlobWriter**);
VslLiveStatus vsl_blob_writer_checkpoint(VslBlobWriter*, VslBlobRef* prefix);
VslLiveStatus vsl_blob_store_resume(const VslBlobStore*, VslBlobRef prefix, VslBlobWriter**);
VslLiveStatus vsl_blob_store_discard(const VslBlobStore*, uint64_t id, uint32_t* discarded);
#endif

#ifdef VSL_BLOB_C_HAS_STORAGE
VslLiveStatus vsl_blob_storage_publisher_open(const VslStorageOptions*, const VslLiveSchema*, const VslStorageLimits*,
    const VslBlobStore*, size_t threshold, uint32_t verify, VslStoragePublisher**);
VslLiveStatus vsl_blob_storage_replica_open(const VslStorageOptions*, const VslLiveSchema*, const VslStorageLimits*,
    const VslBlobStore*, size_t threshold, uint32_t verify, VslStorageReplica**);
VslLiveStatus vsl_blob_reader_from_publisher(const VslStoragePublisher*, uint64_t id, VslLiveString field, VslBlobReader**);
#endif

#ifdef VSL_BLOB_C_HAS_WINDOW
VslLiveStatus vsl_blob_timeline_append(VslTimeline*, uint64_t id, uint64_t order, const VslBlobReader*, uint64_t source);
VslLiveStatus vsl_blob_timeline_revise(VslTimeline*, uint64_t id, const VslBlobReader*, uint64_t source);
VslLiveStatus vsl_blob_reader_from_timeline(const VslTimeline*, uint64_t id, VslBlobReader**);
/* Bind a fresh writer to a Window reference. Only verified Window chunks may follow. */
VslLiveStatus vsl_blob_writer_bind_window(VslBlobWriter*, VslWindowTextRef);
VslLiveStatus vsl_blob_writer_append_window(VslBlobWriter*, VslLiveBytes packet, VslWindowStatus*);
typedef VslLiveStatus (*VslBlobFetchChunk)(void* user, VslWindowTextRef target, uint64_t offset, size_t count, VslLivePacket** out);
VslLiveStatus vsl_blob_timeline_block_manifest(const VslTimeline*, VslWindowTextRef target, uint32_t content_defined, VslLivePacket**);
VslLiveStatus vsl_blob_sync_blocks(VslWindowTextRef base, const VslBlobReader* cached, VslWindowTextRef target,
    VslLiveBytes manifest, uint64_t max_missing, VslBlobFetchChunk fetch, void* user, VslBlobReader**);
#endif

#ifdef VSL_BLOB_C_HAS_CACHE
VslLiveStatus vsl_blob_cache_store(VslWindowCache*, uint64_t id, uint64_t revision, const VslBlobReader*, uint32_t* stored);
VslLiveStatus vsl_blob_reader_from_cache(const VslWindowCache*, uint64_t id, uint64_t revision, VslBlobReader**);
#endif

#ifdef __cplusplus
}
#endif
#endif
