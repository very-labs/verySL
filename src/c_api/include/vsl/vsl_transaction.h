#ifndef VSL_TRANSACTION_H
#define VSL_TRANSACTION_H

#include <vsl/vsl_repository.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_MODULE_TRANSACTION 8u
typedef struct vsl_transaction vsl_transaction;
enum { VSL_NOT_COMMITTED = 0, VSL_COMMITTED_LOCAL = 1, VSL_PUBLISHED = 2, VSL_COMMIT_UNKNOWN = 3 };

typedef struct vsl_commit_result {
    uint32_t state;
    vsl_bytes revision;
    vsl_bytes actual_tip;
} vsl_commit_result;

typedef struct vsl_writer {
    uint32_t struct_size;
    vsl_status (VSL_CALL *begin)(void* repo, const vsl_bytes* branch, const vsl_bytes* expected, void** tx);
    vsl_status (VSL_CALL *put)(void* tx, const vsl_string* path, const vsl_bytes* data);
    vsl_status (VSL_CALL *remove)(void* tx, const vsl_string* path);
    vsl_status (VSL_CALL *move)(void* tx, const vsl_string* from, const vsl_string* to);
    vsl_status (VSL_CALL *commit)(void* tx, vsl_commit_result* result);
    void (VSL_CALL *drop)(void* tx);
} vsl_writer;

typedef struct vsl_transaction_api {
    vsl_api_header header;
    vsl_status (VSL_CALL *register_writer)(vsl_registry*, const vsl_provider*, const vsl_writer*);
    vsl_status (VSL_CALL *begin)(vsl_repository*, const vsl_bytes* branch, const vsl_bytes* expected, vsl_transaction**);
    vsl_status (VSL_CALL *put)(vsl_transaction*, const vsl_string* path, const vsl_bytes* data);
    vsl_status (VSL_CALL *remove)(vsl_transaction*, const vsl_string* path);
    vsl_status (VSL_CALL *move)(vsl_transaction*, const vsl_string* from, const vsl_string* to);
    /* Result slices remain borrowed until release, including the conflict tip. */
    vsl_status (VSL_CALL *commit)(vsl_transaction*, vsl_commit_result*);
    void (VSL_CALL *release)(vsl_transaction*);
} vsl_transaction_api;

#ifdef __cplusplus
}
#endif
#endif
