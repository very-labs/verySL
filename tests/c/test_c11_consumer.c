/* Pure ISO C11 consumer test for vsl_c.h (including zero-copy VslView ABI). */
#include "vsl/vsl_c.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

struct WalkState {
    const VslView* view;
    uint32_t count;
    uint32_t max_depth;
};

static int on_walk_entry(void* ud, uint32_t entry_id, uint32_t depth) {
    struct WalkState* st = (struct WalkState*)ud;
    VslViewEntryInfo info;
    if (!vsl_view_get_entry_info(st->view, entry_id, &info)) return 0;
    ++st->count;
    if (depth > st->max_depth) st->max_depth = depth;
    return 1;
}

static int str_eq(VslStrView sv, const char* lit) {
    size_t n = strlen(lit);
    return sv.len == n && sv.data != NULL && memcmp(sv.data, lit, n) == 0;
}

int main(void) {
    CHECK(vsl_c_abi_version() == VSL_C_ABI_VERSION, "abi version matches header");

    const char* src =
        "package /demo/c11\n"
        "#[!Hero]\n"
        "Hero: Entity {\n"
        "  hp: Int = 120\n"
        "  speed: Float = 4.5\n"
        "  title: Str = \"Knight\"\n"
        "}\n"
        "!Hero = [!0]\n"
        "!0 = [Meta{ tag = \"ok\" }]\n";

    VslOwnedBuf err = {NULL, 0};
    VslModel* m = vsl_model_parse_text(src, strlen(src), &err);
    CHECK(m != NULL, "parse text");
    if (err.data) vsl_free_buf(err);
    if (!m) return 1;
    CHECK(vsl_model_metadata_decl_count(m) == 2 && !vsl_model_metadata_decl_id(m, 2), "metadata declarations");
    CHECK(vsl_model_entry_mount_is_ref(m, vsl_model_metadata_decl_id(m, 0), 0), "nested metadata reference");

    uint64_t expected_hash = vsl_model_hash(m);
    /* bit0=hashes, bit3=index_hash */
    VslOwnedBuf vslb = vsl_model_encode_vslb(m, 1u | 8u);
    CHECK(vslb.data != NULL && vslb.len > 32u, "encode vslb");

    VslOwnedBuf verr = {NULL, 0};
    VslView* view = vsl_view_open(vslb.data, vslb.len, VSL_VIEW_FLAG_VERIFY, &verr);
    CHECK(view != NULL, "open verified VslView");
    if (verr.data) vsl_free_buf(verr);
    if (view) {
        CHECK(vsl_view_is_verified(view) == 1, "view is verified");
        CHECK(vsl_view_is_aligned(view) == 1, "view is 16B zero-copy aligned");
        CHECK(vsl_view_model_hash(view) == expected_hash, "view hash matches model hash");
        CHECK(vsl_view_root_count(view) == 1u, "root count is 1");
        CHECK(vsl_view_metadata_decl_count(view) == 2 && vsl_view_metadata_decl_id(view, 0) != 0 &&
              !vsl_view_metadata_decl_id(view, 2), "view metadata separate from roots");

        uint32_t hero_id = vsl_view_find_entry(view, "/demo/c11/Hero", 14u);
        CHECK(hero_id != 0u, "find /demo/c11/Hero by index");
        CHECK(hero_id == vsl_view_root_id(view, 0u), "root id matches /demo/c11/Hero");

        VslViewEntryInfo hero_info = {0};
        CHECK(vsl_view_get_entry_info(view, hero_id, &hero_info) == 1, "get Hero info");
        CHECK(str_eq(hero_info.name, "Hero"), "Hero name borrowed");
        CHECK(str_eq(hero_info.type_name, "Entity"), "Hero type_name borrowed");
        CHECK(hero_info.child_count == 3u, "Hero has 3 children");
        CHECK(hero_info.mount_count == 1u, "Hero has 1 mount");
        CHECK(hero_info.hash != 0u, "Hero entry hash present");

        uint32_t hp_id = vsl_view_container_entry_at(view, hero_info.body_container, 0u);
        uint32_t spd_id = vsl_view_container_entry_at(view, hero_info.body_container, 1u);
        uint32_t ttl_id = vsl_view_container_entry_at(view, hero_info.body_container, 2u);

        VslViewEntryInfo hp_info = {0}, spd_info = {0}, ttl_info = {0};
        CHECK(vsl_view_get_entry_info(view, hp_id, &hp_info) == 1, "get hp info");
        CHECK(str_eq(hp_info.name, "hp") && hp_info.value_kind == VSL_VAL_INT && hp_info.int_val == 120,
              "hp int value");

        CHECK(vsl_view_get_entry_info(view, spd_id, &spd_info) == 1, "get speed info");
        CHECK(str_eq(spd_info.name, "speed") && spd_info.value_kind == VSL_VAL_FLOAT &&
                  spd_info.float_val > 4.49 && spd_info.float_val < 4.51,
              "speed float value");

        CHECK(vsl_view_get_entry_info(view, ttl_id, &ttl_info) == 1, "get title info");
        CHECK(str_eq(ttl_info.name, "title") && ttl_info.value_kind == VSL_VAL_STRING &&
                  str_eq(ttl_info.str_val, "Knight"),
              "title borrowed string value");
        /* Confirm zero-copy: borrowed string pointer points inside vslb buffer */
        CHECK((const uint8_t*)ttl_info.str_val.data >= vslb.data &&
                  (const uint8_t*)ttl_info.str_val.data < vslb.data + vslb.len,
              "str_val is zero-copy pointer into backing vslb buffer");

        struct WalkState ws = {view, 0u, 0u};
        CHECK(vsl_view_walk_preorder(view, on_walk_entry, &ws) == 1, "verified preorder walk");
        CHECK(ws.count == 4u && ws.max_depth == 1u, "walked Hero + 3 children at depth 1");

        vsl_view_close(view);
    }

    /* Negative test: truncated/corrupt buffer must be rejected cleanly */
    VslOwnedBuf bad_err = {NULL, 0};
    VslView* bad = vsl_view_open(vslb.data, 16u, VSL_VIEW_FLAG_VERIFY, &bad_err);
    CHECK(bad == NULL, "reject truncated vslb");
    CHECK(bad_err.data != NULL && bad_err.len > 0u, "error message populated");
    if (bad_err.data) vsl_free_buf(bad_err);

    /* Test C11 vsl_compose_models + vsl_compute_sparse_over + vsl_live_session_* */
    const char* ov_src =
        "package /demo/c11\n"
        "Hero: Entity {\n"
        "  hp: Int = 200\n"
        "}\n";
    VslOwnedBuf oerr = {NULL, 0};
    VslModel* ov = vsl_model_parse_text(ov_src, strlen(ov_src), &oerr);
    CHECK(ov != NULL, "parse override model");
    if (oerr.data) vsl_free_buf(oerr);
    if (ov) {
        const VslModel* layers[2] = {m, ov};
        VslOwnedBuf cerr = {NULL, 0};
        VslModel* composed = vsl_compose_models(layers, 2u, 1, &cerr);
        CHECK(composed != NULL, "C11 vsl_compose_models succeeds");
        if (cerr.data) vsl_free_buf(cerr);

        if (composed) {
            VslModel* sparse = vsl_compute_sparse_over(m, composed);
            CHECK(sparse != NULL, "C11 vsl_compute_sparse_over succeeds");
            if (sparse) vsl_model_destroy(sparse);

            VslLiveSession* sender = vsl_live_session_create(m);
            VslLiveSession* receiver = vsl_live_session_create(m);
            CHECK(sender != NULL && receiver != NULL, "create C11 live sessions");
            if (sender && receiver) {
                VslLiveFrameInfo fi = {0};
                VslOwnedBuf wire = {NULL, 0};
                CHECK(vsl_live_session_diff_and_commit(sender, composed, &fi, &wire) == 1,
                      "C11 live diff_and_commit");
                CHECK(fi.is_value_only == 1 && fi.seq == 1u && wire.len > 0u,
                      "C11 live emits DLT3 frame");
                VslOwnedBuf aerr = {NULL, 0};
                CHECK(vsl_live_session_apply_wire(receiver, fi.seq, fi.base_hash, fi.target_hash,
                                                  fi.is_value_only, wire.data, wire.len,
                                                  &aerr) == 1,
                      "C11 live apply_wire");
                if (aerr.data) vsl_free_buf(aerr);
                CHECK(vsl_live_session_hash(receiver) == vsl_model_hash(composed),
                      "C11 receiver hash matches composed");
                CHECK(vsl_live_session_seq(receiver) == 1u, "C11 receiver seq is 1");
                VslOwnedBuf rerr = {NULL, 0};
                CHECK(vsl_live_session_rollback(receiver, &rerr) == 1, "C11 live rollback");
                if (rerr.data) vsl_free_buf(rerr);
                CHECK(vsl_live_session_hash(receiver) == expected_hash &&
                          vsl_live_session_seq(receiver) == 0u,
                      "C11 receiver rolled back to original hash and seq 0");
                /* Negative checks: empty rollback & null args */
                VslOwnedBuf eerr = {NULL, 0};
                CHECK(vsl_live_session_rollback(receiver, &eerr) == 0,
                      "empty rollback returns 0");
                if (eerr.data) vsl_free_buf(eerr);
                CHECK(vsl_compute_sparse_over(NULL, composed) == NULL,
                      "sparse_over rejects null base");
                VslOwnedBuf nerr = {NULL, 0};
                CHECK(vsl_compose_models(NULL, 1u, 1, &nerr) == NULL,
                      "compose_models rejects null layers");
                if (nerr.data) vsl_free_buf(nerr);
                vsl_free_buf(wire);
            }
            vsl_live_session_destroy(sender);
            vsl_live_session_destroy(receiver);
            vsl_model_destroy(composed);
        }
        vsl_model_destroy(ov);
    }

    vsl_free_buf(vslb);
    vsl_model_destroy(m);

    if (g_failures == 0) {
        printf("[C11] PASS: zero-copy VslView C11 consumer checks passed\n");
        return 0;
    }
    return 1;
}
