#ifndef VSL_WINDOW_CACHE_C_H
#define VSL_WINDOW_CACHE_C_H
#include <vsl/vsl_window_c.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct VslWindowCache VslWindowCache;
typedef struct VslWindowCacheOptions {
    uint32_t struct_size, version;
    VslLiveString path, host, user, subscription;
    uint64_t permission_version, bytes;
    uint32_t entries, neighbors;
} VslWindowCacheOptions;
/* Return 1 after filling the whole destination. Return 0 to cancel the transaction. */
typedef int32_t (*VslWindowTextSource)(void* context, uint64_t offset, char* dst, size_t count);
VslLiveStatus vsl_window_cache_options_init(VslWindowCacheOptions*, uint32_t size);
VslLiveStatus vsl_window_cache_open(const VslWindowCacheOptions*, VslWindowIdentity, VslWindowCache**);
void vsl_window_cache_destroy(VslWindowCache*);
VslLiveStatus vsl_window_cache_store(VslWindowCache*, int32_t slot, const VslWindowPage*, uint32_t focus, uint32_t* stored);
VslLiveStatus vsl_window_cache_load(VslWindowCache*, int32_t slot, uint32_t focus, VslWindowPage**);
VslLiveStatus vsl_window_cache_latest(VslWindowCache*, VslWindowPage**);
VslLiveStatus vsl_window_cache_store_text(VslWindowCache*, uint64_t id, uint64_t revision, VslLiveString, uint32_t* stored);
VslLiveStatus vsl_window_cache_store_stream(VslWindowCache*, uint64_t id, uint64_t revision, uint64_t size,
                                          VslWindowTextSource, void* context, uint32_t* stored);
VslLiveStatus vsl_window_cache_read_text(VslWindowCache*, uint64_t id, uint64_t revision, uint64_t offset, char* dst, size_t count);
VslLiveStatus vsl_window_cache_usage(const VslWindowCache*, uint64_t* bytes, uint64_t* entries);
VslLiveStatus vsl_window_cache_clear(VslWindowCache*);
#ifdef __cplusplus
}
#endif
#endif
