#include <vsl/vsl_delivery.h>
#include <vsl/vsl_workspace.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define S(x) {x, sizeof(x) - 1}
#define TRY(call) do { status = (call); if (status) { fprintf(stderr, "%s: %u\n", #call, (unsigned)status); goto cleanup; } } while (0)
#define LOAD(table, id) TRY(vsl_get_api(VSL_API_MAJOR, id, sizeof table, &table))

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const vsl_package_input files[] = {
        {S("settings.vsl"), S("/app"), VSL_PACKAGE_TEXT},
        {S("service.vsl"), S("/contracts"), VSL_PACKAGE_TEXT},
        {S("queue.vsl"), S("/common"), VSL_PACKAGE_TEXT},
        {S("limit.vsl"), S("/common"), VSL_PACKAGE_TEXT},
        {S("label.vsl"), S("/labels"), VSL_PACKAGE_TEXT}
    };
    const char* sources[] = {
        "Config { Primary { Budget {} }\nBackups = [{ Budget { Limit = 20 } }, { Budget {} }]\nLabel {} }\n",
        "using /common\nService { Primary : Queue\nBackups : [Queue]\nLabel : /labels/Queue }\n",
        "Queue { Budget : Capacity\n#[Optional] Note = \"\" }\nUnused { Value = \"not-for-delivery\" }\n",
        "Capacity { #[Default, Range{ min = 1, max = 64 }] Limit = 16 }\n",
        "Queue { #[Default] Name = \"local\" }\n"
    };
    const vsl_string space = S("/contracts"), type = S("Service");
    vsl_base_api base;
    vsl_document_api docs;
    vsl_workspace_api work;
    vsl_snapshot_api snapshots;
    vsl_package_api packages;
    vsl_delivery_build_api delivery;
    vsl_context* ctx = NULL;
    vsl_workspace* ws = NULL;
    vsl_snapshot *empty = NULL, *snapshot = NULL;
    vsl_package *data = NULL, *types = NULL;
    vsl_buffer *overlay = NULL, *output = NULL;
    vsl_named_diagnostic diag;
    vsl_bytes bytes;
    vsl_status status;
    LOAD(base, VSL_MODULE_BASE);
    LOAD(docs, VSL_MODULE_DOCUMENT);
    LOAD(work, VSL_MODULE_WORKSPACE);
    LOAD(snapshots, VSL_MODULE_SNAPSHOT);
    LOAD(packages, VSL_MODULE_PACKAGE);
    LOAD(delivery, VSL_MODULE_DELIVERY_BUILD);
    TRY(docs.context_create(NULL, &ctx));
    TRY(snapshots.create(NULL, 0, &empty));
    TRY(work.create(empty, &ws));
    for (size_t i = 0; i < sizeof files / sizeof *files; ++i) {
        const vsl_bytes source = {(const uint8_t*)sources[i], strlen(sources[i])};
        TRY(work.put(ws, &files[i].path, &source));
    }
    TRY(work.freeze(ws, &snapshot, &overlay));
    TRY(packages.create(ctx, snapshot, files, 1, &data, NULL));
    TRY(packages.create(ctx, snapshot, files + 1, 4, &types, NULL));
    TRY(delivery.build(ctx, data, types, &space, &type, &output, &diag));
    TRY(base.buffer_view(output, &bytes));
    FILE* file = fopen(argv[1], "wb");
    if (!file) status = VSL_STATUS_INVALID_DATA;
    else {
        size_t written = fwrite(bytes.data, 1, bytes.size, file);
        if (fclose(file) || written != bytes.size) status = VSL_STATUS_INVALID_DATA;
    }
cleanup:
    if (output) base.buffer_release(output);
    if (types) packages.release(types);
    if (data) packages.release(data);
    if (overlay) base.buffer_release(overlay);
    if (snapshot) snapshots.release(snapshot);
    if (ws) work.release(ws);
    if (empty) snapshots.release(empty);
    if (ctx) docs.context_release(ctx);
    return status ? 1 : 0;
}
