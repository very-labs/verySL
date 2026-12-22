#ifndef VSL_TEMPORAL_H
#define VSL_TEMPORAL_H

#include <vsl/vsl_package.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_TEMPORAL 17u
typedef struct vsl_history vsl_history;
typedef struct vsl_impact vsl_impact;
enum { VSL_HISTORY_PARENTS = 1u, VSL_HISTORY_CHILDREN = 2u };
enum { VSL_HISTORY_DEPENDENCIES = 3u, VSL_HISTORY_DEPENDENTS = 4u };
enum {
    VSL_CHANGE_ADDED = 1u, VSL_CHANGE_REMOVED = 2u, VSL_CHANGE_MODIFIED = 4u,
    VSL_CHANGE_MOVED = 8u, VSL_CHANGE_REBOUND = 16u, VSL_CHANGE_DEPENDENT = 32u
};
typedef struct vsl_history_entity {
    vsl_string document;
    vsl_string address;
    uint64_t hash;
} vsl_history_entity;
typedef struct vsl_history_stats {
    size_t documents;
    size_t reused;
    size_t unresolved;
} vsl_history_stats;
typedef struct vsl_impact_entry {
    vsl_string document;
    uint32_t flags;
} vsl_impact_entry;

typedef struct vsl_temporal_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *create)(vsl_history**);
    void (VSL_CALL *release)(vsl_history*);
    vsl_status (VSL_CALL *ingest)(vsl_history*, const vsl_bytes* key, const vsl_bytes* parents,
                                 size_t parent_count, vsl_package*, vsl_history_stats*);
    vsl_status (VSL_CALL *relative)(const vsl_history*, const vsl_bytes*, uint32_t direction,
                                   size_t index, vsl_bytes*);
    vsl_status (VSL_CALL *lookup)(const vsl_history*, const vsl_bytes*, const vsl_string* uid, vsl_history_entity*);
    vsl_status (VSL_CALL *change)(const vsl_history*, const vsl_bytes* before, const vsl_bytes* after,
                                 const vsl_string* uid, uint32_t* flags);
    vsl_status (VSL_CALL *compare)(const vsl_history*, const vsl_bytes* before, const vsl_bytes* after, vsl_impact**);
    void (VSL_CALL *impact_release)(vsl_impact*);
    vsl_status (VSL_CALL *count)(const vsl_impact*, size_t*);
    vsl_status (VSL_CALL *at)(const vsl_impact*, size_t, vsl_impact_entry*);
    vsl_status (VSL_CALL *neighbor)(const vsl_history*, const vsl_bytes*, const vsl_string* document,
                                   uint32_t direction, size_t index, vsl_string*);
    vsl_status (VSL_CALL *stats)(const vsl_history*, const vsl_bytes*, vsl_history_stats*);
} vsl_temporal_api;

#ifdef __cplusplus
}
#endif
#endif
