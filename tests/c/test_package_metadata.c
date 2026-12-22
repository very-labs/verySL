#include <vsl/vsl_edit.h>
#include <vsl/vsl_package_metadata.h>
#include <vsl/vsl_workspace.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define TEXT(s) {s, sizeof(s) - 1}

static vsl_base_api base;
static vsl_snapshot_api snapshots;
static vsl_workspace_api work;
static vsl_document_api docs;
static vsl_package_api packages;
static vsl_metadata_api meta;
static vsl_package_metadata_api graph;
static vsl_context* ctx;

static int fixture(const char* a, const char* b, const char* c, vsl_package** pkg) {
    const char* sources[] = {a, b, c};
    const vsl_package_input inputs[] = {
        {TEXT("scene.vsl"), TEXT("/app"), VSL_PACKAGE_TEXT},
        {TEXT("shared.vsl"), TEXT("/app"), VSL_PACKAGE_TEXT},
        {TEXT("external.vsl"), TEXT("/lib/`a/b`"), VSL_PACKAGE_TEXT}
    };
    vsl_snapshot* snapshot;
    vsl_workspace* workspace;
    vsl_buffer* pack;
    CHECK(!snapshots.create(NULL, 0, &snapshot));
    CHECK(!work.create(snapshot, &workspace));
    snapshots.release(snapshot);
    for (size_t i = 0; i < 3; ++i) {
        const vsl_bytes data = {(const uint8_t*)sources[i], strlen(sources[i])};
        CHECK(!work.put(workspace, &inputs[i].path, &data));
    }
    CHECK(!work.freeze(workspace, &snapshot, &pack));
    base.buffer_release(pack);
    work.release(workspace);
    CHECK(!packages.create(ctx, snapshot, inputs, 3, pkg, NULL));
    snapshots.release(snapshot);
    return 0;
}

static int expanded(void) {
    vsl_package* pkg;
    CHECK(!fixture("!0 = [Caller]\n#[!Shared, !0, !Shared] Scene = 1\n",
                   "!Shared = [!0, !/lib/`a/b`/`tag/name`]\n!0 = [Owner]\n",
                   "!`tag/name` = [!0, Tag{Value = 7}]\n!0 = [External]\n", &pkg));
    vsl_package_metadata_diagnostic diag;
    CHECK(!graph.validate(pkg, &diag) && diag.input_index == SIZE_MAX);
    vsl_document* expanded;
    CHECK(graph.expand(ctx, pkg, 3, &expanded, NULL) == VSL_STATUS_RANGE && !expanded);
    CHECK(!graph.expand(ctx, pkg, 0, &expanded, &diag));
    vsl_document* original;
    vsl_package_source source;
    CHECK(!packages.at(pkg, 0, &source, &original));
    packages.release(pkg);
    vsl_entry_id root;
    vsl_mount_info item;
    CHECK(!docs.child_at(original, 0, 0, &root));
    CHECK(!meta.mount_at(original, root, 0, &item) && item.is_ref);
    docs.release(original);
    CHECK(docs.metadata_at(expanded, 0, &root) == VSL_STATUS_RANGE);
    CHECK(!docs.child_at(expanded, 0, 0, &root));
    const char* names[] = {"Owner", "External", "Tag", "Caller", "Owner", "External", "Tag"};
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        CHECK(!meta.mount_at(expanded, root, i, &item) && !item.is_ref);
        CHECK(item.name.size == strlen(names[i]) && !memcmp(item.name.data, names[i], item.name.size));
    }
    CHECK(meta.mount_at(expanded, root, 7, &item) == VSL_STATUS_RANGE);
    docs.release(expanded);
    return 0;
}

static int errors(void) {
    vsl_package* pkg;
    vsl_package_metadata_diagnostic diag;
    vsl_document* doc;
    CHECK(!fixture("Scene = 1\n", "!Unused = [Tag, !Missing]\n", "Other = 2\n", &pkg));
    CHECK(graph.validate(pkg, &diag) == VSL_STATUS_NOT_FOUND);
    CHECK(diag.input_index == 1 && diag.entry && diag.mount_index == 1 && diag.target_index == SIZE_MAX);
    CHECK(graph.expand(ctx, pkg, 0, &doc, NULL) == VSL_STATUS_NOT_FOUND && !doc);
    packages.release(pkg);
    CHECK(!fixture("Scene = 1\n", "!A = [!/lib/`a/b`/B]\n", "!B = [!/app/A]\n", &pkg));
    CHECK(graph.validate(pkg, &diag) == VSL_STATUS_CONFLICT);
    CHECK(diag.input_index == 2 && diag.entry && diag.target_index == 1 && diag.declaration);
    packages.release(pkg);
    CHECK(!fixture("#[!0] Scene = 1\n", "!0 = [Private]\n", "Other = 2\n", &pkg));
    CHECK(graph.validate(pkg, &diag) == VSL_STATUS_NOT_FOUND && diag.input_index == 0);
    packages.release(pkg);
    char chain[8192];
    for (int doubling = 0; doubling <= 1; ++doubling) {
        size_t used = 0;
        const int length = doubling ? 20 : 128;
        for (int i = 0; i < length; ++i) {
            int n = snprintf(chain + used, sizeof chain - used,
                             doubling ? "!M%d = [!M%d, !M%d]\n" : "!M%d = [!M%d]\n", i, i + 1, i + 1);
            CHECK(n > 0 && (size_t)n < sizeof chain - used);
            used += (size_t)n;
        }
        CHECK(snprintf(chain + used, sizeof chain - used, "!M%d = [Leaf]\n", length) > 0);
        CHECK(!fixture("#[!M0] Scene = 1\n", chain, "Other = 2\n", &pkg));
        CHECK(graph.validate(pkg, &diag) == VSL_STATUS_RANGE);
        CHECK(graph.expand(ctx, pkg, 0, &doc, NULL) == VSL_STATUS_RANGE && !doc);
        packages.release(pkg);
    }
    return 0;
}

int main(void) {
    TABLE(base, VSL_MODULE_BASE);
    TABLE(snapshots, VSL_MODULE_SNAPSHOT);
    TABLE(work, VSL_MODULE_WORKSPACE);
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(packages, VSL_MODULE_PACKAGE);
    TABLE(meta, VSL_MODULE_METADATA);
    TABLE(graph, VSL_MODULE_PACKAGE_METADATA);
    CHECK(!docs.context_create(NULL, &ctx));
    CHECK(!expanded());
    CHECK(!errors());
    docs.context_release(ctx);
    return 0;
}
