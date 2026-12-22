#ifndef VSL_BASE_H
#define VSL_BASE_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  define VSL_CALL __cdecl
#else
#  define VSL_CALL
#endif
#if defined(VSL_C_SHARED) && defined(_WIN32)
#  if defined(VSL_C_EXPORTS)
#    define VSL_ABI_EXPORT __declspec(dllexport)
#  else
#    define VSL_ABI_EXPORT __declspec(dllimport)
#  endif
#elif defined(VSL_C_SHARED) && (defined(__GNUC__) || defined(__clang__))
#  define VSL_ABI_EXPORT __attribute__((visibility("default")))
#else
#  define VSL_ABI_EXPORT
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_API_MAJOR 2u
#define VSL_API_MINOR 0u
#define VSL_MODULE_BASE 1u

typedef int32_t vsl_status;
enum {
    VSL_STATUS_OK = 0,
    VSL_STATUS_ARGUMENT = 1,
    VSL_STATUS_ABI_MISMATCH = 2,
    VSL_STATUS_UNSUPPORTED = 3,
    VSL_STATUS_BUFFER_TOO_SMALL = 4,
    VSL_STATUS_NO_MEMORY = 5,
    VSL_STATUS_NOT_FOUND = 6,
    VSL_STATUS_TYPE = 7,
    VSL_STATUS_RANGE = 8,
    VSL_STATUS_INVALID_DATA = 9,
    VSL_STATUS_PERMISSION = 10,
    VSL_STATUS_OFFLINE = 11,
    VSL_STATUS_CONFLICT = 12,
    VSL_STATUS_CANCELLED = 13,
    VSL_STATUS_OUTCOME_UNKNOWN = 14,
    VSL_STATUS_INTERNAL = 15
};

typedef struct vsl_string { const char* data; size_t size; } vsl_string;
typedef struct vsl_bytes { const uint8_t* data; size_t size; } vsl_bytes;
typedef struct vsl_buffer vsl_buffer;
typedef uint32_t vsl_entry_id;
typedef uint32_t vsl_container_id;

typedef struct vsl_api_header {
    uint32_t struct_size;
    uint32_t major;
    uint32_t minor;
    uint32_t module;
} vsl_api_header;

typedef struct vsl_base_api {
    vsl_api_header header;
    const char* (VSL_CALL *status_name)(vsl_status status);
    vsl_status (VSL_CALL *buffer_copy)(const vsl_bytes* source, vsl_buffer** out);
    vsl_status (VSL_CALL *buffer_retain)(vsl_buffer* buffer);
    void (VSL_CALL *buffer_release)(vsl_buffer* buffer);
    vsl_status (VSL_CALL *buffer_view)(const vsl_buffer* buffer, vsl_bytes* out);
} vsl_base_api;

VSL_ABI_EXPORT vsl_status VSL_CALL vsl_get_api(uint32_t major, uint32_t module,
                                               size_t table_size, void* out_table);

#ifdef __cplusplus
}
#endif
#endif
