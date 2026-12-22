precondition(vsl_window_abi_version() == VSL_WINDOW_ABI_VERSION)
let identity = VslWindowIdentity(collection: 1, epoch: 1, ordering: 1, scope: 1, baseline: 1)
var timeline: OpaquePointer?
precondition(vsl_timeline_create(identity, 65536, 4, &timeline) == VSL_LIVE_OK)
defer { vsl_timeline_destroy(timeline) }
let body = "\u{5206}\u{5757}"
let status = body.withCString {
    vsl_timeline_append(timeline, 1, 1, VslLiveString(data: $0, size: body.utf8.count), 1)
}
precondition(status == VSL_LIVE_OK)
var page: OpaquePointer?
precondition(vsl_timeline_latest(timeline, 1, &page) == VSL_LIVE_OK)
defer { vsl_window_page_destroy(page) }
var window: OpaquePointer?
precondition(vsl_window_create(identity, 8, 4096, &window) == VSL_LIVE_OK)
defer { vsl_window_destroy(window) }
var result = VslWindowStatus.max
precondition(vsl_window_merge(window, page, &result) == VSL_LIVE_OK)
precondition(result == VSL_WINDOW_APPLIED)
var row = VslWindowRecord()
precondition(vsl_window_find(window, 1, &row) == VSL_LIVE_OK)
precondition(row.reference.id == 1 && row.reference.bytes == body.utf8.count)
