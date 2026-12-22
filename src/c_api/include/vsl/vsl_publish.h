#ifndef VSL_PUBLISH_H
#define VSL_PUBLISH_H

#include <vsl/vsl_transaction.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_PUBLISH 9u

typedef struct vsl_remote_options {
    uint32_t struct_size;
    vsl_string endpoint;
    vsl_string identity;
} vsl_remote_options;

typedef struct vsl_publisher {
    uint32_t struct_size;
    vsl_status (VSL_CALL *open)(void*, const vsl_repo_options*, const vsl_remote_options*, vsl_provider_object*);
    vsl_status (VSL_CALL *remote_head)(void* repo, vsl_buffer** key);
    vsl_status (VSL_CALL *push)(void* repo, const vsl_bytes* expected);
} vsl_publisher;

typedef struct vsl_publish_result {
    uint32_t state;
    uint32_t attempted;
    vsl_status push_status;
    vsl_status probe_status;
    /* Owned by the caller even on error. Release with Base.buffer_release. */
    vsl_buffer* remote_tip;
} vsl_publish_result;

typedef struct vsl_publish_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *register_publisher)(vsl_registry*, const vsl_provider*, const vsl_writer*, const vsl_publisher*);
    vsl_status (VSL_CALL *open)(vsl_registry*, const vsl_string*, const vsl_repo_options*, const vsl_remote_options*, vsl_repository**);
    vsl_status (VSL_CALL *remote_head)(vsl_repository*, vsl_buffer** key);
    vsl_status (VSL_CALL *publish)(vsl_revision*, vsl_publish_result*);
} vsl_publish_api;

#ifdef __cplusplus
}
#endif
#endif
