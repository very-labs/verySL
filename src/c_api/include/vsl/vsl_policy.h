#ifndef VSL_POLICY_H
#define VSL_POLICY_H

#include <vsl/vsl_edit.h>
#include <vsl/vsl_named.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_POLICY 24u
enum {
    VSL_FIELD_OPTIONAL = 1u, VSL_FIELD_DEFAULT = 2u,
    VSL_FIELD_RANGE = 4u, VSL_FIELD_LENGTH = 8u
};
enum { VSL_SCHEMA_OUT_OF_RANGE = 8u, VSL_SCHEMA_LENGTH = 9u };

typedef struct vsl_field_policy {
    uint32_t flags;
    vsl_scalar fallback;
} vsl_field_policy;

typedef struct vsl_policy_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *compile)(const vsl_context*, const vsl_document*, vsl_schema**);
    vsl_status (VSL_CALL *compile_named)(const vsl_context*, vsl_package*, const vsl_string* package_name,
                                         const vsl_string* type, vsl_schema**, vsl_named_diagnostic*);
    vsl_status (VSL_CALL *field)(const vsl_schema*, const vsl_string* type, const vsl_string* segments,
                                 size_t count, vsl_field_policy*);
    vsl_status (VSL_CALL *apply)(const vsl_context*, const vsl_schema*, const vsl_string* type,
                                 const vsl_document*, vsl_entry_id object, vsl_document**);
} vsl_policy_api;

#ifdef __cplusplus
}
#endif
#endif
