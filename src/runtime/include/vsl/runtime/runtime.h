#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Open a verified graph or command stream. A non-null member selects an
 * asset in a pack. Paths are UTF-8. No returned view outlives its handle. */
typedef struct VslRuntime VslRuntime;
VslRuntime* vsl_runtime_open(const char* path, const char* member);
void vsl_runtime_close(VslRuntime* handle);
uint32_t vsl_runtime_entry_count(const VslRuntime* handle);
uint32_t vsl_runtime_find(const VslRuntime* handle, const char* address, size_t length);
uint32_t vsl_runtime_command_count(const VslRuntime* handle);
const uint8_t* vsl_runtime_bytes(const VslRuntime* handle, size_t* size);
#ifdef __cplusplus
}
#endif
