#include <vsl/vsl_artifact.h>
#include <vsl/vsl_package.h>
#include <vsl/vsl_schema.h>
#include <vsl/vsl_workspace.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define TEXT(s) {s, sizeof(s) - 1}
#define PACKAGE "package /app\n"
#define PLAYER PACKAGE "Player { HP = 42 }\n"
#define ALIAS PACKAGE "Active = Player\n"

static vsl_base_api base;
static vsl_document_api docs;
static vsl_snapshot_api snapshots;
static vsl_workspace_api work;
static vsl_package_api packages;
static vsl_artifact_api artifacts;
static vsl_artifact_build_api builder;
static vsl_context* ctx;

static int same(vsl_string x, const char* s) {
    return x.size == strlen(s) && !memcmp(x.data, s, x.size);
}

static int build(const char* player, const char* alias, int reverse, vsl_status expected, vsl_buffer** out) {
    vsl_package_input inputs[] = {
        {TEXT("player.vsl"), TEXT("/app"), VSL_PACKAGE_TEXT},
        {TEXT("active.vsl"), TEXT("/app"), VSL_PACKAGE_TEXT}
    };
    const char* values[] = {player, alias};
    vsl_workspace* ws;
    vsl_snapshot* snap;
    vsl_buffer* overlay;
    CHECK(!snapshots.create(NULL, 0, &snap));
    CHECK(!work.create(snap, &ws));
    snapshots.release(snap);
    for (size_t i = 0; i < 2; ++i) {
        const vsl_bytes bytes = {(const uint8_t*)values[i], strlen(values[i])};
        CHECK(!work.put(ws, &inputs[i].path, &bytes));
    }
    CHECK(!work.freeze(ws, &snap, &overlay));
    work.release(ws);
    base.buffer_release(overlay);
    if (reverse) {
        vsl_package_input tmp = inputs[0];
        inputs[0] = inputs[1];
        inputs[1] = tmp;
    }
    vsl_package* pkg;
    CHECK(!packages.create(ctx, snap, inputs, 2, &pkg, NULL));
    snapshots.release(snap);
    CHECK(builder.build(ctx, pkg, out) == expected);
    packages.release(pkg);
    CHECK((*out != NULL) == (expected == VSL_STATUS_OK));
    return 0;
}

static int compatibility(vsl_artifact* baseline, const char* player, const char* alias, vsl_status expected) {
    vsl_buffer* bytes;
    vsl_artifact* candidate;
    CHECK(!build(player, alias, 0, VSL_STATUS_OK, &bytes));
    CHECK(!artifacts.open(ctx, bytes, &candidate));
    base.buffer_release(bytes);
    CHECK(artifacts.compatible(baseline, candidate) == expected);
    artifacts.release(candidate);
    return 0;
}

static int reject(const uint8_t* data, size_t n) {
    vsl_bytes source = {data, n};
    vsl_buffer* copy;
    vsl_artifact* invalid = NULL;
    CHECK(!base.buffer_copy(&source, &copy));
    CHECK(artifacts.open(ctx, copy, &invalid) == VSL_STATUS_INVALID_DATA && !invalid);
    base.buffer_release(copy);
    return 0;
}

static int validate_delivery(void) {
    vsl_schema_api schema;
    vsl_shape_api shape;
    TABLE(schema, VSL_MODULE_SCHEMA);
    TABLE(shape, VSL_MODULE_SHAPE);
    vsl_buffer* bytes;
    CHECK(!build(PACKAGE "Player { Items = [{ HP = 4 }, { HP = 1.5 }] }\n",
                 PACKAGE "Actor { Items = [{ HP = 0 }] }\n", 0, VSL_STATUS_OK, &bytes));
    vsl_artifact* artifact;
    CHECK(!artifacts.open(ctx, bytes, &artifact));
    base.buffer_release(bytes);
    const vsl_string proto = TEXT("active.vsl"), data = TEXT("player.vsl"), type = TEXT("Actor");
    vsl_document *p, *d;
    CHECK(!artifacts.find(artifact, &proto, &p) && !artifacts.find(artifact, &data, &d));
    artifacts.release(artifact);
    vsl_schema* compiled;
    CHECK(!shape.compile(ctx, p, &compiled));
    docs.release(p);
    vsl_entry_id root;
    vsl_schema_report* report;
    CHECK(!docs.child_at(d, 0, 0, &root) && !schema.check(compiled, &type, d, root, 0, &report));
    docs.release(d);
    schema.release(compiled);
    size_t count;
    vsl_schema_issue issue;
    CHECK(!schema.count(report, &count) && count == 1 && !schema.at(report, 0, &issue));
    CHECK(issue.code == VSL_SCHEMA_WRONG_KIND && same(issue.field, "/Items/1/HP"));
    schema.report_release(report);
    return 0;
}

int main(int argc, char** argv) {
    TABLE(base, VSL_MODULE_BASE);
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(snapshots, VSL_MODULE_SNAPSHOT);
    TABLE(work, VSL_MODULE_WORKSPACE);
    TABLE(packages, VSL_MODULE_PACKAGE);
    TABLE(artifacts, VSL_MODULE_ARTIFACT);
    TABLE(builder, VSL_MODULE_ARTIFACT_BUILD);
    CHECK(!docs.context_create(NULL, &ctx));
    CHECK(!validate_delivery());
    vsl_buffer *first, *second;
    CHECK(!build(PLAYER, ALIAS, 0, VSL_STATUS_OK, &first));
    CHECK(!build(PLAYER, ALIAS, 1, VSL_STATUS_OK, &second));
    vsl_bytes x, y;
    CHECK(!base.buffer_view(first, &x) && !base.buffer_view(second, &y));
    CHECK(x.size > 1 && x.size == y.size && !memcmp(x.data, y.data, x.size));
    base.buffer_release(second);
    CHECK(!reject(x.data, 1) && !reject(x.data, x.size - 1));
    uint8_t* corrupt = malloc(x.size);
    CHECK(corrupt);
    memcpy(corrupt, x.data, x.size);
    corrupt[x.size - 1] ^= 1;
    CHECK(!reject(corrupt, x.size));
    free(corrupt);
    if (argc == 2) {
        vsl_buffer* delivery;
        CHECK(!build(PACKAGE "Player { HP = 42\nRows = [{ Size = 3 }, { Size = 5 }] }\n",
                     PACKAGE "Settings { HP = 0\nRows = [{ #[Range{ min = 1 }] Size = 1\n#[Default] Limit = 8 }] }\n",
                     0, VSL_STATUS_OK, &delivery));
        vsl_bytes data;
        CHECK(!base.buffer_view(delivery, &data));
        FILE* f = fopen(argv[1], "wb");
        CHECK(f && fwrite(data.data, 1, data.size, f) == data.size && !fclose(f));
        base.buffer_release(delivery);
    }
    vsl_artifact* baseline;
    CHECK(!artifacts.open(ctx, first, &baseline));
    base.buffer_release(first);
    vsl_buffer* invalid = NULL;
    CHECK(!build(PLAYER, PACKAGE "Active = Absent\n", 0, VSL_STATUS_NOT_FOUND, &invalid));
    CHECK(!compatibility(baseline, PACKAGE "Player { HP = 99\nMP = 5 }\n", ALIAS, VSL_STATUS_OK));
    CHECK(!compatibility(baseline, ALIAS, PLAYER, VSL_STATUS_OK));
    CHECK(!compatibility(baseline, "Player { HP = 12 }\n", "Active = Player\n", VSL_STATUS_OK));
    CHECK(!compatibility(baseline, PACKAGE "Player { HP: Float = 42 }\n", ALIAS, VSL_STATUS_CONFLICT));
    CHECK(!compatibility(baseline, PACKAGE "Player { HP = [42] }\n", ALIAS, VSL_STATUS_CONFLICT));
    CHECK(!compatibility(baseline, PACKAGE "Player { MP = 5 }\n", ALIAS, VSL_STATUS_CONFLICT));
    CHECK(!compatibility(baseline, PACKAGE "Player { HP = 42.5 }\n", ALIAS, VSL_STATUS_CONFLICT));
    size_t n;
    CHECK(!artifacts.count(baseline, &n) && n == 2);
    const vsl_context_options limits = {sizeof limits, 0, 1, 1};
    vsl_context* small;
    CHECK(!docs.context_create(&limits, &small));
    CHECK(!build(PLAYER, ALIAS, 0, VSL_STATUS_OK, &second));
    vsl_artifact* too_large;
    CHECK(artifacts.open(small, second, &too_large) == VSL_STATUS_RANGE && !too_large);
    docs.context_release(small);
    base.buffer_release(second);
    vsl_artifact_entry entry;
    vsl_document* doc;
    CHECK(!artifacts.at(baseline, 0, &entry, &doc));
    CHECK(same(entry.path, "active.vsl") && same(entry.package_name, "/app"));
    docs.release(doc);
    CHECK(artifacts.at(baseline, 2, &entry, &doc) == VSL_STATUS_RANGE && !doc);
    const vsl_string missing = TEXT("missing.vsl");
    CHECK(artifacts.find(baseline, &missing, &doc) == VSL_STATUS_NOT_FOUND && !doc);
    CHECK(!artifacts.at(baseline, 1, &entry, &doc) && same(entry.path, "player.vsl"));
    artifacts.release(baseline);
    docs.context_release(ctx);
    const vsl_string hp = TEXT("/app/Player/HP");
    vsl_entry_id id;
    vsl_entry_info info;
    CHECK(!docs.find(doc, &hp, &id) && !docs.read(doc, id, &info));
    CHECK(info.value_kind == VSL_VALUE_INT && info.int_value == 42);
    docs.release(doc);
    return 0;
}
