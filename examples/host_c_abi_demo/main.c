#include <vsl/vsl_c.h>

#include <stdio.h>
#include <string.h>

/* Modular C backend fallback callback (e.g. scripting engine or native host logic) */
static int demo_backend_fallback(void* user_data,
                                 VslStrView node_path,
                                 VslStrView node_type,
                                 VslStrView node_name,
                                 char* out_target_op,
                                 size_t out_target_op_cap) {
    (void)user_data;
    (void)node_path;
    if (node_type.len == 7 && memcmp(node_type.data, "Compute", 7) == 0) {
        int n = snprintf(out_target_op, out_target_op_cap, "native.compute(%.*s)",
                         (int)node_name.len, node_name.data);
        return (n > 0 && (size_t)n < out_target_op_cap) ? 1 : 0;
    }
    return 0;
}

int main(void) {
    if (vsl_c_abi_version() != VSL_C_ABI_VERSION) {
        fprintf(stderr, "ABI mismatch\n");
        return 1;
    }

    /* 1. Create Host, load a domain Profile, and register a modular C backend */
    VslHost* host = vsl_host_create();
    const char* profile_src =
        "package /demo/profile\n"
        "Compute : Type {\n"
        "    kind = .node\n"
        "    fields = [\n"
        "        { name = \"Scale\", type = int32, dir = .in }\n"
        "    ]\n"
        "}\n";
    VslOwnedBuf err = {0, 0};
    if (!vsl_host_load_profile_text(host, profile_src, strlen(profile_src), &err)) {
        fprintf(stderr, "profile error: %.*s\n", (int)err.len, (const char*)err.data);
        vsl_free_buf(err);
        vsl_host_destroy(host);
        return 2;
    }
    if (!vsl_host_register_c_backend(host, "demo_vm", demo_backend_fallback, NULL)) {
        fprintf(stderr, "failed to register C backend\n");
        vsl_host_destroy(host);
        return 3;
    }

    /* 2. Parse .vsl document, compile through L3/L4, and inspect backend artifact */
    const char* doc_v1 =
        "package /demo/app\n"
        "using /demo/profile\n"
        "StageA : Compute { Scale = 2 }\n"
        "StageB : Compute { Scale = 4 }\n";
    VslModel* m1 = vsl_model_parse_text(doc_v1, strlen(doc_v1), &err);
    if (!m1) {
        fprintf(stderr, "parse error: %.*s\n", (int)err.len, (const char*)err.data);
        vsl_free_buf(err);
        vsl_host_destroy(host);
        return 4;
    }

    VslCompileResult* cr = vsl_host_compile(host, m1, "demo_vm");
    if (!cr || !vsl_compile_result_ok(cr)) {
        VslOwnedBuf d = cr ? vsl_compile_result_format_diags(cr) : (VslOwnedBuf){0, 0};
        fprintf(stderr, "compile failed: %.*s\n", (int)d.len, d.data ? (const char*)d.data : "");
        vsl_free_buf(d);
        vsl_compile_result_destroy(cr);
        vsl_model_destroy(m1);
        vsl_host_destroy(host);
        return 5;
    }
    VslOwnedBuf artifact = vsl_compile_result_backend_artifact(cr);
    if (artifact.len == 0) {
        fprintf(stderr, "empty backend artifact\n");
        return 6;
    }

    /* 3. Read-only VslModel traversal (zero C++ dependency) */
    size_t roots = vsl_model_root_count(m1);
    if (roots != 2) {
        fprintf(stderr, "expected 2 root entries, got %zu\n", roots);
        return 7;
    }
    uint32_t r0 = vsl_model_root_at(m1, 0);
    VslOwnedBuf r0_name = vsl_model_entry_name(m1, r0);
    VslOwnedBuf r0_type = vsl_model_entry_type(m1, r0);
    if (vsl_model_entry_child_count(m1, r0) != 1) {
        fprintf(stderr, "expected 1 child field on StageA\n");
        return 8;
    }
    uint32_t c0 = vsl_model_entry_child_at(m1, r0, 0);
    int64_t scale_v1 = vsl_model_entry_int_val(m1, c0);
    if (scale_v1 != 2) {
        fprintf(stderr, "expected Scale=2, got %lld\n", (long long)scale_v1);
        return 9;
    }

    /* 4. Incremental VSLD diff / patch roundtrip */
    const char* doc_v2 =
        "package /demo/app\n"
        "using /demo/profile\n"
        "StageA : Compute { Scale = 8 }\n"
        "StageB : Compute { Scale = 4 }\n";
    VslModel* m2 = vsl_model_parse_text(doc_v2, strlen(doc_v2), &err);
    VslPatch* diff = vsl_model_diff(m1, m2);
    VslOwnedBuf vsld = vsl_patch_encode_vsld(diff);
    VslPatch* decoded_patch = vsl_patch_decode_vsld(vsld.data, vsld.len, &err);
    VslModel* patched = vsl_model_apply_patch(m1, decoded_patch);
    if (!patched || vsl_model_hash(patched) != vsl_model_hash(m2)) {
        fprintf(stderr, "VSLD patch Merkle hash mismatch\n");
        return 10;
    }

    printf("host_c_abi_demo OK (ABI v%u, root0=%.*s:%.*s, ops=%zu, vsld=%zuB)\n",
           vsl_c_abi_version(),
           (int)r0_name.len, (const char*)r0_name.data,
           (int)r0_type.len, (const char*)r0_type.data,
           vsl_compile_result_op_count(cr),
           vsld.len);

    vsl_free_buf(r0_name);
    vsl_free_buf(r0_type);
    vsl_free_buf(artifact);
    vsl_free_buf(vsld);
    vsl_model_destroy(patched);
    vsl_patch_destroy(decoded_patch);
    vsl_patch_destroy(diff);
    vsl_model_destroy(m2);
    vsl_compile_result_destroy(cr);
    vsl_model_destroy(m1);
    vsl_host_destroy(host);
    return 0;
}
