#include <vsl/vsl_edit.h>
#include <vsl/vsl_host.h>
#include <vsl/vsl_temporal.h>
#include <vsl/vsl_workspace.h>
#include <stdio.h>
#include <string.h>

void fail_nth(size_t n);
int stop_failure(void);
size_t allocated_bytes(void);

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s (allocation %zu, status %d)\n", __LINE__, #x, n, (int)s); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define STR(x) {x, sizeof(x) - 1}

static void VSL_CALL drop(void* user) { ++*(int*)user; }

static int history_contract(vsl_context* ctx) {
    size_t n = 0;
    vsl_status s = 0;
    vsl_base_api base;
    vsl_snapshot_api snaps;
    vsl_workspace_api work;
    vsl_package_api packages;
    vsl_temporal_api history;
    TABLE(base, VSL_MODULE_BASE);
    TABLE(snaps, VSL_MODULE_SNAPSHOT);
    TABLE(work, VSL_MODULE_WORKSPACE);
    TABLE(packages, VSL_MODULE_PACKAGE);
    TABLE(history, VSL_MODULE_TEMPORAL);
    vsl_snapshot* snap;
    vsl_workspace* ws;
    vsl_buffer* pack;
    vsl_package* pkg;
    const vsl_package_input input = {STR("a.vsl"), STR("/app"), VSL_PACKAGE_TEXT};
    const vsl_bytes data = {(const uint8_t*)"X = 1\n", 6};
    CHECK(!snaps.create(NULL, 0, &snap));
    CHECK(!work.create(snap, &ws));
    snaps.release(snap);
    CHECK(!work.put(ws, &input.path, &data));
    CHECK(!work.freeze(ws, &snap, &pack));
    work.release(ws);
    base.buffer_release(pack);
    CHECK(!packages.create(ctx, snap, &input, 1, &pkg, NULL));
    snaps.release(snap);
    vsl_history* h;
    const vsl_bytes root = {(const uint8_t*)"root", 4};
    uint32_t k = 0;
    const vsl_bytes child = {(const uint8_t*)&k, sizeof k};
    vsl_bytes key;
    CHECK(!history.create(&h) && !history.ingest(h, &root, NULL, 0, pkg, NULL));
    for (n = 1; n <= 4096; ++n) {
        fail_nth(n);
        s = history.ingest(h, &child, &root, 1, pkg, NULL);
        if (!stop_failure()) break;
        CHECK(s == VSL_STATUS_NO_MEMORY);
        CHECK(history.relative(h, &root, VSL_HISTORY_CHILDREN, 0, &key) == VSL_STATUS_RANGE);
    }
    CHECK(n > 1 && n <= 4096 && !s);
    size_t first = 0;
    fail_nth(0);
    for (k = 1; k <= 4096; ++k) {
        CHECK(!history.ingest(h, &child, &root, 1, pkg, NULL));
        CHECK(!history.relative(h, &root, VSL_HISTORY_CHILDREN, k, &key));
        CHECK(key.size == sizeof k && !memcmp(key.data, &k, sizeof k));
        if (k == 1024) first = allocated_bytes();
    }
    size_t total = allocated_bytes();
    printf("fanout allocated bytes: 1024=%zu 4096=%zu\n", first, total);
    history.release(h);
    packages.release(pkg);
    CHECK(first && total <= first * 6);
    return 0;
}

int main(void) {
    size_t n = 0;
    vsl_status s = 0;
    vsl_document_api docs;
    vsl_base_api base;
    vsl_codec_api codec;
    vsl_host_api host;
    TABLE(base, VSL_MODULE_BASE);
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(codec, VSL_MODULE_CODEC);
    TABLE(host, VSL_MODULE_HOST);
    vsl_context* ctx;
    CHECK(!docs.context_create(NULL, &ctx));
    const vsl_string text = STR("Actor { HP = 42\nName = \"example\" }\n");
    vsl_document *doc = NULL, *view = NULL;
    for (n = 1; n <= 4096; ++n) {
        fail_nth(n);
        s = docs.parse(ctx, &text, &doc, NULL);
        if (!stop_failure()) break;
        CHECK(s == VSL_STATUS_NO_MEMORY && !doc);
    }
    CHECK(n > 1 && n <= 4096 && !s && doc);
    vsl_buffer* encoded;
    CHECK(!codec.encode(doc, VSL_ENCODE_SORTED_INDEX, &encoded));
    vsl_bytes bytes;
    CHECK(!base.buffer_view(encoded, &bytes));
    int drops = 0;
    for (n = 1; n <= 4096; ++n) {
        fail_nth(n);
        s = docs.open_external(ctx, &bytes, drop, &drops, &view, NULL);
        if (!stop_failure()) break;
        CHECK(s == VSL_STATUS_NO_MEMORY && !view && !drops);
    }
    CHECK(n > 1 && n <= 4096 && !s && view && !drops);
    const vsl_host_field field = {9, STR("/Actor/HP"), VSL_VALUE_INT};
    vsl_bound* frame = NULL;
    for (n = 1; n <= 4096; ++n) {
        fail_nth(n);
        s = host.bind(view, &field, 1, &frame, NULL);
        if (!stop_failure()) break;
        CHECK(s == VSL_STATUS_NO_MEMORY && !frame && !drops);
    }
    CHECK(n > 1 && n <= 4096 && !s && frame);
    docs.release(view);
    CHECK(!drops);
    host.release(frame);
    CHECK(drops == 1);
    base.buffer_release(encoded);
    docs.release(doc);
    CHECK(!history_contract(ctx));
    docs.context_release(ctx);
    return 0;
}
