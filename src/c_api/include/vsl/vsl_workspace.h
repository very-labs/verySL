#ifndef VSL_WORKSPACE_H
#define VSL_WORKSPACE_H

#include <vsl/vsl_snapshot.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_WORKSPACE 12u
typedef struct vsl_workspace vsl_workspace;
typedef struct vsl_workspace_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *create)(vsl_snapshot* base, vsl_workspace**);
    void (VSL_CALL *release)(vsl_workspace*);
    vsl_status (VSL_CALL *put)(vsl_workspace*, const vsl_string* path, const vsl_bytes* data);
    vsl_status (VSL_CALL *remove)(vsl_workspace*, const vsl_string* path);
    vsl_status (VSL_CALL *reset)(vsl_workspace*, const vsl_string* path);
    vsl_status (VSL_CALL *status)(const vsl_workspace*, const vsl_string* path, uint32_t* change);
    vsl_status (VSL_CALL *freeze)(const vsl_workspace*, vsl_snapshot** snapshot, vsl_buffer** overlay_pack);
} vsl_workspace_api;

#ifdef __cplusplus
}
#endif
#endif
