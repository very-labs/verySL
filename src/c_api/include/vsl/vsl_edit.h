#ifndef VSL_EDIT_H
#define VSL_EDIT_H

#include <vsl/vsl_document.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_CODEC 3u
#define VSL_MODULE_METADATA 4u
#define VSL_MODULE_BUILDER 5u
#define VSL_MODULE_PATCH 6u

enum {
    VSL_ENCODE_HASHES = 1u, VSL_ENCODE_SPANS = 2u, VSL_ENCODE_SOURCE = 4u,
    VSL_ENCODE_HASH_INDEX = 8u, VSL_ENCODE_SORTED_INDEX = 16u
};

typedef struct vsl_codec_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *decode)(const vsl_context*, const vsl_bytes*, vsl_document**);
    vsl_status (VSL_CALL *materialize)(const vsl_context*, const vsl_document*, vsl_document**);
    vsl_status (VSL_CALL *encode)(const vsl_document*, uint32_t flags, vsl_buffer**);
    vsl_status (VSL_CALL *print)(const vsl_document*, vsl_buffer**);
    vsl_status (VSL_CALL *format_head)(const vsl_document*, vsl_entry_id, char*, size_t, size_t* required);
} vsl_codec_api;

typedef struct vsl_mount_info {
    vsl_string name;
    uint32_t is_ref;
} vsl_mount_info;

typedef struct vsl_metadata_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *mount_at)(const vsl_document*, vsl_entry_id, uint32_t, vsl_mount_info*);
    vsl_status (VSL_CALL *expand)(const vsl_context*, const vsl_document*, vsl_document**);
} vsl_metadata_api;

typedef struct vsl_builder vsl_builder;
typedef uint32_t vsl_edit_id;

typedef struct vsl_scalar {
    uint32_t kind;
    int64_t int_value;
    double float_value;
    vsl_string string_value;
} vsl_scalar;

typedef struct vsl_builder_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *begin)(const vsl_context*, const vsl_document* base, vsl_builder**);
    void (VSL_CALL *release)(vsl_builder*);
    vsl_status (VSL_CALL *child_at)(const vsl_builder*, vsl_edit_id, uint32_t, vsl_edit_id*);
    vsl_status (VSL_CALL *insert)(vsl_builder*, vsl_edit_id parent, uint32_t index,
                                  const vsl_document* source, vsl_entry_id entry, vsl_edit_id*);
    vsl_status (VSL_CALL *erase)(vsl_builder*, vsl_edit_id parent, uint32_t index);
    vsl_status (VSL_CALL *set_scalar)(vsl_builder*, vsl_edit_id, const vsl_scalar*);
    vsl_status (VSL_CALL *set_metadata)(vsl_builder*, const vsl_document* source);
    vsl_status (VSL_CALL *freeze)(const vsl_builder*, vsl_document**);
    vsl_status (VSL_CALL *append)(vsl_builder*, vsl_edit_id parent, const vsl_string* name,
                                  uint32_t body_kind, const vsl_scalar* scalar, vsl_edit_id*);
} vsl_builder_api;

enum { VSL_PATCH_VSLD = 1, VSL_PATCH_DLT3 = 2 };

typedef struct vsl_patch_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *diff)(const vsl_document* base, const vsl_document* target,
                                uint32_t format, vsl_buffer**);
    vsl_status (VSL_CALL *apply)(const vsl_context*, const vsl_document* base, uint32_t format,
                                 const vsl_bytes*, vsl_document**);
    vsl_status (VSL_CALL *invert)(const vsl_context*, const vsl_document* base, uint32_t format,
                                  const vsl_bytes*, vsl_buffer**);
} vsl_patch_api;

#ifdef __cplusplus
}
#endif
#endif
