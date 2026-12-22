#ifndef VSL_ARTIFACT_H
#define VSL_ARTIFACT_H

#include <vsl/vsl_document.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_ARTIFACT 18u
#define VSL_MODULE_ARTIFACT_BUILD 19u
typedef struct vsl_artifact vsl_artifact;
struct vsl_package;
typedef struct vsl_artifact_entry {
    vsl_string path;
    vsl_string package_name;
} vsl_artifact_entry;
typedef struct vsl_artifact_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *open)(const vsl_context*, vsl_buffer*, vsl_artifact**);
    void (VSL_CALL *release)(vsl_artifact*);
    vsl_status (VSL_CALL *count)(const vsl_artifact*, size_t*);
    vsl_status (VSL_CALL *at)(const vsl_artifact*, size_t, vsl_artifact_entry*, vsl_document**);
    vsl_status (VSL_CALL *find)(const vsl_artifact*, const vsl_string*, vsl_document**);
    vsl_status (VSL_CALL *compatible)(const vsl_artifact* baseline, const vsl_artifact* candidate);
} vsl_artifact_api;

typedef struct vsl_artifact_build_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *build)(const vsl_context*, struct vsl_package*, vsl_buffer**);
} vsl_artifact_build_api;

#ifdef __cplusplus
}
#endif
#endif
