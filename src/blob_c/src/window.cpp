#include "blob_bridge.hpp"
#include <vsl/window/manifest.hpp>
#ifdef VSL_BLOB_C_HAS_CACHE
#include "cache_bridge.hpp"
#endif
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

using namespace vsl::live_c;
using namespace vsl::blob_c;
namespace w = vsl::window;

extern "C" {
VslLiveStatus vsl_blob_timeline_append(VslTimeline* h, uint64_t id, uint64_t order, const VslBlobReader* data, uint64_t src) {
    return guard([&] { require(h && data); h->value.append_blob(id,order,data->value,src); });
}
VslLiveStatus vsl_blob_timeline_revise(VslTimeline* h, uint64_t id, const VslBlobReader* data, uint64_t src) {
    return guard([&] { require(h && data); h->value.revise_blob(id,data->value,src); });
}
VslLiveStatus vsl_blob_reader_from_timeline(const VslTimeline* h, uint64_t id, VslBlobReader** out) {
    return make(out,[&] { require(h); return h->value.text_reader(id); });
}
VslLiveStatus vsl_blob_writer_bind_window(VslBlobWriter* h, VslWindowTextRef r) {
    return guard([&] {
        require(h && h->value && !h->receiver);
        w::TextReference x{vsl::window_c::identity(r.identity),r.id,r.revision,r.bytes,r.hash};
        h->receiver = std::make_unique<w::TextReader>(x,*h->value);
    });
}
VslLiveStatus vsl_blob_writer_append_window(VslBlobWriter* h, VslLiveBytes packet, VslWindowStatus* out) {
    return guard([&] {
        require(h && h->receiver && out);
        *out = static_cast<VslWindowStatus>(h->receiver->append(bytes(packet)));
    });
}
VslLiveStatus vsl_blob_timeline_block_manifest(const VslTimeline* h, VslWindowTextRef r, uint32_t cdc, VslLivePacket** out) {
    return make(out,[&] {
        require(h);
        w::TextReference x{vsl::window_c::identity(r.identity),r.id,r.revision,r.bytes,r.hash};
        return std::make_shared<const vsl::live::Packet>(w::block_manifest(h->value,x,cdc != 0));
    });
}
VslLiveStatus vsl_blob_sync_blocks(VslWindowTextRef base, const VslBlobReader* cached, VslWindowTextRef target,
    VslLiveBytes manifest, uint64_t max_missing, VslBlobFetchChunk fetch, void* user, VslBlobReader** out) {
    return make(out,[&] {
        require(cached && fetch);
        w::TextReference b{vsl::window_c::identity(base.identity),base.id,base.revision,base.bytes,base.hash};
        w::TextReference t{vsl::window_c::identity(target.identity),target.id,target.revision,target.bytes,target.hash};
        const auto source = cached->value.ref().id ? cached->value : cached->value.identified(base.id,base.revision);
        return w::sync_blocks(b,source,t,bytes(manifest),max_missing,
            [&](const w::TextReference& ref, uint64_t offset, std::size_t count) -> w::SharedPacket {
                VslLivePacket* pkt = nullptr;
                VslWindowTextRef cref{target.identity,ref.id,ref.revision,ref.bytes,ref.hash};
                auto st = fetch(user,cref,offset,count,&pkt);
                std::unique_ptr<VslLivePacket> guard_pkt(pkt);
                if (st != VSL_LIVE_OK) throw Failure{st,"chunk fetch callback failed"};
                require(guard_pkt && guard_pkt->value,"null chunk packet");
                return guard_pkt->value;
            });
    });
}
#ifdef VSL_BLOB_C_HAS_CACHE
VslLiveStatus vsl_blob_cache_store(VslWindowCache* h, uint64_t id, uint64_t rev, const VslBlobReader* data, uint32_t* stored) {
    return guard([&] { require(h && data && stored); *stored = h->value.store_blob(id,rev,data->value); });
}
VslLiveStatus vsl_blob_reader_from_cache(const VslWindowCache* h, uint64_t id, uint64_t rev, VslBlobReader** out) {
    return make(out,[&] {
        require(h);
        auto reader = h->value.open_blob(id,rev);
        if (!reader) throw Failure{VSL_LIVE_NOT_FOUND,"missing cached body"};
        return std::move(*reader);
    });
}
#endif
}
