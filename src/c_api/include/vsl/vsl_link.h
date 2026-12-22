#ifndef VSL_LINK_H
#define VSL_LINK_H

#include <vsl/vsl_package.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_LINK 13u
typedef struct vsl_links vsl_links;
enum {
    VSL_LINK_VALUE = 1u, VSL_LINK_EVAL = 2u, VSL_LINK_TARGET = 4u,
    VSL_LINK_TYPE = 8u, VSL_LINK_USING = 16u,
    VSL_LINK_DEFAULT = VSL_LINK_VALUE | VSL_LINK_EVAL | VSL_LINK_TARGET | VSL_LINK_USING
};

typedef struct vsl_binding {
    vsl_package_hit source;
    vsl_package_hit target;
    vsl_string reference;
    uint32_t role;
    vsl_status status;
    uint32_t offset;
    uint32_t length;
} vsl_binding;

typedef struct vsl_link_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *scan)(vsl_package*, uint32_t roles, vsl_links**);
    void (VSL_CALL *release)(vsl_links*);
    vsl_status (VSL_CALL *count)(const vsl_links*, size_t* total, size_t* errors);
    vsl_status (VSL_CALL *at)(const vsl_links*, size_t index, vsl_binding*);
    vsl_status (VSL_CALL *document)(const vsl_links*, size_t input_index, vsl_package_source*, vsl_document**);
} vsl_link_api;

#ifdef __cplusplus
}
#endif
#endif
