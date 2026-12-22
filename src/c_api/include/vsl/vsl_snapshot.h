#ifndef VSL_SNAPSHOT_H
#define VSL_SNAPSHOT_H

#include <vsl/vsl_repository.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_SNAPSHOT 10u
typedef struct vsl_snapshot vsl_snapshot;
enum { VSL_MOUNT_EXPLICIT = 1u };
enum { VSL_PATH_ABSENT = 0u, VSL_PATH_FILE = 1u, VSL_PATH_DELETED = 2u };

typedef struct vsl_snapshot_mount {
    uint32_t struct_size;
    uint32_t flags;
    vsl_revision* revision;
    vsl_string prefix;
    int32_t priority;
    const vsl_string* files;
    size_t file_count;
    const vsl_string* deletions;
    size_t deletion_count;
} vsl_snapshot_mount;

typedef struct vsl_snapshot_entry {
    uint32_t state;
    size_t mount_index;
    vsl_string path;
    vsl_string source;
} vsl_snapshot_entry;

typedef struct vsl_snapshot_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *create)(const vsl_snapshot_mount*, size_t count, vsl_snapshot**);
    vsl_status (VSL_CALL *retain)(vsl_snapshot*);
    void (VSL_CALL *release)(vsl_snapshot*);
    vsl_status (VSL_CALL *identity)(const vsl_snapshot*, size_t mount_index, vsl_revision_identity*);
    vsl_status (VSL_CALL *count)(const vsl_snapshot*, size_t*);
    vsl_status (VSL_CALL *at)(const vsl_snapshot*, size_t index, vsl_snapshot_entry*);
    vsl_status (VSL_CALL *lookup)(const vsl_snapshot*, const vsl_string*, vsl_snapshot_entry*);
    vsl_status (VSL_CALL *read)(const vsl_snapshot*, const vsl_string*, vsl_blob**);
    vsl_status (VSL_CALL *manifest)(const vsl_snapshot*, vsl_buffer**);
    vsl_status (VSL_CALL *replay)(const vsl_bytes*, vsl_repository* const*, size_t count, vsl_snapshot**);
} vsl_snapshot_api;

#ifdef __cplusplus
}
#endif
#endif
