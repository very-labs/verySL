#include "blob_bridge.hpp"
#include "replica_view.hpp"
#include <vsl/blob/batch.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace vsl::live_c;
using namespace vsl::blob_c;
namespace b = vsl::blob;

extern "C" {
uint32_t vsl_blob_abi_version(void) { return VSL_BLOB_ABI_VERSION; }
VslLiveStatus vsl_blob_reader_from_bytes(VslLiveBytes data, VslBlobReader** out) {
    return make(out,[&] {
        require(data.data || !data.size);
        return b::Reader::memory(data.size ? std::string(reinterpret_cast<const char*>(data.data),data.size) : std::string{});
    });
}
VslLiveStatus vsl_blob_reader_from_replica(const VslReplicaView* h, uint64_t id, VslLiveString field, VslBlobReader** out) {
    return make(out,[&] { require(h); return applied(h).view().text_reader(id,view(field)); });
}
void vsl_blob_reader_destroy(VslBlobReader* h) { delete h; }
VslLiveStatus vsl_blob_reader_ref(const VslBlobReader* h, VslBlobRef* out) {
    return guard([&] { require(h && out); *out = ref(h->value.ref()); });
}
VslLiveStatus vsl_blob_reader_read_at(const VslBlobReader* h, uint64_t offset, uint8_t* dst, size_t count) {
    return guard([&] {
        require(h && (dst || !count));
        require(offset <= h->value.size() && count <= h->value.size() - offset,"invalid read range");
        h->value.read_at(offset,{dst,count});
    });
}
VslLiveStatus vsl_blob_reader_try_view(const VslBlobReader* h, uint64_t offset, size_t count, VslBlobView** out) {
    return guard([&] {
        require(out);
        *out = nullptr;
        require(h && offset <= h->value.size() && count <= h->value.size() - offset,"invalid view range");
        if (auto v = h->value.try_view(offset,count)) *out = new VslBlobView{std::move(*v)};
    });
}
VslLiveStatus vsl_blob_reader_prefetch(const VslBlobReader* h, const VslBlobReadRange* ranges, size_t count,
    size_t budget, size_t gap, VslBlobView** views, size_t* reads, uint64_t* out_bytes) {
    return guard([&] {
        require(h && ((ranges && views) || !count));
        for (size_t i = 0; i < count; ++i) views[i] = nullptr;
        std::vector<b::ReadRange> req;
        req.reserve(count);
        for (size_t i = 0; i < count; ++i) req.push_back({ranges[i].offset,ranges[i].size,ranges[i].priority});
        auto batch = b::prefetch(h->value,req,budget,gap);
        std::vector<std::unique_ptr<VslBlobView>> owned;
        owned.reserve(batch.views.size());
        for (auto& v : batch.views) owned.push_back(std::make_unique<VslBlobView>(VslBlobView{std::move(v)}));
        for (size_t i = 0; i < owned.size(); ++i) views[i] = owned[i].release();
        if (reads) *reads = batch.reads;
        if (out_bytes) *out_bytes = batch.bytes;
    });
}
VslLiveStatus vsl_blob_reader_verify(const VslBlobReader* h, size_t block, uint32_t* valid) {
    return guard([&] { require(h && block && valid); *valid = h->value.verify(block); });
}
VslLiveStatus vsl_blob_view_from_packet(const VslLivePacket* h, VslBlobView** out) {
    return make(out,[&] { require(h && h->value); return b::ByteView(h->value,*h->value); });
}
VslLiveStatus vsl_blob_view_slice(const VslBlobView* h, size_t offset, size_t count, VslBlobView** out) {
    return make(out,[&] {
        require(h && offset <= h->value.size() && count <= h->value.size() - offset,"invalid slice range");
        return h->value.slice(offset,count);
    });
}
VslLiveStatus vsl_blob_view_bytes(const VslBlobView* h, VslLiveBytes* out) {
    return guard([&] { require(h && out); *out = {h->value.bytes().data(),h->value.size()}; });
}
void vsl_blob_view_destroy(VslBlobView* h) { delete h; }

VslLiveStatus vsl_blob_writer_memory(uint64_t limit, VslBlobWriter** out) {
    return make(out,[&] { return b::memory_writer(limit); });
}
VslLiveStatus vsl_blob_writer_append(VslBlobWriter* h, VslLiveBytes data) {
    return guard([&] {
        require(h && h->value);
#ifdef VSL_BLOB_C_HAS_WINDOW
        require(!h->receiver,"writer bound to Window");
#endif
        h->value->append(bytes(data));
    });
}
VslLiveStatus vsl_blob_writer_size(const VslBlobWriter* h, uint64_t* out) {
    return guard([&] { require(h && h->value && out); *out = h->value->size(); });
}
VslLiveStatus vsl_blob_writer_finish(VslBlobWriter* h, VslBlobReader** out) {
    return make(out,[&] {
        require(h && h->value);
#ifdef VSL_BLOB_C_HAS_WINDOW
        require(!h->receiver || h->receiver->complete(),"incomplete Window text");
        h->receiver.reset();
#endif
#ifdef VSL_BLOB_C_HAS_STORE
        h->staged = nullptr;
#endif
        auto writer = std::move(h->value);
        return writer->finish();
    });
}
void vsl_blob_writer_destroy(VslBlobWriter* h) { delete h; }
}
