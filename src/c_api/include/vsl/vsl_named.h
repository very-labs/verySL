#ifndef VSL_NAMED_H
#define VSL_NAMED_H

#include <vsl/vsl_package.h>
#include <vsl/vsl_schema.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_NAMED 23u

typedef struct vsl_named_diagnostic {
    vsl_package_hit source;
    vsl_package_hit target;
    uint32_t offset;
    uint32_t length;
} vsl_named_diagnostic;

typedef struct vsl_named_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *compile)(const vsl_context*, vsl_package*, const vsl_string* package_name,
                                   const vsl_string* type, vsl_schema**, vsl_named_diagnostic*);
} vsl_named_api;

#ifdef __cplusplus
}
#endif
#endif
