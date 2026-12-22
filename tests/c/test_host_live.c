#include <vsl/vsl_host.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define STR(x) {x, sizeof(x) - 1}

int main(void) {
    vsl_document_api docs;
    vsl_host_api host;
    vsl_live_api live;
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(host, VSL_MODULE_HOST);
    TABLE(live, VSL_MODULE_LIVE);
    vsl_context* ctx;
    CHECK(!docs.context_create(NULL, &ctx));
    const vsl_string texts[] = {
        STR("HP = 1\nName = \"base\"\nSpeed = 1.0\n"), STR("HP = 3\nName = 1\nSpeed = 2.0\n"),
        STR("HP = 4\nName = \"lost\"\n"), STR("Speed = 1.0\nName = \"next\"\nHP = 1\n"),
        STR("HP = 9\nSpeed = 2.0\nName = \"base\"\n"), STR("Other = 5\nHP = 9\nSpeed = 2.0\nName = \"base\"\n")
    };
    vsl_document* d[6];
    for (size_t i = 0; i < 6; ++i) CHECK(!docs.parse(ctx, &texts[i], &d[i], NULL));
    docs.context_release(ctx);
    char hp[] = "/HP";
    vsl_host_field fields[] = {{99, STR(hp), VSL_VALUE_INT}, {0, STR("/Name"), VSL_VALUE_STRING},
                               {UINT64_MAX, STR("/Speed"), VSL_VALUE_FLOAT}};
    size_t bad, n;
    vsl_bound *start, *a, *b, *tmp;
    fields[1].slot = 99;
    CHECK(host.bind(d[0], fields, 3, &start, &bad) == VSL_STATUS_CONFLICT && !start && bad == 1);
    fields[1].slot = 0;
    CHECK(!host.bind(d[0], fields, 3, &start, &bad) && bad == SIZE_MAX);
    hp[1] = 'Z';
    vsl_channel* c;
    vsl_subscription *fast, *slow;
    CHECK(!live.create(start, &c));
    host.release(start);
    CHECK(!live.subscribe(c, &fast) && !live.subscribe(c, &slow));
    uint64_t gen, slot;
    CHECK(!live.poll(fast, &gen, &a) && gen == 1);
    CHECK(!host.changes(a, &n) && n == 3);
    CHECK(!live.poll(slow, &gen, &tmp) && gen == 1);
    host.release(tmp);
    CHECK(live.update(c, 1, d[1], &gen, &bad) == VSL_STATUS_TYPE && gen == 1 && bad == 1);
    CHECK(live.update(c, 1, d[2], &gen, &bad) == VSL_STATUS_NOT_FOUND && gen == 1 && bad == 2);
    CHECK(live.poll(fast, &gen, &tmp) == VSL_STATUS_NOT_FOUND && gen == 1 && !tmp);
    CHECK(!live.update(c, 1, d[3], &gen, &bad) && gen == 2 && bad == SIZE_MAX);
    CHECK(live.update(c, 1, d[4], &gen, NULL) == VSL_STATUS_CONFLICT && gen == 2);
    CHECK(!live.poll(fast, &gen, &b) && gen == 2);
    CHECK(!host.changes(b, &n) && n == 1 && !host.changed_at(b, 0, &slot) && slot == 0);
    CHECK(!live.update(c, 2, d[4], &gen, NULL) && gen == 3);
    CHECK(!live.poll(slow, &gen, &tmp) && gen == 3);
    CHECK(!host.changes(tmp, &n) && n == 2);
    CHECK(!host.changed_at(tmp, 0, &slot) && slot == 99);
    CHECK(!host.changed_at(tmp, 1, &slot) && slot == UINT64_MAX);
    CHECK(host.changed_at(tmp, 2, &slot) == VSL_STATUS_RANGE);
    host.release(tmp);
    CHECK(!live.update(c, 3, d[5], &gen, NULL) && gen == 4);
    for (size_t i = 0; i < 6; ++i) docs.release(d[i]);
    live.release(c);
    CHECK(!live.poll(slow, &gen, &tmp) && gen == 4 && !host.changes(tmp, &n) && n == 0);
    live.unsubscribe(fast);
    live.unsubscribe(slow);
    vsl_entry_info v;
    CHECK(!host.read(a, 99, &v) && v.int_value == 1);
    CHECK(!host.read(b, 0, &v) && v.string_value.size == 4 && !memcmp(v.string_value.data, "next", 4));
    CHECK(!host.read(tmp, UINT64_MAX, &v) && v.float_value == 2.0);
    CHECK(host.read(a, 18, &v) == VSL_STATUS_NOT_FOUND);
    vsl_document* old;
    CHECK(!host.document(a, &old));
    host.release(a);
    host.release(b);
    host.release(tmp);
    vsl_document_info info;
    CHECK(!docs.info(old, &info) && info.root_count == 3);
    docs.release(old);
    return 0;
}
