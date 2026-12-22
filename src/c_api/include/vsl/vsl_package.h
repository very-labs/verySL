#ifndef VSL_PACKAGE_H
#define VSL_PACKAGE_H

#include <vsl/vsl_document.h>
#include <vsl/vsl_snapshot.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_PACKAGE 11u
typedef struct vsl_package vsl_package;

enum { VSL_PACKAGE_TEXT = 1, VSL_PACKAGE_VSLB = 2 };
enum { VSL_PACKAGE_ROOT = 1, VSL_PACKAGE_METADATA = 2 };
enum { VSL_PACKAGE_MEMBER = 1, VSL_PACKAGE_INDEX = 2 };

typedef struct vsl_package_input {
    vsl_string path;
    vsl_string package_name;
    uint32_t format;
} vsl_package_input;

typedef struct vsl_package_diagnostic {
    size_t input_index;
    size_t other_index;
} vsl_package_diagnostic;

typedef struct vsl_package_source {
    vsl_snapshot_entry entry;
    vsl_revision_identity identity;
    vsl_string package_name;
    uint32_t format;
} vsl_package_source;

typedef struct vsl_package_step {
    uint32_t kind;
    vsl_string name;
    uint32_t index;
} vsl_package_step;

typedef struct vsl_package_hit {
    size_t input_index;
    vsl_entry_id entry;
} vsl_package_hit;

typedef struct vsl_package_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *create)(const vsl_context*, vsl_snapshot*, const vsl_package_input*, size_t count,
                                  vsl_package**, vsl_package_diagnostic*);
    vsl_status (VSL_CALL *retain)(vsl_package*);
    void (VSL_CALL *release)(vsl_package*);
    vsl_status (VSL_CALL *count)(const vsl_package*, size_t*);
    /* Source slices borrow the package. Release the returned document separately. */
    vsl_status (VSL_CALL *at)(const vsl_package*, size_t input_index, vsl_package_source*, vsl_document**);
    vsl_status (VSL_CALL *find)(const vsl_package*, const vsl_string* package_name, uint32_t kind,
                                const vsl_string* name, const vsl_package_step*, size_t count, vsl_package_hit*);
    vsl_status (VSL_CALL *local_metadata)(const vsl_package*, size_t input_index, const vsl_string* digits,
                                          vsl_entry_id*);
    vsl_status (VSL_CALL *resolve)(const vsl_package*, size_t input_index, uint32_t kind,
                                   const vsl_string* name, const vsl_package_step*, size_t count, vsl_package_hit*);
} vsl_package_api;

#ifdef __cplusplus
}
#endif
#endif
