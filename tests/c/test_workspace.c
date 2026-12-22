#include <vsl/vsl_package.h>
#include <vsl/vsl_workspace.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define TEXT(s) {s, sizeof(s) - 1}

int main(void) {
    vsl_base_api base;
    vsl_snapshot_api snap;
    vsl_workspace_api work;
    vsl_package_api package;
    vsl_document_api doc;
    TABLE(base, VSL_MODULE_BASE);
    TABLE(snap, VSL_MODULE_SNAPSHOT);
    TABLE(work, VSL_MODULE_WORKSPACE);
    TABLE(package, VSL_MODULE_PACKAGE);
    TABLE(doc, VSL_MODULE_DOCUMENT);

    vsl_snapshot* empty;
    vsl_workspace* workspace;
    CHECK(!snap.create(NULL, 0, &empty));
    CHECK(!work.create(empty, &workspace));
    snap.release(empty);
    const vsl_package_input inputs[] = {
        {TEXT("main.vsl"), TEXT("/app"), VSL_PACKAGE_TEXT},
        {TEXT("config.vsl"), TEXT("/data"), VSL_PACKAGE_TEXT}
    };
    const uint8_t main_text[] = "using /data\nApp = Config\n";
    const uint8_t config_text[] = "Config { Max = 32 }\n";
    const vsl_bytes first = {main_text, sizeof main_text - 1}, second = {config_text, sizeof config_text - 1};
    CHECK(!work.put(workspace, &inputs[0].path, &first));
    CHECK(!work.put(workspace, &inputs[1].path, &second));
    vsl_snapshot *before, *after;
    vsl_buffer* overlay;
    CHECK(!work.freeze(workspace, &before, &overlay) && overlay);
    base.buffer_release(overlay);
    CHECK(!work.remove(workspace, &inputs[1].path));
    CHECK(!work.freeze(workspace, &after, &overlay) && overlay);
    base.buffer_release(overlay);
    work.release(workspace);

    vsl_context* ctx;
    CHECK(!doc.context_create(NULL, &ctx));
    vsl_package* pkg;
    vsl_package_diagnostic diag;
    CHECK(package.create(ctx, after, inputs, 2, &pkg, &diag) == VSL_STATUS_NOT_FOUND);
    CHECK(!pkg && diag.input_index == 1);
    snap.release(after);
    CHECK(!package.create(ctx, before, inputs, 2, &pkg, &diag));
    snap.release(before);
    doc.context_release(ctx);
    const vsl_string config = TEXT("Config");
    const vsl_package_step step = {VSL_PACKAGE_MEMBER, TEXT("Max"), 0};
    vsl_package_hit hit;
    CHECK(!package.resolve(pkg, 0, VSL_PACKAGE_ROOT, &config, &step, 1, &hit));
    CHECK(hit.input_index == 1);
    vsl_document* origin;
    vsl_package_source source;
    CHECK(!package.at(pkg, hit.input_index, &source, &origin));
    package.release(pkg);
    vsl_entry_info info;
    CHECK(!doc.read(origin, hit.entry, &info) && info.int_value == 32);
    doc.release(origin);
    return 0;
}
