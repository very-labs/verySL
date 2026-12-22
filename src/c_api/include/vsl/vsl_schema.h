#ifndef VSL_SCHEMA_H
#define VSL_SCHEMA_H

#include <vsl/vsl_document.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_SCHEMA 15u
#define VSL_MODULE_SHAPE 22u
typedef struct vsl_schema vsl_schema;
typedef struct vsl_schema_report vsl_schema_report;

enum { VSL_SCHEMA_PARTIAL = 1u, VSL_SCHEMA_ALLOW_EXTRA = 2u };
enum {
    VSL_SCHEMA_EXPECT_OBJECT = 1u, VSL_SCHEMA_UNKNOWN_FIELD = 2u,
    VSL_SCHEMA_WRONG_KIND = 3u, VSL_SCHEMA_MISSING_FIELD = 4u,
    VSL_SCHEMA_DUPLICATE_FIELD = 5u, VSL_SCHEMA_INVALID_NAME = 6u,
    VSL_SCHEMA_EXPECT_LIST = 7u
};

typedef struct vsl_schema_field {
    uint64_t id;
    uint32_t index;
    uint32_t value_kind;
} vsl_schema_field;

typedef struct vsl_schema_issue {
    uint32_t code;
    vsl_entry_id entry;
    vsl_string field;
    uint32_t expected_kind;
    uint32_t actual_kind;
} vsl_schema_issue;

typedef struct vsl_schema_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *compile)(const vsl_context*, const vsl_document*, vsl_schema**);
    void (VSL_CALL *release)(vsl_schema*);
    vsl_status (VSL_CALL *hashes)(const vsl_schema*, uint64_t* layout, uint64_t* defaults);
    vsl_status (VSL_CALL *field)(const vsl_schema*, const vsl_string* type, const vsl_string* name, vsl_schema_field*);
    vsl_status (VSL_CALL *check)(const vsl_schema*, const vsl_string* type, const vsl_document*,
                                vsl_entry_id object, uint32_t flags, vsl_schema_report**);
    void (VSL_CALL *report_release)(vsl_schema_report*);
    vsl_status (VSL_CALL *count)(const vsl_schema_report*, size_t*);
    vsl_status (VSL_CALL *at)(const vsl_schema_report*, size_t, vsl_schema_issue*);
} vsl_schema_api;

typedef struct vsl_shape_info {
    uint32_t value_kind;
    uint32_t body_kind;
    size_t field_count;
} vsl_shape_info;

typedef struct vsl_shape_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *compile)(const vsl_context*, const vsl_document*, vsl_schema**);
    vsl_status (VSL_CALL *describe)(const vsl_schema*, const vsl_string* type, const vsl_string* segments,
                                   size_t count, vsl_shape_info*);
} vsl_shape_api;

#ifdef __cplusplus
}
#endif
#endif
