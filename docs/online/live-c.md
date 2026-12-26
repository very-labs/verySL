# Live synchronization from C11

Enable `VSL_BUILD_LIVE_C` in a full build. Include `<vsl/vsl_live_c.h>` and link `verySL::vsl_live_c`. This static library uses the C++ runtime. Use a C++ linker for the final binary. Programs using `VslModel` or `VslView` also include `<vsl/vsl_c.h>` and link `verySL::vsl_c` from the **same build**. A program supplying only VSLB needs no legacy C API. Existing `vsl_live_session_*` functions remain separate.

The [standalone C11 example](../../tests/c/test_live_c.c) builds and runs with the following commands from the repository root.

```sh
cmake -S . -B build/live-example -DVSL_BUILD_TESTS=ON -DVSL_BUILD_LIVE_C=ON
cmake --build build/live-example --target test_live_c --config Release
ctest --test-dir build/live-example -C Release -R '^vsl_live_c$' --output-on-failure
```

## ABI and ownership

`vsl_live_abi_version()` reports `VSL_LIVE_ABI_VERSION`. Protocol values and status codes have fixed widths. In-memory ranges use `size_t`. Pass `NULL` for default options or call `vsl_live_options_init(&options, sizeof options)` before overriding fields. Version 1 accepts larger structures with the same prefix and ignores trailing fields. Defaults are named encoding, 4 MiB history, 16 MiB and 262144 items for checkpoint limits. Adaptive encoding requires matching schemas.

Every nonzero `VslLiveStatus` is a call failure. Read `vsl_live_last_error()` immediately on that thread. The diagnostic is borrowed, limited to 511 bytes plus a terminator, and replaced on the next status-returning call. C++ exceptions are translated to status codes. Only inspect outputs after success, except for required sizes on `VSL_LIVE_BUFFER_TOO_SMALL`. Use fresh output slots for handles. On failure a provided handle slot is set to `NULL`. Destroy every successful handle once with its matching destroy function. Destroying `NULL` is safe.

Serialize all access to each mutable handle, including reads and destruction. Separate handles can share immutable schema and packet storage across threads. Keep the handle alive for every concurrent read. No transport, scheduling or locking is provided.

| Range or handle | Lifetime and ownership |
| --- | --- |
| Input strings and bytes | Borrowed during a call only. Use byte lengths, no terminator. `NULL` is valid for an empty range. Embedded zero bytes are preserved in text. |
| Schema | Construction freezes a model or copies and verifies VSLB from a buffer or view. Keep the original view's backing bytes valid through construction. Source memory can then be released. Publishers, replicas and retained handles share the frozen data. |
| Names from schema queries | Borrowed until the schema handle is destroyed. |
| Change batch | Owns all edits and strings. Clear or destroy explicitly after publication. |
| Packet | Immutable. `packet_bytes` borrows contiguous storage until packet destruction. `packet_retain` creates another handle sharing the bytes. `resume_packet` also returns an independent handle. |
| Replica scalar text | Borrowed through the next get, receive, reset, reader finish or replica destruction, whichever comes first. Copy before that call. |
| Output buffers | Caller-owned. `packet_copy` counts bytes and `replica_ids` counts `uint64_t` elements. Pass `NULL, 0` to query size. Insufficient capacity reports the full size and writes no partial data. |

For asynchronous sends retain a packet, query the retained handle's byte range, and destroy that handle only after the transport releases the range. Sending does not require the original batch, publisher or resume history to stay alive. Retained packets can outlive the history budget, so bound the transport queue separately.

## Publish and recover

1. Create a schema with `vsl_live_schema_from_model`, `vsl_live_schema_from_vslb` or `vsl_live_schema_from_view`. Exchange both schema and base hashes. The former covers field types and names, the latter includes defaults. Type and field enumeration uses zero-based lexical order. A field ID is stable by name across schema edits. Its dictionary index is schema-local. Use the `VSL_LIVE_INT`, `VSL_LIVE_FLOAT` and `VSL_LIVE_STRING` tags for scalars.
2. Create a publisher with a nonzero stream and epoch, and a replica with that stream. Populate changes with splice, move, set, reset and append. Move uses a destination index after removal. Append requires the current byte length as offset. Publish the nonempty batch with a strictly increasing cursor. One successful transaction advances the head by one revision. A rejected transaction leaves the logical state and head unchanged. The batch stays available for retry.
3. Bootstrap a fresh replica with a full or segmented checkpoint. Use `vsl_live_replica_receive` for full checkpoints and subsequent deltas. Pass the peer's advertised schema hash when available. `VSL_LIVE_OK` only indicates the call completed. Inspect `delivery`, `reason` and the returned current Ack. Applied, duplicate and stale are distinct. A resync result leaves the replica unchanged.
4. After disconnect, call `vsl_live_publisher_resume` with the last confirmed Ack, byte budget and packet count. Use `SIZE_MAX` for either unbounded budget. Read `vsl_live_resume_info` and process packets in order. `next` is the predicted Ack after the batch. Confirm receipt before advancing the peer's saved Ack. When `has_more` is set, `required_bytes` gives the next packet size. Increase the budget if no packet fits. History expiration or an absent baseline requires a checkpoint. Check stream, epoch and base compatibility before recovery. `vsl_live_publisher_history` reports the configured byte budget and retained payload bytes.
5. Use `vsl_live_replica_ids` to enumerate object IDs and `vsl_live_replica_get` to read fields. For large text, query `vsl_live_replica_text_size` and repeatedly call `vsl_live_replica_read_text`, advancing by `written` bytes. Each read returns at most the supplied capacity and adds no terminator. UTF-8 characters may span reads.

## Segmented checkpoints and authority

A writer pins the publisher state at creation and may outlive the publisher. Choose a chunk budget greater than 85 bytes. `writer_estimate` computes the remaining encoded size at that budget. Send `writer_next` packets until `writer_state` reports done. Retain packets for retransmission. A complete state larger than the single-frame limit requires segmented transfer and sufficiently large checkpoint limits at both ends.

Create a reader against the destination replica. Append chunks in order and check each receive result. The immediately previous identical chunk can be retried. A missing chunk requires retransmission from the reader position. Append stages changes privately. Only `reader_finish` can replace the destination. Pass `0` for normal recovery. If the replica changed during transfer, discard that reader and start again with the current Ack.

Use `vsl_live_replica_reset` only for a trusted full checkpoint and supply the exact expected local Ack. For a trusted segmented checkpoint, pass `1` to `reader_finish`. These operations allow correction of same-revision divergence while still enforcing identity, freshness, state and integrity checks. Checksums do not authenticate the sender. See [layer synchronization](layer-sync.md) for the underlying protocol.
