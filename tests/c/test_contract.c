#include <vsl/vsl_artifact.h>
#include <vsl/vsl_compose.h>
#include <vsl/vsl_edit.h>
#include <vsl/vsl_host.h>
#include <vsl/vsl_link.h>
#include <vsl/vsl_named.h>
#include <vsl/vsl_policy.h>
#include <vsl/vsl_delivery.h>
#include <vsl/vsl_package_metadata.h>
#include <vsl/vsl_publish.h>
#include <vsl/vsl_temporal.h>
#include <vsl/vsl_workspace.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

static int contract(unsigned id, size_t size) {
    unsigned char data[512], original[512];
    CHECK(size < sizeof data);
    memset(data, 0xa5, sizeof data);
    memcpy(original, data, sizeof data);
    CHECK(vsl_get_api(2, id, size, NULL) == VSL_STATUS_ARGUMENT);
    CHECK(vsl_get_api(1, id, size, data) == VSL_STATUS_ABI_MISMATCH);
    CHECK(!memcmp(data, original, sizeof data));
#ifdef TEST_OFFLINE
    if (id > 2 && id != 15 && id != 18 && id != 20 && id != 21 && id != 22 && id != 24 && id != 25) {
        CHECK(vsl_get_api(2, id, sizeof data, data) == VSL_STATUS_UNSUPPORTED);
        CHECK(!memcmp(data, original, sizeof data));
        return 0;
    }
#endif
    CHECK(vsl_get_api(2, id, size - 1, data) == VSL_STATUS_BUFFER_TOO_SMALL);
    CHECK(!memcmp(data, original, sizeof data));
    CHECK(!vsl_get_api(2, id, sizeof data, data));
    vsl_api_header h;
    memcpy(&h, data, sizeof h);
    CHECK(h.major == 2 && h.minor == 0 && h.module == id && h.struct_size == size);
    CHECK(!memcmp(data + size, original + size, sizeof data - size));
    return 0;
}

#define TABLE(name, id, type, slots) do { \
    _Static_assert(VSL_MODULE_##name == id, "module id changed"); \
    _Static_assert(offsetof(type, header) == 0, "header moved"); \
    _Static_assert(sizeof(type) == 16 + slots * sizeof(void (VSL_CALL *)(void)), "table size changed"); \
    CHECK(!contract(id, sizeof(type))); \
} while (0)

int main(void) {
    TABLE(BASE, 1, vsl_base_api, 5);
    TABLE(DOCUMENT, 2, vsl_document_api, 13);
    TABLE(CODEC, 3, vsl_codec_api, 5);
    TABLE(METADATA, 4, vsl_metadata_api, 2);
    TABLE(BUILDER, 5, vsl_builder_api, 9);
    TABLE(PATCH, 6, vsl_patch_api, 3);
    TABLE(REPOSITORY, 7, vsl_repository_api, 18);
    TABLE(TRANSACTION, 8, vsl_transaction_api, 7);
    TABLE(PUBLISH, 9, vsl_publish_api, 4);
    TABLE(SNAPSHOT, 10, vsl_snapshot_api, 10);
    TABLE(PACKAGE, 11, vsl_package_api, 8);
    TABLE(WORKSPACE, 12, vsl_workspace_api, 7);
    TABLE(LINK, 13, vsl_link_api, 5);
    TABLE(PACKAGE_METADATA, 14, vsl_package_metadata_api, 2);
    TABLE(SCHEMA, 15, vsl_schema_api, 8);
    TABLE(COMPOSE, 16, vsl_compose_api, 2);
    TABLE(TEMPORAL, 17, vsl_temporal_api, 12);
    TABLE(ARTIFACT, 18, vsl_artifact_api, 6);
    TABLE(ARTIFACT_BUILD, 19, vsl_artifact_build_api, 1);
    TABLE(HOST, 20, vsl_host_api, 6);
    TABLE(LIVE, 21, vsl_live_api, 6);
    TABLE(SHAPE, 22, vsl_shape_api, 2);
    TABLE(NAMED, 23, vsl_named_api, 1);
    TABLE(POLICY, 24, vsl_policy_api, 4);
    TABLE(DELIVERY, 25, vsl_delivery_api, 2);
    TABLE(DELIVERY_BUILD, 26, vsl_delivery_build_api, 1);
    return 0;
}
