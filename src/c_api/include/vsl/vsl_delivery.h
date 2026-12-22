#ifndef VSL_DELIVERY_H
#define VSL_DELIVERY_H

#include <vsl/vsl_artifact.h>
#include <vsl/vsl_policy.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_DELIVERY 25u
#define VSL_MODULE_DELIVERY_BUILD 26u

typedef struct vsl_delivery_info {
    vsl_string package_name;
    vsl_string type;
    size_t declaration_count;
    uint64_t layout_hash;
    uint64_t defaults_hash;
} vsl_delivery_info;

typedef struct vsl_delivery_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *info)(const vsl_artifact*, vsl_delivery_info*);
    vsl_status (VSL_CALL *schema)(const vsl_artifact*, vsl_schema**);
} vsl_delivery_api;

typedef struct vsl_delivery_build_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *build)(const vsl_context*, vsl_package* data, vsl_package* types,
                                 const vsl_string* package_name, const vsl_string* type,
                                 vsl_buffer**, vsl_named_diagnostic*);
} vsl_delivery_build_api;

#ifdef __cplusplus
}
#endif
#endif
