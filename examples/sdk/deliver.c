#include <vsl/vsl_artifact.h>
#include <vsl/vsl_package.h>
#include <vsl/vsl_workspace.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define TEXT(literal) {literal, sizeof(literal) - 1}
#define LOAD(table, id) do { \
    vsl_status s = vsl_get_api(VSL_API_MAJOR, id, sizeof(table), &(table)); \
    if (s != VSL_STATUS_OK) { \
        fprintf(stderr, "%s: status %d\n", #id, (int)s); \
        return EXIT_FAILURE; \
    } \
} while (0)
#define TRY(call) do { \
    vsl_status s = (call); \
    if (s != VSL_STATUS_OK) { \
        fprintf(stderr, "%s: %s\n", #call, base.status_name(s)); \
        goto cleanup; \
    } \
} while (0)

int main(void) {
    vsl_base_api base;
    vsl_document_api docs;
    vsl_snapshot_api snapshots;
    vsl_workspace_api work;
    vsl_package_api packages;
    vsl_artifact_build_api builder;
    vsl_artifact_api artifacts;
    LOAD(base, VSL_MODULE_BASE);
    LOAD(docs, VSL_MODULE_DOCUMENT);
    LOAD(snapshots, VSL_MODULE_SNAPSHOT);
    LOAD(work, VSL_MODULE_WORKSPACE);
    LOAD(packages, VSL_MODULE_PACKAGE);
    LOAD(builder, VSL_MODULE_ARTIFACT_BUILD);
    LOAD(artifacts, VSL_MODULE_ARTIFACT);

    const vsl_package_input inputs[] = {
        {TEXT("settings.vsl"), TEXT("/config"), VSL_PACKAGE_TEXT},
        {TEXT("active.vsl"), TEXT("/config"), VSL_PACKAGE_TEXT}
    };
    const char settings[] = "package /config\nSettings { RefreshMs = 250 }\n";
    const char active[] = "package /config\nActive = Settings\n";
    const vsl_bytes defaults = {(const uint8_t*)settings, sizeof settings - 1};
    const vsl_bytes selection = {(const uint8_t*)active, sizeof active - 1};
    const vsl_string address = TEXT("/config/Settings/RefreshMs");

    int result = EXIT_FAILURE;
    vsl_context* ctx = NULL;
    vsl_snapshot *empty = NULL, *frozen = NULL;
    vsl_workspace* ws = NULL;
    vsl_package* package = NULL;
    vsl_buffer *overlay = NULL, *bytes = NULL;
    vsl_artifact* artifact = NULL;
    vsl_document* doc = NULL;
    vsl_entry_id id;
    vsl_entry_info field;
    size_t count;
    TRY(docs.context_create(NULL, &ctx));
    TRY(snapshots.create(NULL, 0, &empty));
    TRY(work.create(empty, &ws));
    TRY(work.put(ws, &inputs[0].path, &defaults));
    TRY(work.put(ws, &inputs[1].path, &selection));
    TRY(work.freeze(ws, &frozen, &overlay));
    TRY(packages.create(ctx, frozen, inputs, 2, &package, NULL));
    TRY(builder.build(ctx, package, &bytes));

    TRY(artifacts.open(ctx, bytes, &artifact));
    TRY(artifacts.count(artifact, &count));
    TRY(artifacts.find(artifact, &inputs[0].path, &doc));
    TRY(docs.find(doc, &address, &id));
    TRY(docs.read(doc, id, &field));
    if (count != 2 || field.value_kind != VSL_VALUE_INT || field.int_value != 250) {
        fputs("Unexpected configuration\n", stderr);
        goto cleanup;
    }
    printf("documents=%zu RefreshMs=%" PRId64 "\n", count, field.int_value);
    result = EXIT_SUCCESS;

cleanup:
    if (doc) docs.release(doc);
    if (artifact) artifacts.release(artifact);
    if (bytes) base.buffer_release(bytes);
    if (package) packages.release(package);
    if (overlay) base.buffer_release(overlay);
    if (frozen) snapshots.release(frozen);
    if (ws) work.release(ws);
    if (empty) snapshots.release(empty);
    if (ctx) docs.context_release(ctx);
    return result;
}
