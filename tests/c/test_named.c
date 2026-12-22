#include <vsl/vsl_named.h>
#include <vsl/vsl_policy.h>
#include <vsl/vsl_delivery.h>
#include <vsl/vsl_workspace.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define S(x) {x, sizeof(x) - 1}

int main(void) {
    vsl_base_api base;
    vsl_document_api docs;
    vsl_snapshot_api snap;
    vsl_workspace_api work;
    vsl_package_api packages;
    vsl_named_api named;
    vsl_shape_api shape;
    vsl_schema_api schema;
    TABLE(base, VSL_MODULE_BASE);
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(snap, VSL_MODULE_SNAPSHOT);
    TABLE(work, VSL_MODULE_WORKSPACE);
    TABLE(packages, VSL_MODULE_PACKAGE);
    TABLE(named, VSL_MODULE_NAMED);
    vsl_policy_api policy;
    TABLE(policy, VSL_MODULE_POLICY);
    TABLE(shape, VSL_MODULE_SHAPE);
    TABLE(schema, VSL_MODULE_SCHEMA);
    vsl_delivery_build_api builder;
    vsl_delivery_api delivery;
    vsl_artifact_api artifacts;
    TABLE(builder, VSL_MODULE_DELIVERY_BUILD);
    TABLE(delivery, VSL_MODULE_DELIVERY);
    TABLE(artifacts, VSL_MODULE_ARTIFACT);
    vsl_artifact* baseline = NULL;
    vsl_buffer* original = NULL;
    vsl_context* ctx;
    CHECK(!docs.context_create(NULL, &ctx));
    const vsl_package_input files[] = {
        {S("main"), S("/app"), VSL_PACKAGE_TEXT}, {S("common"), S("/types"), VSL_PACKAGE_TEXT},
        {S("other"), S("/other"), VSL_PACKAGE_TEXT}, {S("more"), S("/app"), VSL_PACKAGE_TEXT}
    };
    const vsl_string space = S("/app"), type = S("Config");
    char shared[4096] = "using /types\nusing /other\nAmbiguous { Item : Queue }\nT0 { Size = 0 }\n";
    for (int i = 1; i <= 64; ++i) {
        const size_t used = strlen(shared);
        int written = snprintf(shared + used, sizeof shared - used, "T%d { Left : T%d\nRight : T%d }\n", i, i-1, i-1);
        CHECK(written > 0 && (size_t)written < sizeof shared - used);
    }
    const char* sources[] = {
        "using /types\nConfig { Primary : Queue\nBackups : [Queue]\nLabel : /other/Queue }\n"
        "Bad { X : Missing }\nLoop { X : Cycle }\nWrong { X : Value }\n"
        "Service { #[Optional] Extra : Options\nCurrent : Options }\n",
        "Queue { Size = 0\nInfo : Meta }\nMeta { Code = 0 }\nCycle { Other : /app/Loop }\nValue = 1\n"
        "Options { #[Default] Limit = 16 }\n",
        "Queue { Text = \"\" }\n", shared
    };
    vsl_schema* compiled = NULL;
    uint64_t layouts[4], defaults[4];
    for (int n = 0; n < 4; ++n) {
        if (n == 2) sources[1] = "Meta { Code = 5 }\nQueue { Size = 0\nInfo : Meta }\n";
        if (n == 3) sources[1] = "Meta { Code = 5.0 }\nQueue { Size = 0\nInfo : Meta }\n";
        vsl_snapshot* snapshot;
        vsl_workspace* ws;
        vsl_buffer* pack;
        CHECK(!snap.create(NULL, 0, &snapshot));
        CHECK(!work.create(snapshot, &ws));
        snap.release(snapshot);
        vsl_package_input order[4];
        for (size_t i = 0; i < 4; ++i) {
            const vsl_bytes bytes = {(const uint8_t*)sources[i], strlen(sources[i])};
            CHECK(!work.put(ws, &files[i].path, &bytes));
            order[i] = files[n == 1 ? 3 - i : i];
        }
        CHECK(!work.freeze(ws, &snapshot, &pack));
        work.release(ws);
        base.buffer_release(pack);
        vsl_package* pkg;
        CHECK(!packages.create(ctx, snapshot, order, 4, &pkg, NULL));
        vsl_package* data;
        CHECK(!packages.create(ctx, snapshot, files + 2, 1, &data, NULL));
        vsl_buffer* bytes;
        vsl_artifact* artifact;
        vsl_delivery_info meta;
        snap.release(snapshot);
        vsl_named_diagnostic diag;
        vsl_schema* spec;
        if (!n) {
            const vsl_string service = S("Service"), source = S("Config { Current {} }\n"), limit = S("/Config/Current/Limit");
            CHECK(!policy.compile_named(ctx, pkg, &space, &service, &spec, &diag));
            vsl_document *input, *result;
            vsl_entry_id root;
            vsl_entry_info entry;
            CHECK(!docs.parse(ctx, &source, &input, NULL) && !docs.child_at(input, 0, 0, &root));
            CHECK(!policy.apply(ctx, spec, &service, input, root, &result));
            CHECK(!docs.find(result, &limit, &root) && !docs.read(result, root, &entry) && entry.int_value == 16);
            docs.release(input);
            docs.release(result);
            schema.release(spec);
            const vsl_string deep = S("T63"), too_deep = S("T64");
            CHECK(!named.compile(ctx, pkg, &space, &deep, &spec, NULL));
            schema.release(spec);
            CHECK(!builder.build(ctx, data, pkg, &space, &deep, &bytes, NULL));
            CHECK(!artifacts.open(ctx, bytes, &artifact));
            base.buffer_release(bytes);
            CHECK(!delivery.info(artifact, &meta) && meta.declaration_count == 64);
            artifacts.release(artifact);
            CHECK(named.compile(ctx, pkg, &space, &too_deep, &spec, NULL) == VSL_STATUS_RANGE && !spec);
            const struct { vsl_string name; vsl_status status; size_t index; } errors[] = {
                {S("Bad"), VSL_STATUS_NOT_FOUND, 0}, {S("Loop"), VSL_STATUS_CONFLICT, 1},
                {S("Wrong"), VSL_STATUS_INVALID_DATA, 0}, {S("Ambiguous"), VSL_STATUS_CONFLICT, 3}
            };
            for (size_t i = 0; i < sizeof errors / sizeof *errors; ++i) {
                vsl_status s = named.compile(ctx, pkg, &space, &errors[i].name, &spec, &diag);
                CHECK(s == errors[i].status && !spec && diag.source.input_index == errors[i].index && diag.source.entry);
                CHECK(builder.build(ctx, data, pkg, &space, &errors[i].name, &bytes, &diag) == s && !bytes);
                CHECK(diag.source.input_index == errors[i].index && diag.source.entry);
            }
        }
        CHECK(!named.compile(ctx, pkg, &space, &type, &spec, &diag));
        CHECK(diag.source.input_index == SIZE_MAX && !diag.source.entry);
        CHECK(!builder.build(ctx, data, pkg, &space, &type, &bytes, &diag));
        packages.release(data);
        packages.release(pkg);
        CHECK(!schema.hashes(spec, layouts + n, defaults + n));
        CHECK(!artifacts.open(ctx, bytes, &artifact));
        CHECK(!delivery.info(artifact, &meta) && meta.declaration_count == 4);
        CHECK(meta.layout_hash == layouts[n] && meta.defaults_hash == defaults[n]);
        if (!n) {
            baseline = artifact;
            original = bytes;
        } else {
            if (n == 1) {
                vsl_bytes x, y;
                CHECK(!base.buffer_view(original, &x) && !base.buffer_view(bytes, &y));
                CHECK(x.size == y.size && !memcmp(x.data, y.data, x.size));
            }
            CHECK(artifacts.compatible(baseline, artifact) == (n == 3 ? VSL_STATUS_CONFLICT : VSL_STATUS_OK));
            artifacts.release(artifact);
            base.buffer_release(bytes);
        }
        if (!n) compiled = spec;
        else schema.release(spec);
    }
    artifacts.release(baseline);
    base.buffer_release(original);
    CHECK(layouts[0] == layouts[1] && defaults[0] == defaults[1]);
    CHECK(layouts[0] == layouts[2] && defaults[0] != defaults[2] && layouts[2] != layouts[3]);
    const vsl_string path[] = {S("Backups"), S("*"), S("Info"), S("Code")};
    vsl_shape_info info;
    CHECK(!shape.describe(compiled, &type, path, 2, &info) && info.field_count == 2);
    CHECK(!shape.describe(compiled, &type, path, 4, &info) && info.value_kind == VSL_VALUE_INT);
    const vsl_string text = S("Current { Primary { Size = 3\nInfo { Code = 1 } }\nLabel { Text = \"a\" }\n"
                              "Backups = [{ Size = 4\nInfo { Code = 2 } }, { Size = 2.5\nInfo { Code = 3 } }] }\n");
    vsl_document* doc;
    vsl_entry_id id;
    CHECK(!docs.parse(ctx, &text, &doc, NULL));
    docs.context_release(ctx);
    CHECK(!docs.child_at(doc, 0, 0, &id));
    vsl_schema_report* report;
    CHECK(!schema.check(compiled, &type, doc, id, 0, &report));
    docs.release(doc);
    schema.release(compiled);
    size_t count;
    vsl_schema_issue issue;
    CHECK(!schema.count(report, &count) && count == 1 && !schema.at(report, 0, &issue));
    CHECK(issue.code == VSL_SCHEMA_WRONG_KIND && issue.field.size == 15 && !memcmp(issue.field.data, "/Backups/1/Size", 15));
    schema.report_release(report);
    return 0;
}
