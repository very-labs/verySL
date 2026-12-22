#include "window_bridge.hpp"
#include "cache_bridge.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace w = vsl::window;
using namespace vsl::window_c;
using namespace vsl::live_c;
namespace {
w::Page page(std::optional<w::Page> p) {
    if (!p) throw Failure{VSL_LIVE_NOT_FOUND,"missing cached page"};
    return std::move(*p);
}
}
extern "C" {
VslLiveStatus vsl_window_cache_options_init(VslWindowCacheOptions* c, uint32_t size) {
    return guard([&] {
        require(c && size >= sizeof(*c));
        const w::CacheBudget budget{};
        *c = {};
        c->struct_size = size;
        c->version = VSL_WINDOW_ABI_VERSION;
        c->bytes = budget.bytes;
        c->entries = budget.entries;
        c->neighbors = budget.neighbors;
    });
}
VslLiveStatus vsl_window_cache_open(const VslWindowCacheOptions* c, VslWindowIdentity id, VslWindowCache** out) {
    return output(out,[&] {
        require(c && c->struct_size >= sizeof(*c));
        if (c->version != VSL_WINDOW_ABI_VERSION)
            throw Failure{VSL_LIVE_UNSUPPORTED_VERSION,"unsupported cache options version"};
        auto path = view(c->path);
        require(!path.empty() && path.find('\0') == path.npos && id.collection && id.epoch);
        std::u8string utf8(path.size(),u8'\0');
        std::memcpy(utf8.data(),path.data(),path.size());
        return w::Cache(std::filesystem::path(utf8),{str(c->host),str(c->user),str(c->subscription),c->permission_version},
                        identity(id),{c->bytes,c->entries,c->neighbors});
    });
}
void vsl_window_cache_destroy(VslWindowCache* h) { delete h; }
VslLiveStatus vsl_window_cache_store(VslWindowCache* h, int32_t slot, const VslWindowPage* p, uint32_t focus, uint32_t* out) {
    return guard([&] { require(h && p && focus <= 1 && out); *out = h->value.store(slot,p->value,focus != 0); });
}
VslLiveStatus vsl_window_cache_load(VslWindowCache* h, int32_t slot, uint32_t focus, VslWindowPage** out) {
    return output(out,[&] { require(h && focus <= 1); return page(h->value.load(slot,focus != 0)); });
}
VslLiveStatus vsl_window_cache_latest(VslWindowCache* h, VslWindowPage** out) {
    return output(out,[&] { require(h); return page(h->value.latest()); });
}
VslLiveStatus vsl_window_cache_store_text(VslWindowCache* h, uint64_t id, uint64_t rev, VslLiveString text, uint32_t* out) {
    return guard([&] { require(h && out); *out = h->value.store_text(id,rev,view(text)); });
}
VslLiveStatus vsl_window_cache_store_stream(VslWindowCache* h, uint64_t id, uint64_t rev, uint64_t size,
                                          VslWindowTextSource source, void* ctx, uint32_t* out) {
    return guard([&] {
        require(h && source && out);
        *out = h->value.store_text(id,rev,size,[&](uint64_t off, std::span<char> dst) {
            return source(ctx,off,dst.data(),dst.size()) == 1;
        });
    });
}
VslLiveStatus vsl_window_cache_read_text(VslWindowCache* h, uint64_t id, uint64_t rev, uint64_t off, char* dst, size_t n) {
    return guard([&] {
        require(h && (dst || !n));
        auto text = h->value.read_text(id,rev,off,n);
        if (!text) throw Failure{VSL_LIVE_NOT_FOUND,"missing cached text range"};
        if (n) std::memcpy(dst,text->data(),n);
    });
}
VslLiveStatus vsl_window_cache_usage(const VslWindowCache* h, uint64_t* bytes_used, uint64_t* entries) {
    return guard([&] {
        require(h && bytes_used && entries);
        auto usage = h->value.usage();
        *bytes_used = usage.bytes;
        *entries = usage.entries;
    });
}
VslLiveStatus vsl_window_cache_clear(VslWindowCache* h) { return guard([&] { require(h); h->value.clear(); }); }
}
