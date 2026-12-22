#include <vsl/vsl_base.h>
#include <vsl/vsl_c.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(vsl_status) == 4 && sizeof(vsl_api_header) == 16, "ABI prefix");
_Static_assert(offsetof(vsl_base_api, status_name) == 16, "table alignment");
_Static_assert(sizeof(vsl_base_api) == 16 + 5 * sizeof(void (*)(void)), "v2.0 table");
_Static_assert(sizeof(VslStrView) == sizeof(void*) + sizeof(size_t), "v1 slice");
_Static_assert(offsetof(VslOwnedBuf, len) == sizeof(void*), "v1 buffer");
_Static_assert(offsetof(VslViewEntryInfo, hash) == 2 * sizeof(VslStrView), "v1 entry");

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void) {
#define VSL_V1(ret, name, args) do { ret (*volatile fn) args = name; CHECK(fn != NULL); } while (0);
#include "v1_symbols.inc"
#undef VSL_V1
    CHECK(vsl_c_abi_version() == 1);
    struct { vsl_base_api api; uint8_t extra[8]; } storage;
    memset(&storage, 0, sizeof storage);
    memset(storage.extra, 0x5a, sizeof storage.extra);
    vsl_base_api* api = &storage.api;
    CHECK(vsl_get_api(2, 1, sizeof *api, NULL) == VSL_STATUS_ARGUMENT);
    CHECK(vsl_get_api(1, 1, sizeof *api, api) == VSL_STATUS_ABI_MISMATCH);
    CHECK(vsl_get_api(2, UINT32_MAX, sizeof *api, api) == VSL_STATUS_UNSUPPORTED);
    CHECK(vsl_get_api(2, 1, sizeof *api - 1, api) == VSL_STATUS_BUFFER_TOO_SMALL);
    for (size_t i = 0; i < sizeof *api; ++i) CHECK(((const uint8_t*)api)[i] == 0);
    CHECK(vsl_get_api(VSL_API_MAJOR, VSL_MODULE_BASE, sizeof storage, &storage) == VSL_STATUS_OK);
    CHECK(api->header.major == 2 && api->header.module == 1 && api->header.struct_size == sizeof *api);
    for (size_t i = 0; i < sizeof storage.extra; ++i) CHECK(storage.extra[i] == 0x5a);
    CHECK(strcmp(api->status_name(VSL_STATUS_CONFLICT), "CONFLICT") == 0);
    CHECK(strcmp(api->status_name(-1), "UNKNOWN") == 0);
    uint8_t raw[] = {42, 0, 255};
    vsl_buffer* buffer = NULL;
    vsl_bytes src = {raw, sizeof raw}, slice = {0};
    CHECK(api->buffer_copy(&src, &buffer) == VSL_STATUS_OK && buffer);
    raw[0] = 0;
    CHECK(api->buffer_retain(buffer) == VSL_STATUS_OK);
    api->buffer_release(buffer);
    CHECK(api->buffer_view(buffer, &slice) == VSL_STATUS_OK && slice.size == 3);
    CHECK(slice.data[0] == 42 && !slice.data[1] && slice.data[2] == 255);
    vsl_buffer* bad = buffer;
    src.size = SIZE_MAX;
    CHECK(api->buffer_copy(&src, &bad) == VSL_STATUS_RANGE && !bad);
    src.data = NULL;
    CHECK(api->buffer_copy(&src, &bad) == VSL_STATUS_ARGUMENT && !bad);
    api->buffer_release(buffer);
    src.size = 0;
    CHECK(api->buffer_copy(&src, &buffer) == VSL_STATUS_OK);
    CHECK(api->buffer_view(buffer, &slice) == VSL_STATUS_OK && !slice.size && !slice.data);
    api->buffer_release(buffer);
    api->buffer_release(NULL);
    CHECK(api->buffer_retain(NULL) == VSL_STATUS_ARGUMENT);
    CHECK(api->buffer_view(NULL, &slice) == VSL_STATUS_ARGUMENT && !slice.data && !slice.size);
    return 0;
}
