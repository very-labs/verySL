#ifndef VSL_DOCUMENT_H
#define VSL_DOCUMENT_H

#include <vsl/vsl_base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_DOCUMENT 2u

typedef struct vsl_context vsl_context;
typedef struct vsl_document vsl_document;
typedef void (VSL_CALL *vsl_release_bytes_fn)(void* user);

enum {
    VSL_DOC_INDEX = 1u,
    VSL_DOC_HASHES = 2u,
    VSL_DOC_VIEW = 4u
};

enum {
    VSL_BODY_NONE = 0,
    VSL_BODY_OBJECT = 1,
    VSL_BODY_LIST = 2,
    VSL_BODY_PAREN = 3
};

enum {
    VSL_VALUE_NONE = 0, VSL_VALUE_NULL = 1, VSL_VALUE_INT = 2, VSL_VALUE_FLOAT = 3,
    VSL_VALUE_STRING = 4, VSL_VALUE_NAN = 5, VSL_VALUE_INF = 6, VSL_VALUE_NEG_INF = 7,
    VSL_VALUE_REF = 8, VSL_VALUE_CONTAINER = 9, VSL_VALUE_MOUNT = 10,
    VSL_VALUE_ENTRY = 11, VSL_VALUE_EVAL = 12
};

typedef struct vsl_context_options {
    uint32_t struct_size;
    uint32_t arena_flags;
    size_t max_input_bytes;
    size_t max_index_bytes;
} vsl_context_options;

typedef struct vsl_document_info {
    uint32_t flags;
    uint32_t root_count;
    uint32_t metadata_count;
    uint32_t entry_count;
} vsl_document_info;

typedef struct vsl_entry_info {
    vsl_status status;
    vsl_entry_id id;
    uint32_t body_kind;
    uint32_t child_count;
    uint32_t mount_count;
    uint32_t value_kind;
    uint64_t hash;
    int64_t int_value;
    double float_value;
    vsl_string name;
    vsl_string type_name;
    vsl_string string_value;
} vsl_entry_info;

typedef struct vsl_document_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *context_create)(const vsl_context_options*, vsl_context**);
    void (VSL_CALL *context_release)(vsl_context*);
    vsl_status (VSL_CALL *parse)(const vsl_context*, const vsl_string*, vsl_document**, vsl_buffer** error);
    vsl_status (VSL_CALL *open_view)(const vsl_context*, vsl_buffer*, vsl_document**, vsl_buffer** error);
    /* Only success transfers a lease: keep bytes immutable until the final release calls drop(user). */
    vsl_status (VSL_CALL *open_external)(const vsl_context*, const vsl_bytes*, vsl_release_bytes_fn,
                                         void* user, vsl_document**, vsl_buffer** error);
    vsl_status (VSL_CALL *retain)(vsl_document*);
    void (VSL_CALL *release)(vsl_document*);
    vsl_status (VSL_CALL *info)(const vsl_document*, vsl_document_info*);
    vsl_status (VSL_CALL *find)(const vsl_document*, const vsl_string*, vsl_entry_id*);
    /* parent = 0 enumerates document roots. */
    vsl_status (VSL_CALL *child_at)(const vsl_document*, vsl_entry_id parent, uint32_t index, vsl_entry_id*);
    vsl_status (VSL_CALL *metadata_at)(const vsl_document*, uint32_t index, vsl_entry_id*);
    vsl_status (VSL_CALL *read)(const vsl_document*, vsl_entry_id, vsl_entry_info*);
    /* On success inspect each row's status. A short output is untouched. */
    vsl_status (VSL_CALL *read_many)(const vsl_document*, const vsl_entry_id*, size_t count,
                                     vsl_entry_info*, size_t capacity, size_t* required);
} vsl_document_api;

#ifdef __cplusplus
}
#endif
#endif
