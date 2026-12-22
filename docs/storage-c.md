# Durable replication from C11

Enable `VSL_BUILD_STORAGE=ON` and `VSL_BUILD_LIVE_C=ON` with SQLite available. Link `verySL::vsl_storage_c` and include `<vsl/vsl_storage_c.h>`. This static target provides the Live C dependency. Use a C++ linker for the final executable. Model parsing through the original C API also requires `verySL::vsl_c`.

## Opening a database

```c
#include <vsl/vsl_storage_c.h>

VslLiveStatus open_tasks(const VslLiveSchema* schema, VslStoragePublisher** out) {
    VslStorageOptions options;
    VslLiveStatus rc = vsl_storage_options_init(&options, sizeof options);
    if (rc != VSL_LIVE_OK) return rc;
    options.path = (VslLiveString){"tasks.db", 8};
    options.stream = 7;
    options.epoch = 3;
    options.subscription = (VslLiveString){"tasks", 5};
    return vsl_storage_publisher_open(&options, schema, out);
}
```

The initializer sets `struct_size`, `version` and the SQLite backend. Leave `reserved` zero. The library accepts larger options with the current version and ignores trailing bytes. Check `vsl_storage_abi_version()` when binding dynamically. Use a nonzero stream and a nonzero publisher epoch. Replicas learn the epoch from an incoming checkpoint.

Use one UTF-8 filesystem path per publisher or replica. SQLite requires WAL support. Reopen with matching schema, role, stream, publisher epoch and scope (`host`, `user`, `subscription`, `permission_version`). Opening restores local state from the stored checkpoint and remaining journal. Scope identifies the data set. The application enforces access control. For an isolated temporary store, choose `VSL_STORAGE_MEMORY` with an empty path. Destroying that handle discards its data.

Initialize `VslStorageLimits` with `vsl_storage_limits_init` and pass it as the third argument to `vsl_storage_publisher_open_ex` or `vsl_storage_replica_open_ex`. Passing `NULL` uses the same defaults as the original open calls. Keep `reserved` zero. `checkpoint_bytes` and `checkpoint_items` bound recoverable state. `segment_records` is part of the database identity and must match on reopen. Publishers can choose `VSL_LIVE_NAMED` or `VSL_LIVE_ADAPTIVE` for `encoding` and cap the number of payload records per resume with `max_resume_records`. All four limits must be positive and fit `size_t`. Allow at least 96 checkpoint bytes.

## Sending and acknowledging changes

1. Bootstrap a new replica with `vsl_storage_publisher_checkpoint_packet` and `vsl_storage_replica_receive`. An empty publisher also provides a valid checkpoint. For large transfers use `vsl_storage_writer_create` and `vsl_storage_reader_create`, stream chunks with `vsl_live_writer_next` and `vsl_live_reader_append`, then call `vsl_storage_reader_finish` on the same replica. Restart the transfer with a new reader if installation fails.
2. Build `VslLiveChanges` with the Live C API. Call `vsl_storage_publisher_publish` with an increasing source cursor. Supply the same nonempty operation ID, cursor and changes when retrying an uncertain commit. Use `vsl_storage_publisher_advance` to record a skipped input. Empty changes also advance the source watermark and produce an empty packet. Send only nonempty packets. The watermark can exceed the cursor in the published head.
3. Inspect `delivery` and `reason` after every successful receive. A successful ABI call can report a duplicate, a stale frame or a resynchronization request. `vsl_storage_replica_received_ack` tracks the accepted input and can lead `vsl_storage_replica_ack` (the applied state) after a write failure. Advertise `vsl_storage_replica_durable_ack` when the peer requires restart-safe progress. SQLite commits synchronously. `flush` additionally requests a WAL checkpoint and returns the durable ACK. Memory stores always report an all-zero durable ACK, including on flush.
4. Call `vsl_storage_publisher_resume` with the peer ACK and byte and packet limits. Inspect `vsl_live_resume_info`, retry with `required_bytes` on budget exhaustion and read packets with `vsl_live_resume_packet`. Use a fresh checkpoint when journal history has expired. `next` describes the returned batch. Only the peer can confirm its application.

Local `publisher_checkpoint` and `replica_checkpoint` persist recovery snapshots. Pass a chunk size such as 65536 bytes. A subsequent `compact` removes covered log entries and can shorten the resume window. These operations do not send data to the peer.

## Receipt retention

Initialize `VslStorageReceiptStats.struct_size` and `.version` with the structure size and `VSL_STORAGE_ABI_VERSION`. Call `vsl_storage_publisher_receipt_stats` for the retained count, bytes, oldest source cursor and released boundary. Compaction preserves receipts. Once retries are ruled out through a source cursor, `vsl_storage_publisher_release_receipts_through(publisher, cursor, &removed)` permanently removes receipts up to and including that cursor. The boundary can only advance to the current source watermark or an earlier unreleased position. Repeating the same release returns zero removals. Keep the default permanent retention if a safe retry boundary is unknown.

## Predictions

`vsl_storage_replica_view(replica)` borrows a read-only `const VslReplicaView*` until replica destruction. `vsl_replica_view_ack` reads the latest applied position. Pass this view directly to the [prediction API](feedback.md) when linking `verySL::vsl_prediction_c`. Predictions stay local and use the applied state even when the received ACK is ahead. Serialize view access with replica operations. Acquire a new view after reopening the database.

## Ownership, threads and errors

Serialize all calls on each handle, including reads and destruction. Keep one active owner per database. Inputs are borrowed for the call. An opened handle retains its schema, and publishing preserves the caller's changes. Release storage handles with `vsl_storage_publisher_destroy` or `vsl_storage_replica_destroy`. Release packets, batches, writers and readers with their corresponding `vsl_live_*_destroy` functions. Packets survive destruction of their publisher or batch. `vsl_live_packet_bytes` exposes a contiguous read-only view valid until packet destruction.

For `vsl_live_packet_copy` and the storage `ids` calls, pass `NULL` and zero capacity to query the count. `VSL_LIVE_BUFFER_TOO_SMALL` sets `required` without copying. Counts measure bytes for packets and `uint64_t` elements for IDs. Text from `get` is length-delimited, may contain NUL, and remains valid until the next get, mutation or destruction on that handle.

Check `VslLiveStatus` before reading outputs. Failed handle creation clears the output pointer. Read `vsl_live_last_error()` on the calling thread before the next status-returning call. The ABI catches C++ exceptions, mapping allocation failures to `VSL_LIVE_OUT_OF_MEMORY` and storage exceptions to `VSL_LIVE_ERROR`. After an uncertain write failure, reopen and check the recovered ACK and source watermark before retrying.
