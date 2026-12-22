#include <vsl/vsl_artifact.h>
#include <vsl/vsl_host.h>
#include <vsl/vsl_policy.h>
#include <vsl/vsl_delivery.h>
#include <vsl/vsl_repository.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define TEXT(s) {s, sizeof(s) - 1}

int main(int argc, char** argv) {
    vsl_base_api base;
    vsl_document_api docs;
    vsl_artifact_api artifacts;
    vsl_artifact_build_api builder;
    vsl_repository_api repo;
    TABLE(base, VSL_MODULE_BASE);
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(artifacts, VSL_MODULE_ARTIFACT);
    CHECK(vsl_get_api(VSL_API_MAJOR, VSL_MODULE_ARTIFACT_BUILD, sizeof builder, &builder) == VSL_STATUS_UNSUPPORTED);
    CHECK(vsl_get_api(VSL_API_MAJOR, VSL_MODULE_REPOSITORY, sizeof repo, &repo) == VSL_STATUS_UNSUPPORTED);
    CHECK(argc == 2);
    FILE* f = fopen(argv[1], "rb");
    CHECK(f && !fseek(f, 0, SEEK_END));
    long length = ftell(f);
    CHECK(length > 0 && !fseek(f, 0, SEEK_SET));
    uint8_t* data = malloc((size_t)length);
    const vsl_bytes input = {data, (size_t)length};
    CHECK(data && fread(data, 1, input.size, f) == input.size && !fclose(f));
    vsl_buffer* bytes;
    CHECK(!base.buffer_copy(&input, &bytes));
    free(data);
    vsl_context* ctx;
    vsl_artifact* artifact;
    CHECK(!docs.context_create(NULL, &ctx));
    CHECK(!artifacts.open(ctx, bytes, &artifact));
    vsl_delivery_api delivery;
    vsl_delivery_info meta;
    vsl_schema* absent;
    TABLE(delivery, VSL_MODULE_DELIVERY);
    CHECK(delivery.info(artifact, &meta) == VSL_STATUS_NOT_FOUND && !meta.declaration_count);
    CHECK(delivery.schema(artifact, &absent) == VSL_STATUS_NOT_FOUND && !absent);
    vsl_document* initial;
    const vsl_string text = TEXT("package /app\nPlayer { HP = 1 }\n");
    CHECK(!docs.parse(ctx, &text, &initial, NULL));
    base.buffer_release(bytes);
    const vsl_string prototype = TEXT("active.vsl"), type = TEXT("Settings");
    vsl_document* proto;
    CHECK(!artifacts.find(artifact, &prototype, &proto));
    const vsl_string path = TEXT("player.vsl"), hp = TEXT("/app/Player/HP");
    vsl_document* doc;
    CHECK(!artifacts.find(artifact, &path, &doc));
    artifacts.release(artifact);
    vsl_schema_api schema;
    vsl_shape_api shape;
    vsl_policy_api policy;
    TABLE(schema, VSL_MODULE_SCHEMA);
    TABLE(shape, VSL_MODULE_SHAPE);
    TABLE(policy, VSL_MODULE_POLICY);
    vsl_schema *plain, *spec;
    CHECK(policy.compile_named(ctx, NULL, NULL, NULL, &spec, NULL) == VSL_STATUS_UNSUPPORTED && !spec);
    CHECK(!shape.compile(ctx, proto, &plain) && !policy.compile(ctx, proto, &spec));
    docs.release(proto);
    vsl_entry_id root;
    vsl_schema_report* report;
    size_t count;
    CHECK(!docs.child_at(doc, 0, 0, &root));
    CHECK(!schema.check(plain, &type, doc, root, 0, &report));
    CHECK(!schema.count(report, &count) && count == 2);
    schema.report_release(report);
    schema.release(plain);
    CHECK(!schema.check(spec, &type, doc, root, 0, &report));
    CHECK(!schema.count(report, &count) && !count);
    schema.report_release(report);
    vsl_document* filled;
    CHECK(!policy.apply(ctx, spec, &type, doc, root, &filled));
    const vsl_string invalid = TEXT("Test { HP = 0\nRows = [{ Size = 0 }] }\n");
    vsl_document* bad;
    CHECK(!docs.parse(ctx, &invalid, &bad, NULL) && !docs.child_at(bad, 0, 0, &root));
    CHECK(!schema.check(spec, &type, bad, root, 0, &report));
    schema.release(spec);
    docs.release(bad);
    docs.context_release(ctx);
    vsl_schema_issue issue;
    CHECK(!schema.at(report, 0, &issue) && issue.code == VSL_SCHEMA_OUT_OF_RANGE);
    schema.report_release(report);
    vsl_document_info info;
    CHECK(!docs.info(doc, &info) && (info.flags & VSL_DOC_VIEW) && (info.flags & VSL_DOC_INDEX));
    vsl_entry_id id;
    vsl_entry_info value;
    CHECK(!docs.find(doc, &hp, &id) && !docs.read(doc, id, &value));
    CHECK(value.value_kind == VSL_VALUE_INT && value.int_value == 42);
    vsl_host_api host;
    vsl_live_api live;
    TABLE(host, VSL_MODULE_HOST);
    TABLE(live, VSL_MODULE_LIVE);
    vsl_host_field field = {7, hp, VSL_VALUE_INT};
    vsl_bound *bound, *frame;
    const vsl_host_field tree[] = {{2, TEXT("/app/Player/Rows"), VSL_HOST_LIST},
                                   {3, TEXT("/app/Player/Rows/#1/Limit"), VSL_VALUE_INT}};
    CHECK(!host.bind(filled, tree, 2, &bound, NULL));
    docs.release(filled);
    CHECK(!host.read(bound, 2, &value) && value.child_count == 2);
    CHECK(!host.read(bound, 3, &value) && value.int_value == 8);
    host.release(bound);
    vsl_channel* channel;
    vsl_subscription* sub;
    uint64_t gen;
    CHECK(!host.bind(initial, &field, 1, &bound, NULL));
    docs.release(initial);
    CHECK(!live.create(bound, &channel) && !live.subscribe(channel, &sub));
    host.release(bound);
    CHECK(!live.poll(sub, &gen, &bound) && gen == 1);
    CHECK(!live.update(channel, 1, doc, &gen, NULL) && gen == 2);
    docs.release(doc);
    CHECK(!live.poll(sub, &gen, &frame));
    live.unsubscribe(sub);
    live.release(channel);
    CHECK(!host.read(bound, 7, &value) && value.int_value == 1);
    CHECK(!host.read(frame, 7, &value) && value.int_value == 42);
    host.release(frame);
    host.release(bound);
    return 0;
}
