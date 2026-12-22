#pragma once
#include <vsl/blob/blob.hpp>
#include <vsl/vsl_blob_c.h>
#include "bridge.hpp"
#ifdef VSL_BLOB_C_HAS_WINDOW
#include "window_bridge.hpp"
#endif
#ifdef VSL_BLOB_C_HAS_STORE
#include <vsl/blob/store.hpp>
#endif
#include <memory>
#include <utility>

struct VslBlobReader { vsl::blob::Reader value; };
struct VslBlobView { vsl::blob::ByteView value; };
struct VslBlobWriter {
    std::unique_ptr<vsl::blob::Writer> value;
#ifdef VSL_BLOB_C_HAS_WINDOW
    std::unique_ptr<vsl::window::TextReader> receiver{};
#endif
#ifdef VSL_BLOB_C_HAS_STORE
    vsl::blob::StagedWriter* staged{};
#endif
};

namespace vsl::blob_c {
inline VslBlobRef ref(blob::BlobRef r) noexcept { return {r.id,r.revision,r.size,r.hash}; }
inline blob::BlobRef ref(VslBlobRef r) noexcept { return {r.id,r.revision,r.size,r.hash}; }

template<class Handle, class F>
VslLiveStatus make(Handle** out, F build) noexcept {
    return live_c::guard([&] {
        live_c::require(out);
        *out = nullptr;
        *out = new Handle{build()};
    });
}
}
