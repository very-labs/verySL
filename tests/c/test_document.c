#include <vsl/vsl_document.h>
#include <vsl/vsl_c.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define STR(x) {x, sizeof(x) - 1}

static vsl_base_api base;
static vsl_document_api api;
static void VSL_CALL dropped(void* user) { ++*(int*)user; }

static int query(vsl_document* d, uint32_t flags) {
    vsl_document_info info;
    CHECK(!api.info(d, &info));
    CHECK(info.flags == flags && info.root_count == 1 && info.metadata_count == 1);
    uint32_t id, root, meta;
    vsl_entry_info e;
    CHECK(!api.metadata_at(d, 0, &meta) && !api.read(d, meta, &e));
    CHECK(e.mount_count == 1);
    CHECK(api.metadata_at(d, 1, &id) == VSL_STATUS_RANGE && !id);
    CHECK(!api.child_at(d, 0, 0, &root) && !api.read(d, root, &e));
    CHECK(e.body_kind == VSL_BODY_LIST && e.mount_count == 1 && e.child_count == 4);
    CHECK(api.child_at(d, root, 4, &id) == VSL_STATUS_RANGE && id == 0);
    CHECK(api.child_at(d, 0, UINT32_MAX, &id) == VSL_STATUS_RANGE && !id);
    CHECK(!api.child_at(d, root, 2, &id));
    const vsl_string path = STR("/p/Rows/#2"), missing = STR("/p/Rows/Item");
    uint32_t found;
    if (flags & VSL_DOC_INDEX) {
        CHECK(!api.find(d, &path, &found) && found == id);
        CHECK(api.find(d, &missing, &found) == VSL_STATUS_NOT_FOUND && !found);
    } else CHECK(api.find(d, &path, &found) == VSL_STATUS_UNSUPPORTED && !found);
    uint32_t ids[] = {id, 0, UINT32_MAX, id, root};
    vsl_entry_info rows[5] = {0};
    size_t n;
    CHECK(!api.read_many(d, NULL, 0, NULL, 0, &n) && !n);
    CHECK(api.read_many(d, ids, 5, rows, 4, &n) == VSL_STATUS_BUFFER_TOO_SMALL && n == 5 && !rows[0].id);
    CHECK(!api.read_many(d, ids, 5, rows, 5, &n) && n == 5);
    CHECK(rows[0].id == id && rows[0].status == 0 && rows[0].value_kind == VSL_VALUE_STRING);
    CHECK(rows[1].status == VSL_STATUS_RANGE && rows[2].status == VSL_STATUS_RANGE);
    CHECK(rows[0].string_value.size == 5 && !memcmp(rows[0].string_value.data, "hello", 5));
    CHECK(rows[3].string_value.data == rows[0].string_value.data && rows[4].id == root);
    CHECK((rows[0].hash != 0) == !!(flags & VSL_DOC_HASHES));
    CHECK(!api.child_at(d, root, 3, &id) && !api.read(d, id, &e));
    CHECK(e.body_kind == VSL_BODY_OBJECT && e.child_count == 1);
    CHECK(!api.child_at(d, id, 0, &id) && !api.read(d, id, &e));
    CHECK(e.value_kind == VSL_VALUE_INT && e.int_value == 0);
    return 0;
}

int main(void) {
    CHECK(!vsl_get_api(2, VSL_MODULE_BASE, sizeof base, &base));
    CHECK(vsl_get_api(2, VSL_MODULE_DOCUMENT, sizeof api - 1, &api) == VSL_STATUS_BUFFER_TOO_SMALL);
    CHECK(!vsl_get_api(2, VSL_MODULE_DOCUMENT, sizeof api, &api));
    CHECK(api.header.module == VSL_MODULE_DOCUMENT && api.header.struct_size == sizeof api);
    const vsl_string source = STR("package /p\n!0 = [Doc]\n#[!0] Rows = [Item { X = 1 }, Item { X = 2 }, \"hello\", { X = 0 }]\n");
    vsl_context* ctx = NULL;
    vsl_document* doc = NULL;
    vsl_buffer* err = NULL;
    vsl_context_options opt = {sizeof opt, VSL_DOC_INDEX, 1, 1};
    opt.struct_size--;
    CHECK(api.context_create(&opt, &ctx) == VSL_STATUS_BUFFER_TOO_SMALL && !ctx);
    opt.struct_size++;
    opt.arena_flags = VSL_DOC_VIEW;
    CHECK(api.context_create(&opt, &ctx) == VSL_STATUS_UNSUPPORTED && !ctx);
    opt.arena_flags = VSL_DOC_INDEX;
    CHECK(!api.context_create(&opt, &ctx));
    CHECK(api.parse(ctx, &source, &doc, NULL) == VSL_STATUS_RANGE && !doc);
    api.context_release(ctx);
    opt.max_input_bytes = 0;
    CHECK(!api.context_create(&opt, &ctx));
    CHECK(api.parse(ctx, &source, &doc, NULL) == VSL_STATUS_RANGE && !doc);
    api.context_release(ctx);
    opt.arena_flags = 0;
    CHECK(!api.context_create(&opt, &ctx) && !api.parse(ctx, &source, &doc, NULL));
    CHECK(!query(doc, 0));
    api.release(doc);
    api.context_release(ctx);
    CHECK(!api.context_create(NULL, &ctx));
    const vsl_string scalars = STR("A = [nan, 1.5, \"\", -7]\n");
    CHECK(!api.parse(ctx, &scalars, &doc, NULL));
    uint32_t list, ids[4];
    CHECK(!api.child_at(doc, 0, 0, &list));
    for (uint32_t i = 0; i < 4; ++i) CHECK(!api.child_at(doc, list, i, &ids[i]));
    vsl_entry_info values[4];
    size_t count;
    CHECK(!api.read_many(doc, ids, 4, values, 4, &count) && count == 4);
    CHECK(values[0].value_kind == VSL_VALUE_NAN && values[1].value_kind == VSL_VALUE_FLOAT);
    CHECK(values[1].float_value == 1.5 && values[2].value_kind == VSL_VALUE_STRING && !values[2].string_value.size);
    CHECK(values[3].value_kind == VSL_VALUE_INT && values[3].int_value == -7);
    api.release(doc);
    const vsl_string bad = STR("A = [");
    CHECK(api.parse(ctx, &bad, &doc, &err) == VSL_STATUS_INVALID_DATA && !doc && err);
    vsl_bytes msg;
    CHECK(!base.buffer_view(err, &msg) && msg.size);
    base.buffer_release(err);
    CHECK(!api.parse(ctx, &source, &doc, &err) && !err);
    CHECK(!query(doc, VSL_DOC_INDEX | VSL_DOC_HASHES));
    api.release(doc);
    VslModel* m = vsl_model_parse_text(source.data, source.size, NULL);
    CHECK(m);
    VslOwnedBuf raw = vsl_model_encode_vslb(m, 9);
    vsl_bytes data = {raw.data, raw.len};
    int releases = 0;
    vsl_bytes truncated = {raw.data, 3};
    CHECK(api.open_external(ctx, &truncated, dropped, &releases, &doc, &err) == VSL_STATUS_INVALID_DATA);
    CHECK(!doc && !releases && err);
    base.buffer_release(err);
    CHECK(!api.open_external(ctx, &data, dropped, &releases, &doc, NULL));
    CHECK(!api.retain(doc));
    api.release(doc);
    CHECK(!releases && !query(doc, VSL_DOC_VIEW | VSL_DOC_INDEX | VSL_DOC_HASHES));
    vsl_entry_info row;
    uint32_t id;
    CHECK(!api.child_at(doc, 0, 0, &id) && !api.read(doc, id, &row));
    CHECK((uintptr_t)row.name.data >= (uintptr_t)data.data && (uintptr_t)row.name.data < (uintptr_t)data.data + data.size);
    api.release(doc);
    CHECK(releases == 1);
    vsl_free_buf(raw);
    raw = vsl_model_encode_vslb(m, 0);
    vsl_model_destroy(m);
    data.data = raw.data;
    data.size = raw.len;
    vsl_buffer* buffer;
    CHECK(!base.buffer_copy(&data, &buffer));
    vsl_free_buf(raw);
    CHECK(!api.open_view(ctx, buffer, &doc, NULL));
    base.buffer_release(buffer);
    api.context_release(ctx);
    CHECK(!query(doc, VSL_DOC_VIEW));
    api.release(doc);
    return 0;
}
