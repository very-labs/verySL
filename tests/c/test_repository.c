#include <vsl/vsl_repository.h>
#include <vsl/vsl_publish.h>
#include <vsl/vsl_snapshot.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define OK(x) do { vsl_status rc = (x); if (rc) { fprintf(stderr, "line %d: %s: %d\n", __LINE__, #x, (int)rc); return 1; } } while (0)
#define STR(x) {x, sizeof(x) - 1}
#define BYTES(x) {x, sizeof(x)}

static const vsl_string name = STR("mock"), path = STR("data/item.bin"), missing = STR("absent");
static const uint8_t repo_id[] = {0x80, 0, 2, 3};
static const uint8_t contents[] = {0, 0xff, 0x10, 0, 0x20, 0x80};
static const vsl_bytes payload = BYTES(contents);

enum fault { NORMAL, NO_REPO_ID, NO_REV_ID, WRONG_KEY, NO_LEASE };
typedef struct mock {
    uint8_t key[4097];
    enum fault fault;
    unsigned retains, releases, opens, closes, resolves, drops, reads, freed, lists, cursors, offset;
    int early_release;
} mock;

static int equal(vsl_string a, vsl_string b) {
    return a.size == b.size && a.data && !memcmp(a.data, b.data, a.size);
}

static int bytes_equal(vsl_bytes a, vsl_bytes b) {
    return a.size == b.size && a.data && !memcmp(a.data, b.data, a.size);
}

static void VSL_CALL retain(void* user) { ++((mock*)user)->retains; }
static void VSL_CALL release(void* user) {
    mock* m = user;
    if (++m->releases == m->retains && (m->opens != m->closes || m->resolves != m->drops ||
        m->reads != m->freed || m->lists != m->cursors)) m->early_release = 1;
}

static vsl_status VSL_CALL open_repo(void* user, const vsl_repo_options* options, vsl_provider_object* out) {
    mock* m = user;
    ++m->opens;
    if (!equal(options->location, name)) return VSL_STATUS_ARGUMENT;
    out->handle = m;
    out->identity = (vsl_bytes)BYTES(repo_id);
    if (m->fault == NO_REPO_ID) out->identity.size = 0;
    return VSL_STATUS_OK;
}

static void VSL_CALL close_repo(void* repo) { ++((mock*)repo)->closes; }

static vsl_status VSL_CALL resolve(void* repo, const vsl_revision_spec* spec, vsl_provider_object* out) {
    mock* m = repo;
    const vsl_bytes key = BYTES(m->key);
    if (spec->kind == VSL_REV_KEY) {
        if (!bytes_equal(spec->value, key)) return VSL_STATUS_NOT_FOUND;
    } else if (spec->kind != VSL_REV_HEAD || spec->value.size) return VSL_STATUS_ARGUMENT;
    ++m->resolves;
    out->handle = m;
    out->identity = key;
    if (m->fault == NO_REV_ID) out->identity.size = 0;
    if (m->fault == WRONG_KEY) --out->identity.size;
    return VSL_STATUS_OK;
}

static void VSL_CALL drop_revision(void* rev) { ++((mock*)rev)->drops; }
static void VSL_CALL free_bytes(void* user) { ++((mock*)user)->freed; }

static vsl_status VSL_CALL read_blob(void* revision, const vsl_string* file, vsl_blob_lease* out) {
    mock* m = revision;
    if (!equal(*file, path)) return VSL_STATUS_NOT_FOUND;
    out->bytes = payload;
    out->user = m;
    out->release = m->fault == NO_LEASE ? NULL : free_bytes;
    if (out->release) ++m->reads;
    return VSL_STATUS_OK;
}

static vsl_status VSL_CALL list_files(void* revision, void** out) {
    mock* m = revision;
    ++m->lists;
    m->offset = 0;
    *out = m;
    return VSL_STATUS_OK;
}

static vsl_status VSL_CALL next_file(void* cursor, vsl_string* out, uint32_t* available) {
    mock* m = cursor;
    *available = m->offset++ == 0;
    *out = *available ? path : (vsl_string){NULL, 0};
    return VSL_STATUS_OK;
}

static void VSL_CALL drop_cursor(void* cursor) { ++((mock*)cursor)->cursors; }

static vsl_provider descriptor(mock* m) {
    const vsl_provider p = {
        sizeof(vsl_provider), VSL_PROVIDER_ABI, STR("mock"), VSL_CAP_READ | VSL_CAP_HEAD | VSL_CAP_LIST,
        m, retain, release, open_repo, close_repo, resolve, drop_revision, read_blob, list_files, next_file, drop_cursor
    };
    return p;
}

static vsl_repository_api api;
static vsl_registry* active;

static vsl_status VSL_CALL unregister_on_open(void* user, const vsl_repo_options* options, vsl_provider_object* out) {
    vsl_status s = api.unregister_provider(active, &name);
    if (s) return s;
    mock* m = user;
    if (m->retains == m->releases) return VSL_STATUS_INTERNAL;
    return open_repo(user, options, out);
}

static int registration(vsl_registry* registry, mock* m) {
    vsl_provider p = descriptor(m);
    p.name = (vsl_string)STR("local");
    CHECK(api.register_provider(registry, &p) == VSL_STATUS_CONFLICT);
    p.name = (vsl_string)STR("pack");
    CHECK(api.register_provider(registry, &p) == VSL_STATUS_CONFLICT);
    p = descriptor(m);
    ++p.abi;
    CHECK(api.register_provider(registry, &p) == VSL_STATUS_ABI_MISMATCH);
    p = descriptor(m);
    p.struct_size = sizeof(uint32_t);
    CHECK(api.register_provider(registry, &p) == VSL_STATUS_BUFFER_TOO_SMALL);
#define REJECT(field) do { p = descriptor(m); p.field = NULL; CHECK(api.register_provider(registry, &p) == VSL_STATUS_ARGUMENT); } while (0)
    REJECT(retain);
    REJECT(release);
    REJECT(list);
    REJECT(next);
    REJECT(drop_cursor);
    REJECT(read);
#undef REJECT
    char temporary[] = "mock";
    p = descriptor(m);
    p.name.data = temporary;
    OK(api.register_provider(registry, &p));
    CHECK(api.register_provider(registry, &p) == VSL_STATUS_CONFLICT);
    memset(temporary, 'x', sizeof temporary - 1);
    memset(&p, 0, sizeof p);
    CHECK(m->retains > m->releases);
    return 0;
}

static vsl_status VSL_CALL start(void* repo, const vsl_bytes* branch, const vsl_bytes* base, void** tx) {
    if (branch->size || base->size) return VSL_STATUS_ARGUMENT;
    *tx = repo;
    return VSL_STATUS_OK;
}
static vsl_status VSL_CALL write_file(void* tx, const vsl_string* file, const vsl_bytes* data) {
    return tx && equal(*file, path) && bytes_equal(*data, payload) ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}
static vsl_status VSL_CALL erase_file(void* tx, const vsl_string* file) {
    return tx && equal(*file, path) ? VSL_STATUS_OK : VSL_STATUS_NOT_FOUND;
}
static vsl_status VSL_CALL finish(void* tx, vsl_commit_result* result) {
    mock* m = tx;
    result->state = VSL_COMMITTED_LOCAL;
    result->revision = (vsl_bytes)BYTES(m->key);
    return VSL_STATUS_OK;
}
static void VSL_CALL drop_tx(void* tx) { ++((mock*)tx)->offset; }
static int transactions(void) {
    vsl_transaction_api w;
    OK(vsl_get_api(2, VSL_MODULE_TRANSACTION, sizeof w, &w));
    mock m = {0};
    vsl_registry* registry;
    OK(api.registry_create(&registry));
    vsl_provider p = descriptor(&m);
    p.capabilities |= VSL_CAP_WRITE;
    const vsl_writer writer = {sizeof writer, start, write_file, erase_file, NULL, finish, drop_tx};
    CHECK(api.register_provider(registry, &p) == VSL_STATUS_UNSUPPORTED);
    OK(w.register_writer(registry, &p, &writer));
    vsl_repo_options options = {sizeof options, VSL_CAP_READ, STR("mock"), NULL};
    vsl_repository* repo;
    OK(api.open(registry, &name, &options, &repo));
    vsl_bytes empty = {0};
    vsl_transaction* tx;
    CHECK(w.begin(repo, &empty, &empty, &tx) == VSL_STATUS_PERMISSION && !tx);
    api.close(repo);
    options.required = VSL_CAP_WRITE;
    OK(api.open(registry, &name, &options, &repo));
    OK(w.begin(repo, &empty, &empty, &tx));
    CHECK(w.remove(tx, &missing) == VSL_STATUS_NOT_FOUND);
    vsl_commit_result r;
    CHECK(w.commit(tx, &r) == VSL_STATUS_ARGUMENT && r.state == VSL_NOT_COMMITTED);
    w.release(tx);
    OK(w.begin(repo, &empty, &empty, &tx));
    api.close(repo);
    api.registry_release(registry);
    OK(w.put(tx, &path, &payload));
    OK(w.commit(tx, &r));
    CHECK(r.state == VSL_COMMITTED_LOCAL && r.revision.size == sizeof m.key);
    CHECK(w.commit(tx, &r) == VSL_STATUS_ARGUMENT);
    w.release(tx);
    CHECK(m.offset == 2 && m.closes == 2 && m.retains == m.releases);
    return 0;
}

static vsl_base_api buffers;
static unsigned pushes;
static int offline, diverged, landed, lost_reply, advanced;
static vsl_status VSL_CALL connect_repo(void* user, const vsl_repo_options* opts,
                                        const vsl_remote_options* remote, vsl_provider_object* out) {
    if (!equal(remote->endpoint, name)) return VSL_STATUS_ARGUMENT;
    return open_repo(user, opts, out);
}
static vsl_status VSL_CALL resolve_local(void* repo, const vsl_revision_spec* spec, vsl_provider_object* out) {
    vsl_status s = resolve(repo, spec, out);
    if (!s && advanced && spec->kind == VSL_REV_HEAD) out->identity = payload;
    return s;
}
static vsl_status VSL_CALL probe(void* repo, vsl_buffer** out) {
    if (offline) return VSL_STATUS_OFFLINE;
    if (!landed && !diverged) return VSL_STATUS_NOT_FOUND;
    const vsl_bytes key = BYTES(((mock*)repo)->key);
    return buffers.buffer_copy(diverged ? &payload : &key, out);
}
static vsl_status VSL_CALL send_revision(void* repo, const vsl_bytes* target) {
    const vsl_bytes key = BYTES(((mock*)repo)->key);
    if (!bytes_equal(key, *target)) return VSL_STATUS_ARGUMENT;
    ++pushes;
    if (diverged) return VSL_STATUS_CONFLICT;
    landed = 1;
    if (lost_reply) {
        offline = 1;
        return VSL_STATUS_OFFLINE;
    }
    return VSL_STATUS_OK;
}
static int publication(void) {
    mock m = {0};
    vsl_publish_api pub;
    OK(vsl_get_api(2, VSL_MODULE_PUBLISH, sizeof pub, &pub));
    OK(vsl_get_api(2, VSL_MODULE_BASE, sizeof buffers, &buffers));
    vsl_registry* registry;
    OK(api.registry_create(&registry));
    vsl_provider p = descriptor(&m);
    p.resolve = resolve_local;
    p.capabilities |= VSL_CAP_WRITE | VSL_CAP_PUBLISH;
    const vsl_writer writer = {sizeof writer, start, write_file, erase_file, NULL, finish, drop_tx};
    vsl_publisher publisher = {sizeof publisher, connect_repo, probe, send_revision};
    OK(pub.register_publisher(registry, &p, &writer, &publisher));
    memset(&publisher, 0, sizeof publisher);
    vsl_repo_options opts = {sizeof opts, VSL_CAP_WRITE | VSL_CAP_PUBLISH, STR("mock"), NULL};
    vsl_remote_options remote = {sizeof remote, STR("mock"), {NULL, 0}};
    vsl_repository* repo;
    CHECK(api.open(registry, &name, &opts, &repo) == VSL_STATUS_UNSUPPORTED && !repo);
    OK(pub.open(registry, &name, &opts, &remote, &repo));
    vsl_revision_spec head = {VSL_REV_HEAD, {NULL, 0}};
    vsl_revision* rev;
    OK(api.resolve(repo, &head, &rev));
    api.close(repo);
    api.registry_release(registry);
    vsl_publish_result r;
    offline = 1;
    CHECK(pub.publish(rev, &r) == VSL_STATUS_OFFLINE && !pushes && !r.attempted);
    offline = 0;
    advanced = 1;
    CHECK(pub.publish(rev, &r) == VSL_STATUS_CONFLICT && !pushes && !r.attempted);
    advanced = 0;
    diverged = 1;
    CHECK(pub.publish(rev, &r) == VSL_STATUS_CONFLICT && pushes == 1 && r.remote_tip);
    buffers.buffer_release(r.remote_tip);
    diverged = 0;
    lost_reply = 1;
    CHECK(pub.publish(rev, &r) == VSL_STATUS_OUTCOME_UNKNOWN && pushes == 2 && r.attempted);
    CHECK(r.state == VSL_COMMIT_UNKNOWN && r.push_status == VSL_STATUS_OFFLINE && !r.remote_tip);
    offline = 0;
    advanced = 1;
    OK(pub.publish(rev, &r));
    CHECK(r.state == VSL_PUBLISHED && !r.attempted && pushes == 2);
    api.revision_release(rev);
    vsl_bytes key;
    OK(buffers.buffer_view(r.remote_tip, &key));
    CHECK(bytes_equal(key, (vsl_bytes)BYTES(m.key)));
    buffers.buffer_release(r.remote_tip);
    CHECK(m.retains == m.releases && !m.early_release);
    return 0;
}

static int snapshot_without_list(vsl_repository* repo, vsl_revision* revision) {
    vsl_snapshot_api snapshots;
    OK(vsl_get_api(2, VSL_MODULE_SNAPSHOT, sizeof snapshots, &snapshots));
    vsl_snapshot_mount m = {0};
    m.struct_size = sizeof m;
    m.revision = revision;
    vsl_snapshot* snapshot;
    CHECK(snapshots.create(&m, 1, &snapshot) == VSL_STATUS_UNSUPPORTED && !snapshot);
    m.flags = VSL_MOUNT_EXPLICIT;
    m.files = &path;
    m.file_count = 1;
    OK(snapshots.create(&m, 1, &snapshot));
    vsl_buffer* saved;
    OK(snapshots.manifest(snapshot, &saved));
    snapshots.release(snapshot);
    vsl_bytes bytes;
    OK(buffers.buffer_view(saved, &bytes));
    OK(snapshots.replay(&bytes, &repo, 1, &snapshot));
    buffers.buffer_release(saved);
    vsl_revision_identity id;
    OK(snapshots.identity(snapshot, 0, &id));
    CHECK(id.key.size == 4097 && bytes_equal(id.repository, (vsl_bytes)BYTES(repo_id)));
    vsl_blob* blob;
    OK(snapshots.read(snapshot, &path, &blob));
    snapshots.release(snapshot);
    OK(api.blob_view(blob, &bytes));
    CHECK(bytes_equal(bytes, payload));
    api.blob_release(blob);
    return 0;
}

int main(void) {
    OK(vsl_get_api(VSL_API_MAJOR, VSL_MODULE_REPOSITORY, sizeof api, &api));
    CHECK(!publication());
    CHECK(!transactions());
    vsl_registry* registry;
    OK(api.registry_create(&registry));
    mock first = {0}, second = {0};
    for (size_t i = 0; i < sizeof first.key; ++i) first.key[i] = (uint8_t)(i * 131u);
    first.key[sizeof first.key - 1] = 0xa5;
    CHECK(!registration(registry, &first));
    vsl_repo_options options = {sizeof options, VSL_CAP_READ, STR("mock"), NULL};
    vsl_repository *repo = NULL, *replacement = NULL;
    CHECK(api.open(registry, &missing, &options, &repo) == VSL_STATUS_NOT_FOUND && !repo);
    options.required = VSL_CAP_REF;
    CHECK(api.open(registry, &name, &options, &repo) == VSL_STATUS_UNSUPPORTED && !repo);
    options.required = VSL_CAP_WRITE;
    CHECK(api.open(registry, &name, &options, &repo) == VSL_STATUS_PERMISSION && !repo);
    CHECK(!first.opens);
    options.required = VSL_CAP_READ | VSL_CAP_HEAD;
    first.fault = NO_REPO_ID;
    CHECK(api.open(registry, &name, &options, &repo) != VSL_STATUS_OK && !repo);
    CHECK(first.opens == 1 && first.closes == 1);
    first.fault = NORMAL;
    OK(api.open(registry, &name, &options, &repo));
    uint64_t caps = 0;
    OK(api.capabilities(repo, &caps));
    CHECK(caps == (VSL_CAP_READ | VSL_CAP_HEAD | VSL_CAP_LIST));
    vsl_revision* rev = NULL;
    const vsl_revision_spec head = {VSL_REV_HEAD, {NULL, 0}};
    vsl_revision_spec spec = {VSL_REV_KEY, {NULL, 0}};
    CHECK(api.resolve(repo, &spec, &rev) == VSL_STATUS_ARGUMENT && !rev);
    spec.value = (vsl_bytes)BYTES(first.key);
    first.fault = NO_REV_ID;
    CHECK(api.resolve(repo, &head, &rev) != VSL_STATUS_OK && !rev);
    first.fault = WRONG_KEY;
    CHECK(api.resolve(repo, &spec, &rev) != VSL_STATUS_OK && !rev);
    CHECK(first.resolves == 2 && first.drops == 2);
    first.fault = NORMAL;
    OK(api.resolve(repo, &spec, &rev));
    OK(api.revision_retain(rev));
    api.revision_release(rev);
    OK(api.unregister_provider(registry, &name));
    CHECK(api.open(registry, &name, &options, &replacement) == VSL_STATUS_NOT_FOUND && !replacement);
    vsl_provider p = descriptor(&second);
    p.capabilities = VSL_CAP_READ | VSL_CAP_HEAD;
    p.list = NULL;
    p.next = NULL;
    p.drop_cursor = NULL;
    OK(api.register_provider(registry, &p));
    OK(api.open(registry, &name, &options, &replacement));
    api.registry_release(registry);
    CHECK(first.retains > first.releases && second.retains > second.releases);
    vsl_revision* other;
    OK(api.resolve(replacement, &head, &other));
    CHECK(!snapshot_without_list(replacement, other));
    api.close(replacement);
    vsl_file_cursor* cursor = NULL;
    CHECK(api.list(other, &cursor) == VSL_STATUS_UNSUPPORTED && !cursor);
    api.revision_release(other);
    CHECK(second.opens == 1 && second.drops == 2 && second.closes == 1);
    CHECK(!second.early_release && second.retains == second.releases);
    api.close(repo);
    vsl_revision_identity identity;
    OK(api.identity(rev, &identity));
    CHECK(equal(identity.provider, name) && bytes_equal(identity.repository, (vsl_bytes)BYTES(repo_id)));
    CHECK(bytes_equal(identity.key, spec.value));
    vsl_blob* blob = NULL;
    CHECK(api.read(rev, &missing, &blob) == VSL_STATUS_NOT_FOUND && !blob);
    first.fault = NO_LEASE;
    CHECK(api.read(rev, &path, &blob) != VSL_STATUS_OK && !blob);
    first.fault = NORMAL;
    OK(api.read(rev, &path, &blob));
    OK(api.blob_retain(blob));
    api.blob_release(blob);
    OK(api.list(rev, &cursor));
    api.revision_release(rev);
    CHECK(!first.freed && !first.cursors && first.retains > first.releases);
    vsl_string file;
    uint32_t available = 0;
    OK(api.next(cursor, &file, &available));
    CHECK(available == 1 && equal(file, path));
    OK(api.next(cursor, &file, &available));
    CHECK(!available);
    api.cursor_release(cursor);
    CHECK(first.cursors == 1 && first.retains > first.releases && !first.freed);
    vsl_bytes view;
    OK(api.blob_view(blob, &view));
    CHECK(bytes_equal(view, payload));
    api.blob_release(blob);
    CHECK(first.freed == 1 && first.drops == 3 && first.closes == 2);
    CHECK(!first.early_release && first.retains == first.releases);
    OK(api.registry_create(&active));
    p = descriptor(&second);
    p.open = unregister_on_open;
    OK(api.register_provider(active, &p));
    OK(api.open(active, &name, &options, &repo));
    CHECK(api.open(active, &name, &options, &replacement) == VSL_STATUS_NOT_FOUND && !replacement);
    api.registry_release(active);
    api.close(repo);
    CHECK(!second.early_release && second.retains == second.releases);
    return 0;
}
