#include <vsl/vsl_temporal.h>
#include <vsl/vsl_workspace.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define TABLE(name, id) CHECK(!vsl_get_api(VSL_API_MAJOR, id, sizeof name, &name))
#define TEXT(s) {s, sizeof(s) - 1}
#define KEY(s) {(const uint8_t*)(s), sizeof(s) - 1}
#define UID "#[Uid{ id = \"stable\" }] "

static vsl_base_api base;
static vsl_snapshot_api snapshots;
static vsl_workspace_api work;
static vsl_package_api packages;
static vsl_document_api docs;
static vsl_temporal_api history;
static vsl_context* ctx;

static const vsl_bytes root = KEY("v\0root"), left = KEY("v\0left"), right = KEY("v\0right");
static const vsl_bytes merge = KEY("v\0merge"), moved = KEY("v\0moved"), deleted = KEY("v\0deleted");
static const vsl_string uid = TEXT("stable");

static int same(vsl_string text, const char* expected) {
    return text.size == strlen(expected) && !memcmp(text.data, expected, text.size);
}

static int fixture(const char* path, const char* source, const char* side, vsl_package** out) {
    const vsl_package_input inputs[] = {
        {TEXT("side.vsl"), TEXT("/app"), VSL_PACKAGE_TEXT},
        {TEXT("bridge.vsl"), TEXT("/app"), VSL_PACKAGE_TEXT},
        {{path, strlen(path)}, TEXT("/app"), VSL_PACKAGE_TEXT},
        {TEXT("app.vsl"), TEXT("/app"), VSL_PACKAGE_TEXT}
    };
    const char* texts[] = {side, "Bridge = Source\n", source, "Result = Bridge\n"};
    vsl_snapshot* snapshot;
    vsl_workspace* workspace;
    vsl_buffer* overlay;
    CHECK(!snapshots.create(NULL, 0, &snapshot));
    CHECK(!work.create(snapshot, &workspace));
    snapshots.release(snapshot);
    for (size_t i = 0; i < 4; ++i) {
        vsl_bytes bytes = {(const uint8_t*)texts[i], strlen(texts[i])};
        CHECK(!work.put(workspace, &inputs[i].path, &bytes));
    }
    CHECK(!work.freeze(workspace, &snapshot, &overlay));
    work.release(workspace);
    base.buffer_release(overlay);
    CHECK(!packages.create(ctx, snapshot, inputs, 4, out, NULL));
    snapshots.release(snapshot);
    return 0;
}

static int relative(vsl_history* h, vsl_bytes key, uint32_t direction, size_t i, vsl_bytes expected) {
    vsl_bytes actual;
    CHECK(!history.relative(h, &key, direction, i, &actual));
    CHECK(actual.size == expected.size && !memcmp(actual.data, expected.data, actual.size));
    return 0;
}

static int compare(vsl_history* h, vsl_history* full, vsl_bytes before, vsl_bytes after,
                   const char* const* names, const uint32_t* required, size_t expected) {
    vsl_impact *a, *b;
    size_t n, m;
    CHECK(!history.compare(h, &before, &after, &a));
    CHECK(!history.compare(full, &before, &after, &b));
    CHECK(!history.count(a, &n) && !history.count(b, &m) && n == expected && n == m);
    for (size_t i = 0; i < n; ++i) {
        vsl_impact_entry x, y;
        CHECK(!history.at(a, i, &x) && !history.at(b, i, &y));
        CHECK(same(x.document, names[i]) && same(y.document, names[i]));
        CHECK(x.flags == y.flags && (x.flags & required[i]) == required[i]);
    }
    history.impact_release(a);
    history.impact_release(b);
    return 0;
}

static int metadata_and_cycles(void) {
    vsl_history *h, *clean;
    CHECK(!history.create(&h) && !history.create(&clean));
    const char* consumer = "#[!Identity] Source = Result\n";
    const char* first = "!Identity = [Uid{id = \"stable\"}, Red]\n";
    const char* second = "!Identity = [Uid{id = \"stable\"}, Blue]\n";
    vsl_package* pkg;
    vsl_history_stats stats;
    CHECK(!fixture("source.vsl", consumer, first, &pkg));
    CHECK(!history.ingest(h, &root, NULL, 0, pkg, &stats) && stats.unresolved == 0);
    CHECK(!history.ingest(clean, &root, NULL, 0, pkg, NULL));
    packages.release(pkg);
    CHECK(!fixture("source.vsl", consumer, "Other = 0\n", &pkg));
    CHECK(history.ingest(h, &left, &root, 1, pkg, NULL) == VSL_STATUS_NOT_FOUND);
    CHECK(history.stats(h, &left, &stats) == VSL_STATUS_NOT_FOUND);
    packages.release(pkg);
    CHECK(!fixture("source.vsl", consumer, second, &pkg));
    CHECK(!history.ingest(h, &left, &root, 1, pkg, &stats) && stats.reused == 2);
    CHECK(!history.ingest(clean, &left, NULL, 0, pkg, NULL));
    packages.release(pkg);
    vsl_history_entity before, after;
    CHECK(!history.lookup(h, &root, &uid, &before) && same(before.address, "/app/Source"));
    CHECK(!history.lookup(h, &left, &uid, &after) && after.hash != before.hash);
    CHECK(!history.lookup(clean, &left, &uid, &before) && after.hash == before.hash);
    const vsl_string source = TEXT("source.vsl");
    vsl_string edge;
    CHECK(!history.neighbor(h, &left, &source, VSL_HISTORY_DEPENDENCIES, 0, &edge) && same(edge, "app.vsl"));
    CHECK(!history.neighbor(h, &left, &source, VSL_HISTORY_DEPENDENCIES, 1, &edge) && same(edge, "side.vsl"));
    const char* names[] = {"app.vsl", "bridge.vsl", "side.vsl", "source.vsl"};
    const uint32_t flags[] = {VSL_CHANGE_DEPENDENT, VSL_CHANGE_DEPENDENT, VSL_CHANGE_MODIFIED, VSL_CHANGE_DEPENDENT};
    CHECK(!compare(h, clean, root, left, names, flags, 4));
    vsl_impact* held;
    CHECK(!history.compare(h, &root, &left, &held));
    history.release(clean);
    history.release(h);
    vsl_impact_entry entry;
    CHECK(!history.at(held, 3, &entry) && same(entry.document, "source.vsl"));
    CHECK(history.at(held, 4, &entry) == VSL_STATUS_RANGE);
    history.impact_release(held);
    return 0;
}

int main(void) {
    TABLE(base, VSL_MODULE_BASE);
    TABLE(snapshots, VSL_MODULE_SNAPSHOT);
    TABLE(work, VSL_MODULE_WORKSPACE);
    TABLE(packages, VSL_MODULE_PACKAGE);
    TABLE(docs, VSL_MODULE_DOCUMENT);
    TABLE(history, VSL_MODULE_TEMPORAL);
    CHECK(!docs.context_create(NULL, &ctx));
    CHECK(!metadata_and_cycles());
    vsl_history *h, *full;
    vsl_package* pkg;
    vsl_history_stats stats;
    vsl_bytes extra;
    CHECK(!history.create(&h) && !history.create(&full));
    CHECK(!fixture("source.vsl", UID "Source = 1\n", "Side = 0\n", &pkg));
    CHECK(history.ingest(h, &left, &root, 1, pkg, NULL) == VSL_STATUS_NOT_FOUND);
    CHECK(!history.ingest(h, &root, NULL, 0, pkg, &stats));
    CHECK(stats.documents == 4 && stats.reused == 0 && stats.unresolved == 0);
    CHECK(!history.ingest(full, &root, NULL, 0, pkg, NULL));
    packages.release(pkg);

    CHECK(!fixture("source.vsl", UID "Source = 2\n", UID "Side = 0\n", &pkg));
    CHECK(history.ingest(h, &left, &root, 1, pkg, NULL) == VSL_STATUS_CONFLICT);
    CHECK(history.relative(h, &root, VSL_HISTORY_CHILDREN, 0, &extra) == VSL_STATUS_RANGE);
    packages.release(pkg);
    CHECK(!fixture("source.vsl", "#[Uid{id = 7}] Source = 1\n", "Side = 0\n", &pkg));
    CHECK(history.ingest(h, &left, &root, 1, pkg, NULL) == VSL_STATUS_INVALID_DATA);
    packages.release(pkg);
    CHECK(!fixture("source.vsl", UID UID "Source = 1\n", "Side = 0\n", &pkg));
    CHECK(history.ingest(h, &left, &root, 1, pkg, NULL) == VSL_STATUS_CONFLICT);
    packages.release(pkg);
    CHECK(!fixture("source.vsl", UID "Source = 2\n", "Side   =  0\n", &pkg));
    CHECK(history.ingest(h, &root, NULL, 0, pkg, NULL) == VSL_STATUS_CONFLICT);
    CHECK(!history.ingest(h, &left, &root, 1, pkg, &stats) && stats.reused == 3);
    CHECK(!history.ingest(full, &left, NULL, 0, pkg, &stats) && !stats.reused);
    packages.release(pkg);
    CHECK(!fixture("source.vsl", UID "Source = 1\n", "Side = 9\n", &pkg));
    CHECK(!history.ingest(h, &right, &root, 1, pkg, &stats) && stats.reused == 3);
    packages.release(pkg);
    const vsl_bytes parents[] = {right, left};
    CHECK(!fixture("source.vsl", UID "Source = 2\n", "Side = 9\n", &pkg));
    CHECK(!history.ingest(h, &merge, parents, 2, pkg, &stats) && stats.reused == 4);
    CHECK(!history.ingest(full, &merge, NULL, 0, pkg, NULL));
    packages.release(pkg);
    CHECK(!relative(h, merge, VSL_HISTORY_PARENTS, 0, right));
    CHECK(!relative(h, merge, VSL_HISTORY_PARENTS, 1, left));
    CHECK(!relative(h, root, VSL_HISTORY_CHILDREN, 0, left));
    CHECK(!relative(h, root, VSL_HISTORY_CHILDREN, 1, right));
    CHECK(!relative(h, right, VSL_HISTORY_CHILDREN, 0, merge));
    CHECK(!relative(h, left, VSL_HISTORY_CHILDREN, 0, merge));
    CHECK(history.relative(h, &merge, VSL_HISTORY_PARENTS, 2, &extra) == VSL_STATUS_RANGE);
    CHECK(history.relative(h, &root, VSL_HISTORY_CHILDREN, 2, &extra) == VSL_STATUS_RANGE);

    CHECK(!fixture("renamed.vsl", UID "Renamed = 2\n", "Side = 9\n", &pkg));
    CHECK(!history.ingest(h, &moved, &merge, 1, pkg, &stats));
    CHECK(stats.reused == 3 && stats.unresolved == 1);
    CHECK(!history.ingest(full, &moved, NULL, 0, pkg, &stats));
    CHECK(!stats.reused && stats.unresolved == 1);
    packages.release(pkg);
    CHECK(!fixture("renamed.vsl", "Renamed = 2\n", "Side = 9\n", &pkg));
    CHECK(!history.ingest(h, &deleted, &moved, 1, pkg, NULL));
    packages.release(pkg);
    docs.context_release(ctx);

    vsl_history_entity entity;
    CHECK(!history.lookup(h, &moved, &uid, &entity));
    CHECK(same(entity.document, "renamed.vsl") && same(entity.address, "/app/Renamed"));
    CHECK(history.lookup(h, &deleted, &uid, &entity) == VSL_STATUS_NOT_FOUND);
    CHECK(!history.lookup(h, &root, &uid, &entity) && same(entity.address, "/app/Source"));
    uint32_t flags;
    CHECK(!history.change(h, &root, &left, &uid, &flags) && (flags & VSL_CHANGE_MODIFIED));
    CHECK(!history.change(h, &merge, &moved, &uid, &flags) && (flags & VSL_CHANGE_MOVED));
    CHECK(!history.change(h, &moved, &deleted, &uid, &flags) && (flags & VSL_CHANGE_REMOVED));
    CHECK(!history.change(h, &deleted, &moved, &uid, &flags) && (flags & VSL_CHANGE_ADDED));

    const char* chain[] = {"app.vsl", "bridge.vsl", "source.vsl"};
    const uint32_t changed[] = {VSL_CHANGE_DEPENDENT, VSL_CHANGE_DEPENDENT, VSL_CHANGE_MODIFIED};
    CHECK(!compare(h, full, root, left, chain, changed, 3));
    const char* paths[] = {"app.vsl", "bridge.vsl", "renamed.vsl", "source.vsl"};
    const uint32_t renamed[] = {VSL_CHANGE_DEPENDENT, VSL_CHANGE_REBOUND, VSL_CHANGE_ADDED, VSL_CHANGE_REMOVED};
    CHECK(!compare(h, full, merge, moved, paths, renamed, 4));
    CHECK(!compare(h, full, merge, merge, NULL, NULL, 0));
    vsl_string bridge = TEXT("bridge.vsl"), edge;
    CHECK(!history.neighbor(h, &root, &bridge, VSL_HISTORY_DEPENDENCIES, 0, &edge) && same(edge, "source.vsl"));
    CHECK(!history.neighbor(h, &root, &bridge, VSL_HISTORY_DEPENDENTS, 0, &edge) && same(edge, "app.vsl"));
    CHECK(history.neighbor(h, &moved, &bridge, VSL_HISTORY_DEPENDENCIES, 0, &edge) == VSL_STATUS_RANGE);
    CHECK(!history.stats(h, &moved, &stats) && stats.unresolved == 1);
    history.release(full);
    history.release(h);
    return 0;
}
