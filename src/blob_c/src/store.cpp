#include "blob_bridge.hpp"
#ifdef VSL_BLOB_C_HAS_STORAGE
#include "storage_bridge.hpp"
#endif
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

using namespace vsl::live_c;
using namespace vsl::blob_c;
namespace b = vsl::blob;
struct VslBlobStore { b::Store value; };

namespace {
VslLiveStatus stage(const VslBlobStore* h, const VslBlobRef* prefix, VslBlobWriter** out) {
    return guard([&] {
        require(out);
        *out = nullptr;
        require(h);
        auto handle = std::make_unique<VslBlobWriter>();
        auto writer = prefix ? h->value.resume(ref(*prefix)) : h->value.stage();
        handle->staged = writer.get();
        handle->value = std::move(writer);
        *out = handle.release();
    });
}

#ifdef VSL_BLOB_C_HAS_STORAGE
template<class H>
VslLiveStatus open_storage(const VslStorageOptions* c, const VslLiveSchema* s, const VslStorageLimits* l,
                           const VslBlobStore* h, size_t threshold, uint32_t verify, H** out) {
    return guard([&] {
        require(out);
        *out = nullptr;
        require(h && verify <= 1);
        vsl::storage::Options options;
        options.blobs = std::make_shared<b::Store>(h->value);
        options.blob_threshold = threshold;
        options.verify_blobs = verify != 0;
        vsl::storage_c::open(c,s,l,out,std::move(options));
    });
}
#endif
}

extern "C" {
VslLiveStatus vsl_blob_store_options_init(VslBlobStoreOptions* c, uint32_t size) {
    return guard([&] {
        require(c && size >= sizeof(*c));
        b::StoreOptions options;
        *c = {size,VSL_BLOB_ABI_VERSION,options.mmap,0,options.max_bytes,options.max_mapping_bytes};
    });
}
VslLiveStatus vsl_blob_store_open(VslLiveString dir, const VslBlobStoreOptions* c, VslBlobStore** out) {
    return make(out,[&] {
        b::StoreOptions options;
        if (c) {
            require(c->struct_size >= sizeof(*c));
            if (c->version != VSL_BLOB_ABI_VERSION)
                throw Failure{VSL_LIVE_UNSUPPORTED_VERSION,"unsupported blob options"};
            require(c->use_mmap <= 1 && !c->reserved);
            options.mmap = c->use_mmap != 0;
            options.max_bytes = c->max_bytes;
            options.max_mapping_bytes = c->max_mapping_bytes;
        }
        auto path = view(dir);
        require(!path.empty() && path.find('\0') == path.npos);
        std::u8string utf8(path.size(),u8'\0');
        std::memcpy(utf8.data(),path.data(),path.size());
        return b::Store(std::filesystem::path(utf8),options);
    });
}
void vsl_blob_store_destroy(VslBlobStore* h) { delete h; }
VslLiveStatus vsl_blob_store_begin(const VslBlobStore* h, VslBlobWriter** out) {
    return make(out,[&] { require(h); return h->value.begin(); });
}
VslLiveStatus vsl_blob_store_reader(const VslBlobStore* h, VslBlobRef r, VslBlobReader** out) {
    return make(out,[&] { require(h); return h->value.open(ref(r)); });
}
VslLiveStatus vsl_blob_store_erase(const VslBlobStore* h, VslBlobRef r, uint32_t* erased) {
    return guard([&] { require(h && erased); *erased = h->value.erase(ref(r)); });
}
VslLiveStatus vsl_blob_store_stage(const VslBlobStore* h, VslBlobWriter** out) { return stage(h,nullptr,out); }
VslLiveStatus vsl_blob_writer_checkpoint(VslBlobWriter* h, VslBlobRef* out) {
    return guard([&] {
        require(h && h->value && h->staged && out);
        *out = ref(h->staged->checkpoint());
    });
}
VslLiveStatus vsl_blob_store_resume(const VslBlobStore* h, VslBlobRef prefix, VslBlobWriter** out) {
    return stage(h,&prefix,out);
}
VslLiveStatus vsl_blob_store_discard(const VslBlobStore* h, uint64_t id, uint32_t* discarded) {
    return guard([&] { require(h && discarded); *discarded = h->value.discard(id); });
}

#ifdef VSL_BLOB_C_HAS_STORAGE
VslLiveStatus vsl_blob_storage_publisher_open(const VslStorageOptions* c, const VslLiveSchema* s, const VslStorageLimits* l,
    const VslBlobStore* h, size_t threshold, uint32_t verify, VslStoragePublisher** out) {
    return open_storage(c,s,l,h,threshold,verify,out);
}
VslLiveStatus vsl_blob_storage_replica_open(const VslStorageOptions* c, const VslLiveSchema* s, const VslStorageLimits* l,
    const VslBlobStore* h, size_t threshold, uint32_t verify, VslStorageReplica** out) {
    return open_storage(c,s,l,h,threshold,verify,out);
}
VslLiveStatus vsl_blob_reader_from_publisher(const VslStoragePublisher* h, uint64_t id, VslLiveString field, VslBlobReader** out) {
    return make(out,[&] { require(h); return h->value.view().text_reader(id,view(field)); });
}
#endif
}
