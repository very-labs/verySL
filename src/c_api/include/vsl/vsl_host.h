#ifndef VSL_HOST_H
#define VSL_HOST_H

#include <vsl/vsl_document.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_HOST 20u
#define VSL_MODULE_LIVE 21u
enum { VSL_HOST_OBJECT = 0x100u, VSL_HOST_LIST = 0x101u };
typedef struct vsl_bound vsl_bound;
typedef struct vsl_channel vsl_channel;
typedef struct vsl_subscription vsl_subscription;
typedef struct vsl_host_field {
    uint64_t slot;
    vsl_string address;
    uint32_t kind;
} vsl_host_field;

typedef struct vsl_host_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *bind)(vsl_document*, const vsl_host_field*, size_t count, vsl_bound**, size_t* failed);
    void (VSL_CALL *release)(vsl_bound*);
    vsl_status (VSL_CALL *read)(const vsl_bound*, uint64_t slot, vsl_entry_info*);
    vsl_status (VSL_CALL *document)(const vsl_bound*, vsl_document**);
    vsl_status (VSL_CALL *changes)(const vsl_bound*, size_t* count);
    vsl_status (VSL_CALL *changed_at)(const vsl_bound*, size_t index, uint64_t* slot);
} vsl_host_api;

typedef struct vsl_live_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *create)(const vsl_bound*, vsl_channel**);
    void (VSL_CALL *release)(vsl_channel*);
    vsl_status (VSL_CALL *update)(vsl_channel*, uint64_t expected, vsl_document*, uint64_t* generation, size_t* failed);
    vsl_status (VSL_CALL *subscribe)(const vsl_channel*, vsl_subscription**);
    void (VSL_CALL *unsubscribe)(vsl_subscription*);
    vsl_status (VSL_CALL *poll)(vsl_subscription*, uint64_t* generation, vsl_bound**);
} vsl_live_api;

#ifdef __cplusplus
}
#endif
#endif
