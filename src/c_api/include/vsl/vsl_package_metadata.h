#ifndef VSL_PACKAGE_METADATA_H
#define VSL_PACKAGE_METADATA_H

#include <vsl/vsl_package.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_PACKAGE_METADATA 14u

typedef struct vsl_package_metadata_diagnostic {
    size_t input_index;
    vsl_entry_id entry;
    uint32_t mount_index;
    size_t target_index;
    vsl_entry_id declaration;
} vsl_package_metadata_diagnostic;

typedef struct vsl_package_metadata_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *validate)(const vsl_package*, vsl_package_metadata_diagnostic*);
    vsl_status (VSL_CALL *expand)(const vsl_context*, const vsl_package*, size_t input_index,
                                 vsl_document**, vsl_package_metadata_diagnostic*);
} vsl_package_metadata_api;

#ifdef __cplusplus
}
#endif
#endif
