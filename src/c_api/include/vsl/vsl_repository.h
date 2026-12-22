#ifndef VSL_REPOSITORY_H
#define VSL_REPOSITORY_H

#include <vsl/vsl_base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_REPOSITORY 7u
#define VSL_PROVIDER_ABI 1u

typedef struct vsl_registry vsl_registry;
typedef struct vsl_repository vsl_repository;
typedef struct vsl_revision vsl_revision;
typedef struct vsl_blob vsl_blob;
typedef struct vsl_file_cursor vsl_file_cursor;

enum {
    VSL_CAP_READ = 1u, VSL_CAP_LIST = 2u, VSL_CAP_HEAD = 4u,
    VSL_CAP_REF = 8u, VSL_CAP_WRITE = 16u, VSL_CAP_ATOMIC = 32u,
    VSL_CAP_CONDITIONAL = 64u, VSL_CAP_MOVE = 128u, VSL_CAP_PUBLISH = 256u
};
enum { VSL_REV_KEY = 1, VSL_REV_HEAD = 2, VSL_REV_REF = 3 };

typedef struct vsl_repo_options {
    uint32_t struct_size;
    uint64_t required;
    vsl_string location;
    vsl_buffer* pack;
} vsl_repo_options;

typedef struct vsl_revision_spec {
    uint32_t kind;
    vsl_bytes value;
} vsl_revision_spec;

typedef struct vsl_revision_identity {
    vsl_string provider;
    vsl_bytes repository;
    vsl_bytes key;
} vsl_revision_identity;

typedef struct vsl_provider_object {
    void* handle;
    /* Borrowed until close or drop_revision, not just until the next callback. */
    vsl_bytes identity;
} vsl_provider_object;

typedef struct vsl_blob_lease {
    vsl_bytes bytes;
    void* user;
    void (VSL_CALL *release)(void* user);
} vsl_blob_lease;

/* Only successful callbacks transfer handles or leases. Callbacks must not throw. */
typedef struct vsl_provider {
    uint32_t struct_size;
    uint32_t abi;
    vsl_string name;
    uint64_t capabilities;
    void* user;
    void (VSL_CALL *retain)(void* user);
    void (VSL_CALL *release)(void* user);
    vsl_status (VSL_CALL *open)(void* user, const vsl_repo_options*, vsl_provider_object* repo);
    void (VSL_CALL *close)(void* repo);
    vsl_status (VSL_CALL *resolve)(void* repo, const vsl_revision_spec*, vsl_provider_object* revision);
    void (VSL_CALL *drop_revision)(void* revision);
    vsl_status (VSL_CALL *read)(void* revision, const vsl_string* path, vsl_blob_lease*);
    vsl_status (VSL_CALL *list)(void* revision, void** cursor);
    /* Path is borrowed until next or drop_cursor. EOF = OK with available set to zero. */
    vsl_status (VSL_CALL *next)(void* cursor, vsl_string* path, uint32_t* available);
    void (VSL_CALL *drop_cursor)(void* cursor);
} vsl_provider;

typedef struct vsl_repository_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *registry_create)(vsl_registry**);
    void (VSL_CALL *registry_release)(vsl_registry*);
    vsl_status (VSL_CALL *register_provider)(vsl_registry*, const vsl_provider*);
    vsl_status (VSL_CALL *unregister_provider)(vsl_registry*, const vsl_string* name);
    vsl_status (VSL_CALL *open)(vsl_registry*, const vsl_string* name, const vsl_repo_options*, vsl_repository**);
    void (VSL_CALL *close)(vsl_repository*);
    vsl_status (VSL_CALL *capabilities)(const vsl_repository*, uint64_t*);
    vsl_status (VSL_CALL *resolve)(vsl_repository*, const vsl_revision_spec*, vsl_revision**);
    vsl_status (VSL_CALL *revision_retain)(vsl_revision*);
    void (VSL_CALL *revision_release)(vsl_revision*);
    vsl_status (VSL_CALL *identity)(const vsl_revision*, vsl_revision_identity*);
    vsl_status (VSL_CALL *read)(vsl_revision*, const vsl_string*, vsl_blob**);
    vsl_status (VSL_CALL *blob_retain)(vsl_blob*);
    void (VSL_CALL *blob_release)(vsl_blob*);
    vsl_status (VSL_CALL *blob_view)(const vsl_blob*, vsl_bytes*);
    vsl_status (VSL_CALL *list)(vsl_revision*, vsl_file_cursor**);
    vsl_status (VSL_CALL *next)(vsl_file_cursor*, vsl_string*, uint32_t* available);
    void (VSL_CALL *cursor_release)(vsl_file_cursor*);
} vsl_repository_api;

#ifdef __cplusplus
}
#endif
#endif
