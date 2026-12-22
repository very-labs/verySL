#ifndef VSL_COMPOSE_H
#define VSL_COMPOSE_H

#include <vsl/vsl_schema.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_COMPOSE 16u
enum { VSL_COMPOSE_KEEP_INACTIVE = 1u };

typedef struct vsl_variant_selection {
    vsl_string set;
    vsl_string value;
} vsl_variant_selection;

typedef struct vsl_compose_rule {
    vsl_string root;
    const vsl_schema* schema;
    vsl_string type;
    uint32_t flags;
} vsl_compose_rule;

typedef struct vsl_compose_options {
    uint32_t struct_size;
    uint32_t flags;
    const vsl_variant_selection* variants;
    size_t variant_count;
    const vsl_compose_rule* rules;
    size_t rule_count;
} vsl_compose_options;

typedef struct vsl_compose_diagnostic {
    size_t layer_index;
    size_t rule_index;
    vsl_schema_report* report;
} vsl_compose_diagnostic;

typedef struct vsl_compose_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *run)(const vsl_context*, const vsl_document* const* layers, size_t count,
                              const vsl_compose_options*, vsl_document**, vsl_compose_diagnostic*);
    vsl_status (VSL_CALL *sparse)(const vsl_context*, const vsl_document* base,
                                 const vsl_document* edited, vsl_document**);
} vsl_compose_api;

#ifdef __cplusplus
}
#endif
#endif
