#ifndef VSL_WINDOW_C_H
#define VSL_WINDOW_C_H
#include <vsl/vsl_live_c.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define VSL_WINDOW_ABI_VERSION 1u
typedef struct VslTimeline VslTimeline;
typedef struct VslWindow VslWindow;
typedef struct VslWindowPage VslWindowPage;
typedef struct VslWindowBatch VslWindowBatch;
typedef struct VslWindowTextReader VslWindowTextReader;
typedef struct VslWindowDecoder VslWindowDecoder;
typedef uint32_t VslWindowStatus;
enum { VSL_WINDOW_APPLIED, VSL_WINDOW_DUPLICATE, VSL_WINDOW_STALE, VSL_WINDOW_GAP,
       VSL_WINDOW_WRONG_COLLECTION, VSL_WINDOW_WRONG_EPOCH, VSL_WINDOW_ORDERING_CHANGED,
       VSL_WINDOW_SCOPE_CHANGED, VSL_WINDOW_BASELINE_CHANGED, VSL_WINDOW_EXPIRED,
       VSL_WINDOW_CONFLICT, VSL_WINDOW_CANCELLED, VSL_WINDOW_BUDGET_EXCEEDED };
enum { VSL_WINDOW_SNAPSHOT, VSL_WINDOW_APPEND, VSL_WINDOW_REVISE, VSL_WINDOW_ERASE,
       VSL_WINDOW_APPEND_TEXT, VSL_WINDOW_INVALIDATE };
typedef struct VslWindowIdentity { uint64_t collection, epoch, ordering, scope, baseline; } VslWindowIdentity;
typedef struct VslWindowRange { uint64_t first, last; } VslWindowRange;
typedef struct VslWindowCursor { VslWindowIdentity identity; uint64_t revision, order; } VslWindowCursor;
typedef struct VslWindowPosition { VslWindowIdentity identity; uint64_t revision, source, tail; } VslWindowPosition;
typedef struct VslWindowTextRef { VslWindowIdentity identity; uint64_t id, revision, bytes, hash; } VslWindowTextRef;
/* Text borrows the source until mutation or destruction. A nonzero reference.id denotes external text. */
typedef struct VslWindowRecord { uint64_t id, order, revision; VslLiveString text; VslWindowTextRef reference; } VslWindowRecord;
typedef struct VslWindowPageInfo {
    VslWindowPosition position;
    VslWindowRange coverage;
    VslWindowCursor before, after;
    uint64_t count, offset;
    uint32_t kind;
} VslWindowPageInfo;
typedef struct VslWindowBatchInfo {
    VslWindowPosition next;
    uint64_t count, bytes, required_bytes;
    uint32_t has_more;
    VslWindowStatus status;
} VslWindowBatchInfo;

uint32_t vsl_window_abi_version(void);
VslLiveStatus vsl_timeline_create(VslWindowIdentity, size_t history_bytes, size_t inline_limit, VslTimeline**);
void vsl_timeline_destroy(VslTimeline*);
VslLiveStatus vsl_timeline_position(const VslTimeline*, VslWindowPosition*);
VslLiveStatus vsl_timeline_append(VslTimeline*, uint64_t id, uint64_t order, VslLiveString, uint64_t source);
VslLiveStatus vsl_timeline_revise(VslTimeline*, uint64_t id, VslLiveString, uint64_t source);
VslLiveStatus vsl_timeline_erase(VslTimeline*, uint64_t id, uint64_t source);
VslLiveStatus vsl_timeline_append_text(VslTimeline*, uint64_t id, uint64_t offset, VslLiveString, uint64_t source);
VslLiveStatus vsl_timeline_find(const VslTimeline*, uint64_t id, VslWindowRecord*);
VslLiveStatus vsl_timeline_latest(const VslTimeline*, size_t count, VslWindowPage**);
VslLiveStatus vsl_timeline_around(const VslTimeline*, uint64_t id, size_t left, size_t right, VslWindowPage**);
VslLiveStatus vsl_timeline_seek(const VslTimeline*, uint64_t order, size_t left, size_t right, VslWindowPage**);
/* Cursor errors return OK with a protocol status and a null handle. */
VslLiveStatus vsl_timeline_before(const VslTimeline*, VslWindowCursor, size_t count, VslWindowStatus*, VslWindowPage**);
VslLiveStatus vsl_timeline_after(const VslTimeline*, VslWindowCursor, size_t count, VslWindowStatus*, VslWindowPage**);
VslLiveStatus vsl_timeline_refresh(const VslTimeline*, const VslWindowPage*, VslWindowStatus*, VslWindowPage**);
VslLiveStatus vsl_timeline_expire_before(VslTimeline*, uint64_t revision);
VslLiveStatus vsl_timeline_resume(const VslTimeline*, VslWindowPosition, size_t max_bytes, size_t max_packets,
                                 const VslWindowRange* interest, VslWindowBatch**);
void vsl_window_batch_destroy(VslWindowBatch*);
VslLiveStatus vsl_window_batch_info(const VslWindowBatch*, VslWindowBatchInfo*);
VslLiveStatus vsl_window_batch_packet(const VslWindowBatch*, size_t index, VslLivePacket**);

void vsl_window_page_destroy(VslWindowPage*);
VslLiveStatus vsl_window_page_info(const VslWindowPage*, VslWindowPageInfo*);
VslLiveStatus vsl_window_page_at(const VslWindowPage*, size_t index, VslWindowRecord*);
VslLiveStatus vsl_window_page_digest(const VslWindowPage*, uint64_t*);
VslLiveStatus vsl_window_page_encode(const VslWindowPage*, VslLivePacket**);
VslLiveStatus vsl_window_page_decode(VslLiveBytes, VslWindowPage**);
VslLiveStatus vsl_window_decoder_create(VslWindowDecoder**);
void vsl_window_decoder_destroy(VslWindowDecoder*);
VslLiveStatus vsl_window_decoder_reset(VslWindowDecoder*);
/* Consumes at most one page. A null page on success requests more input. */
VslLiveStatus vsl_window_decoder_feed(VslWindowDecoder*, VslLiveBytes, size_t* consumed, VslWindowPage**);

VslLiveStatus vsl_window_create(VslWindowIdentity, size_t max_records, size_t max_bytes, VslWindow**);
void vsl_window_destroy(VslWindow*);
VslLiveStatus vsl_window_position(const VslWindow*, VslWindowPosition*);
VslLiveStatus vsl_window_usage(const VslWindow*, size_t* records, size_t* bytes, uint32_t* complete);
VslLiveStatus vsl_window_merge(VslWindow*, const VslWindowPage*, VslWindowStatus*);
VslLiveStatus vsl_window_reset(VslWindow*, const VslWindowPage*, VslWindowStatus*);
VslLiveStatus vsl_window_reset_authoritative(VslWindow*, const VslWindowPage*, VslWindowPosition expected, VslWindowStatus*);
VslLiveStatus vsl_window_find(const VslWindow*, uint64_t id, VslWindowRecord*);
VslLiveStatus vsl_window_pin(VslWindow*, uint64_t id);
VslLiveStatus vsl_window_unpin(VslWindow*);
VslLiveStatus vsl_window_evict(VslWindow*, VslWindowRange);
VslLiveStatus vsl_window_ranges(const VslWindow*, VslWindowRange* dst, size_t capacity, size_t* required);
VslLiveStatus vsl_window_gaps(const VslWindow*, VslWindowRange* dst, size_t capacity, size_t* required);
VslLiveStatus vsl_window_snapshot(const VslWindow*, VslWindowRange, VslWindowPage**);

VslLiveStatus vsl_timeline_read_chunk(const VslTimeline*, VslWindowTextRef, uint64_t offset, size_t count,
                                     VslWindowStatus*, VslLivePacket**);
VslLiveStatus vsl_window_text_reader_create(VslWindowTextRef, VslWindowTextReader**);
void vsl_window_text_reader_destroy(VslWindowTextReader*);
VslLiveStatus vsl_window_text_reader_append(VslWindowTextReader*, VslLiveBytes, VslWindowStatus*);
VslLiveStatus vsl_window_text_reader_progress(const VslWindowTextReader*, uint64_t* offset, uint32_t* complete);
/* Borrow completed text until reader destruction. */
VslLiveStatus vsl_window_text_reader_text(const VslWindowTextReader*, VslLiveString*);
#ifdef __cplusplus
}
#endif
#endif
