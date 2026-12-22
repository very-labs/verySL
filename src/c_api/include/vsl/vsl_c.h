#ifndef VSL_C_H
#define VSL_C_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_C_ABI_VERSION 1u

/*
 * Linkage:
 *   - `verySL::vsl_c`        : static library (default, zero runtime DLL dependency).
 *   - `verySL::vsl_c_shared` : shared library (defines `VSL_C_SHARED` automatically via CMake).
 */
#if defined(VSL_C_SHARED)
#  if defined(_WIN32)
#    if defined(VSL_C_EXPORTS)
#      define VSL_C_API __declspec(dllexport)
#    else
#      define VSL_C_API __declspec(dllimport)
#    endif
#  elif defined(__GNUC__) || defined(__clang__)
#    define VSL_C_API __attribute__((visibility("default")))
#  else
#    define VSL_C_API
#  endif
#else
#  define VSL_C_API
#endif

/* Opaque handles */
typedef struct VslModel VslModel;
typedef struct VslView VslView;
typedef struct VslPatch VslPatch;
typedef struct VslLiveSession VslLiveSession;
typedef struct VslHost VslHost;
typedef struct VslCompileResult VslCompileResult;

/* Borrowed UTF-8 string view (valid until the owning handle is mutated/destroyed) */
typedef struct VslStrView {
    const char* data;
    size_t len;
} VslStrView;

/* Owned heap buffer returned by C API; release via vsl_free_buf() */
typedef struct VslOwnedBuf {
    uint8_t* data;
    size_t len;
} VslOwnedBuf;

/* C callback for modular native backend fallback (e.g. scripting engine or host C/C++ logic) */
typedef int (*VslBackendFallbackFn)(void* user_data,
                                    VslStrView node_path,
                                    VslStrView node_type,
                                    VslStrView node_name,
                                    char* out_target_op,
                                    size_t out_target_op_cap);

/* ABI / Version & Memory */
VSL_C_API uint32_t vsl_c_abi_version(void);
VSL_C_API void vsl_free_buf(VslOwnedBuf buf);

/* ---------------------------------------------------------------------------
 * L0 / L1: Model, Text Codec, VSLB Wire Codec, XXH3-64 Merkle Hash, Diff/Patch
 * --------------------------------------------------------------------------- */
VSL_C_API VslModel* vsl_model_parse_text(const char* utf8, size_t len, VslOwnedBuf* err_out);
VSL_C_API void vsl_model_destroy(VslModel* model);

VSL_C_API VslOwnedBuf vsl_model_print_text(const VslModel* model);
VSL_C_API uint64_t vsl_model_hash(const VslModel* model);

/* flags: bit0=include_hashes, bit1=include_spans, bit2=include_source, bit3=include_index_hash */
VSL_C_API VslOwnedBuf vsl_model_encode_vslb(const VslModel* model, uint32_t flags);
VSL_C_API VslModel* vsl_model_decode_vslb(const uint8_t* data, size_t len, VslOwnedBuf* err_out);

VSL_C_API VslPatch* vsl_model_diff(const VslModel* before, const VslModel* after);
VSL_C_API void vsl_patch_destroy(VslPatch* patch);
VSL_C_API size_t vsl_patch_op_count(const VslPatch* patch);
VSL_C_API VslModel* vsl_model_apply_patch(const VslModel* base, const VslPatch* patch);
VSL_C_API VslOwnedBuf vsl_patch_encode_vsld(const VslPatch* patch);
VSL_C_API VslPatch* vsl_patch_decode_vsld(const uint8_t* data, size_t len, VslOwnedBuf* err_out);

/* Read-only VslModel traversal (for C / FFI / schema-driven codec runtimes) */
typedef enum VslValueKind {
    VSL_VAL_NONE = 0,
    VSL_VAL_NULL = 1,
    VSL_VAL_INT = 2,
    VSL_VAL_FLOAT = 3,
    VSL_VAL_STRING = 4,
    VSL_VAL_REF = 5,
    VSL_VAL_CONTAINER = 6,
    VSL_VAL_EVAL = 7,
    VSL_VAL_OTHER = 8
} VslValueKind;

VSL_C_API VslOwnedBuf vsl_model_package(const VslModel* model);
VSL_C_API size_t vsl_model_root_count(const VslModel* model);
VSL_C_API uint32_t vsl_model_root_at(const VslModel* model, size_t index);

VSL_C_API VslOwnedBuf vsl_model_entry_name(const VslModel* model, uint32_t entry_id);
VSL_C_API VslOwnedBuf vsl_model_entry_type(const VslModel* model, uint32_t entry_id);
VSL_C_API uint64_t vsl_model_entry_hash(const VslModel* model, uint32_t entry_id);

VSL_C_API VslValueKind vsl_model_entry_value_kind(const VslModel* model, uint32_t entry_id);
VSL_C_API int64_t vsl_model_entry_int_val(const VslModel* model, uint32_t entry_id);
VSL_C_API double vsl_model_entry_float_val(const VslModel* model, uint32_t entry_id);
VSL_C_API VslOwnedBuf vsl_model_entry_str_val(const VslModel* model, uint32_t entry_id);

VSL_C_API size_t vsl_model_entry_child_count(const VslModel* model, uint32_t entry_id);
VSL_C_API uint32_t vsl_model_entry_child_at(const VslModel* model, uint32_t entry_id, size_t index);

VSL_C_API size_t vsl_model_entry_mount_count(const VslModel* model, uint32_t entry_id);
VSL_C_API size_t vsl_model_metadata_decl_count(const VslModel* model);
VSL_C_API uint32_t vsl_model_metadata_decl_id(const VslModel* model, size_t index);
VSL_C_API int vsl_model_entry_mount_is_ref(const VslModel* model, uint32_t entry_id, size_t index);
VSL_C_API VslOwnedBuf vsl_model_entry_mount_name(const VslModel* model, uint32_t entry_id, size_t index);

/* ---------------------------------------------------------------------------
 * L1 Zero-Copy Read-Only VSLB View (zero malloc per query, borrowed VslStrView)
 * --------------------------------------------------------------------------- */
enum VslViewFlags {
    VSL_VIEW_FLAG_NONE = 0u,
    VSL_VIEW_FLAG_VERIFY = 1u << 0 /* O(n) pre-verify sections, indices, and acyclicity */
};

typedef struct VslViewEntryInfo {
    VslStrView name;         /* borrowed UTF-8 slice into VSLB STRT (not NUL-terminated) */
    VslStrView type_name;    /* borrowed UTF-8 slice for Typed/Named entries */
    uint64_t hash;           /* Entry Merkle hash if HASH section is present, else 0 */
    uint32_t body_container; /* view-local ContainerId (0 if none) */
    uint32_t child_count;    /* number of entries in body_container */
    uint32_t mount_count;    /* number of decorators attached to this entry */
    uint32_t value_kind;     /* VslValueKind */
    int64_t int_val;
    double float_val;
    VslStrView str_val;      /* borrowed UTF-8 slice when value_kind == VSL_VAL_STRING */
} VslViewEntryInfo;

typedef int (*VslViewWalkFn)(void* user_data, uint32_t entry_id, uint32_t depth);

/* Open a zero-copy view over [data, data + len). Caller must keep data alive until close. */
VSL_C_API VslView* vsl_view_open(const uint8_t* data,
                                 size_t len,
                                 uint32_t flags,
                                 VslOwnedBuf* err_out);
VSL_C_API void vsl_view_close(VslView* view);
VSL_C_API int vsl_view_is_verified(const VslView* view);
VSL_C_API int vsl_view_is_aligned(const VslView* view);
VSL_C_API uint64_t vsl_view_model_hash(const VslView* view);
VSL_C_API uint32_t vsl_view_entry_count(const VslView* view);
VSL_C_API uint32_t vsl_view_root_count(const VslView* view);
VSL_C_API uint32_t vsl_view_root_id(const VslView* view, uint32_t index);
VSL_C_API uint32_t vsl_view_metadata_decl_count(const VslView* view);
VSL_C_API uint32_t vsl_view_metadata_decl_id(const VslView* view, uint32_t index);
VSL_C_API uint32_t vsl_view_find_entry(const VslView* view,
                                       const char* address,
                                       size_t address_len);
VSL_C_API int vsl_view_get_entry_info(const VslView* view,
                                      uint32_t entry_id,
                                      VslViewEntryInfo* out_info);
VSL_C_API uint32_t vsl_view_container_entry_count(const VslView* view, uint32_t container_id);
VSL_C_API uint32_t vsl_view_container_entry_at(const VslView* view,
                                               uint32_t container_id,
                                               uint32_t index);
/* Pre-order walk over verified view (returns 1 on full walk, 0 if unverified or stopped early). */
VSL_C_API int vsl_view_walk_preorder(const VslView* view, VslViewWalkFn cb, void* user_data);

/* ---------------------------------------------------------------------------
 * L4 / L5: Multi-Layer Composition & Real-Time Hot-Patch Session (DLT3/DLTA/DLTB)
 * --------------------------------------------------------------------------- */
/* Compose an ordered array of models (weakest -> strongest). Caller owns returned VslModel. */
VSL_C_API VslModel* vsl_compose_models(const VslModel* const* layers,
                                       size_t layer_count,
                                       int prune_inactive,
                                       VslOwnedBuf* err_out);

/* Compute minimal sparse override model from base to edited. Caller owns returned VslModel. */
VSL_C_API VslModel* vsl_compute_sparse_over(const VslModel* base, const VslModel* edited);

typedef struct VslLiveFrameInfo {
    uint64_t seq;
    uint64_t base_hash;
    uint64_t target_hash;
    int is_value_only; /* 1 = DLT3 minimal value delta, 0 = DLTA/DLTB structural delta */
    size_t dirty_path_count;
} VslLiveFrameInfo;

VSL_C_API VslLiveSession* vsl_live_session_create(const VslModel* initial);
VSL_C_API void vsl_live_session_destroy(VslLiveSession* sess);
VSL_C_API uint64_t vsl_live_session_hash(const VslLiveSession* sess);
VSL_C_API uint64_t vsl_live_session_seq(const VslLiveSession* sess);

/* Diff current -> next, commit next, write frame metadata + wire bytes (caller frees out_wire). */
VSL_C_API int vsl_live_session_diff_and_commit(VslLiveSession* sess,
                                               const VslModel* next,
                                               VslLiveFrameInfo* out_info,
                                               VslOwnedBuf* out_wire);

/* Receiver-side atomic application of a DLT3/DLTA/DLTB wire frame. */
VSL_C_API int vsl_live_session_apply_wire(VslLiveSession* sess,
                                          uint64_t seq,
                                          uint64_t base_hash,
                                          uint64_t target_hash,
                                          int is_value_only,
                                          const uint8_t* wire,
                                          size_t wire_len,
                                          VslOwnedBuf* err_out);

/* Atomically roll back to the previous revision (returns 1 on success, 0 on error). */
VSL_C_API int vsl_live_session_rollback(VslLiveSession* sess, VslOwnedBuf* err_out);

/* ---------------------------------------------------------------------------
 * L2 / L3 / L4 / L5: Host SDK (Profiles, Rules, Bindings, Modular Native Backends)
 * --------------------------------------------------------------------------- */
VSL_C_API VslHost* vsl_host_create(void);
VSL_C_API void vsl_host_destroy(VslHost* host);

VSL_C_API int vsl_host_load_profile_text(VslHost* host,
                                         const char* utf8,
                                         size_t len,
                                         VslOwnedBuf* err_out);

/* Register or replace a backend target backed by declarative .vsl Bindings + optional C fallback */
VSL_C_API int vsl_host_register_c_backend(VslHost* host,
                                          const char* target_name,
                                          VslBackendFallbackFn fallback_fn,
                                          void* user_data);

VSL_C_API int vsl_host_unregister_backend(VslHost* host, const char* target_name);

VSL_C_API VslCompileResult* vsl_host_compile(const VslHost* host,
                                             const VslModel* model,
                                             const char* target_backend);

VSL_C_API void vsl_compile_result_destroy(VslCompileResult* res);
VSL_C_API int vsl_compile_result_ok(const VslCompileResult* res);
VSL_C_API size_t vsl_compile_result_diag_count(const VslCompileResult* res);
VSL_C_API VslOwnedBuf vsl_compile_result_format_diags(const VslCompileResult* res);
VSL_C_API size_t vsl_compile_result_op_count(const VslCompileResult* res);
VSL_C_API VslOwnedBuf vsl_compile_result_backend_artifact(const VslCompileResult* res);

/* Project lowered L4 graph back to a standard L0 VslModel (caller owns and destroys) */
VSL_C_API VslModel* vsl_compile_result_export_lowered(const VslCompileResult* res);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* VSL_C_H */
