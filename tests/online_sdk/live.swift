var options = VslLiveOptions()
precondition(vsl_live_options_init(&options, UInt32(MemoryLayout<VslLiveOptions>.size)) == VSL_LIVE_OK)
precondition(options.version == vsl_live_abi_version())
var changes: OpaquePointer?
precondition(vsl_live_changes_create(&changes) == VSL_LIVE_OK)
defer { vsl_live_changes_destroy(changes) }
let status = "body".withCString { field in
    "\u{4E00}".withCString { text in
        vsl_live_changes_append(changes, 1, VslLiveString(data: field, size: 4), 0,
                                VslLiveString(data: text, size: 3))
    }
}
precondition(status == VSL_LIVE_OK)
precondition(vsl_live_changes_clear(changes) == VSL_LIVE_OK)
