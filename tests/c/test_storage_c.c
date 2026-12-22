#include <vsl/vsl_storage_c.h>
#include <vsl/vsl_c.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #expr, vsl_live_last_error()); exit(1); } } while (0)
#define OK(expr) CHECK((expr) == VSL_LIVE_OK)
#define STR(s) ((VslLiveString){(s), sizeof(s) - 1})

static int equal(VslLiveAck a, VslLiveAck b) {
    return a.stream == b.stream && a.epoch == b.epoch && a.revision == b.revision &&
           a.cursor == b.cursor && a.hash == b.hash;
}

static const char* temp_dir(void) {
    const char* dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = getenv("TEMP");
    if (!dir || !*dir) dir = getenv("TMP");
    return (dir && *dir) ? dir : ".";
}

static void remove_sqlite_files(const char* path) {
    char sidecar[320];
    CHECK(remove(path) == 0);
    if (snprintf(sidecar, sizeof(sidecar), "%s-wal", path) > 0) remove(sidecar);
    if (snprintf(sidecar, sizeof(sidecar), "%s-shm", path) > 0) remove(sidecar);
}

static VslLiveString reserve_path(char path[256], const char* role) {
    const char* dir = temp_dir();
    size_t dlen = strlen(dir);
    const char* sep = (dlen > 0 && (dir[dlen - 1] == '/' || dir[dlen - 1] == '\\')) ? "" : "/";
    for (unsigned i = 0; i < 100; ++i) {
        int n = snprintf(path, 256, "%s%sstorage C %s %llu-%u.sqlite",
                         dir, sep, role, (unsigned long long)time(NULL), i);
        CHECK(n > 0 && n < 256);
        FILE* file = fopen(path, "wbx");
        if (file) {
            CHECK(fclose(file) == 0);
            return (VslLiveString){path, (size_t)n};
        }
    }
    exit(1);
}

static void transfer(VslStoragePublisher* p, VslStorageReplica* r) {
    VslLiveWriter* w;
    VslLiveReader* reader;
    VslLiveReceiveResult result;
    VslLiveAck target;
    uint32_t done;
    uint64_t pos;
    OK(vsl_storage_writer_create(p, &w));
    OK(vsl_storage_reader_create(r, &reader));
    do {
        VslLivePacket* packet;
        VslLiveBytes bytes;
        OK(vsl_live_writer_next(w, 96, &packet));
        OK(vsl_live_packet_bytes(packet, &bytes));
        OK(vsl_live_reader_append(reader, bytes, &result));
        vsl_live_packet_destroy(packet);
        OK(vsl_live_writer_state(w, &target, &pos, &done));
    } while (!done);
    OK(vsl_storage_reader_finish(reader, r, &result));
    CHECK(result.delivery == VSL_LIVE_APPLIED && equal(result.current, target));
    vsl_live_reader_destroy(reader);
    vsl_live_writer_destroy(w);
}

int main(void) {
    const char text[] = "Task : Row { content = \"default\" }";
    VslModel* model = vsl_model_parse_text(text, sizeof(text) - 1, NULL);
    VslLiveSchema* schema;
    VslStorageOptions a, b;
    VslStorageLimits limits;
    VslStorageReceiptStats stats = {0};
    VslStoragePublisher* p;
    VslStorageReplica* r;
    VslLiveAck head, initial, current;
    VslLiveReceiveResult delivery;
    VslLivePacket* packet;
    VslLiveBytes bytes;
    VslLiveChanges* changes;
    VslLiveResumeBatch* batch;
    VslLiveResumeInfo info;
    VslLiveInstance row = {23, STR("Task")};
    VslLiveScalar value = {VSL_LIVE_STRING, 0, 0, STR("a\0b")};
    char pub[256], rep[256];
    uint64_t id, watermark;
    size_t required;
    CHECK(model && vsl_storage_abi_version() == VSL_STORAGE_ABI_VERSION);
    OK(vsl_live_schema_from_model(model, &schema));
    vsl_model_destroy(model);
    OK(vsl_storage_options_init(&a, sizeof(a)));
    a.stream = 7;
    a.epoch = 3;
    a.host = STR("host");
    a.user = STR("user");
    a.subscription = STR("tasks");
    a.permission_version = 2;
    b = a;
    b.struct_size--;
    CHECK(vsl_storage_publisher_open(&b, schema, &p) == VSL_LIVE_INVALID_ARGUMENT && !p);
    b = a;
    b.version++;
    CHECK(vsl_storage_replica_open(&b, schema, &r) == VSL_LIVE_UNSUPPORTED_VERSION && !r);
    CHECK(*vsl_live_last_error());
    b = a;
    b.path = STR("bad\0path");
    CHECK(vsl_storage_replica_open(&b, schema, &r) == VSL_LIVE_INVALID_ARGUMENT && !r);
    b = a;
    a.path = reserve_path(pub, "pub");
    b.path = reserve_path(rep, "rep");
    OK(vsl_storage_limits_init(&limits, sizeof(limits)));
    limits.version++;
    CHECK(vsl_storage_publisher_open_ex(&a, schema, &limits, &p) == VSL_LIVE_UNSUPPORTED_VERSION && !p);
    limits.version--;
    limits.struct_size--;
    CHECK(vsl_storage_replica_open_ex(&b, schema, &limits, &r) == VSL_LIVE_INVALID_ARGUMENT && !r);
    limits.struct_size++;
    limits.max_resume_records = 0;
    CHECK(vsl_storage_publisher_open_ex(&a, schema, &limits, &p) == VSL_LIVE_INVALID_ARGUMENT && !p);
    limits.max_resume_records = 1;
    OK(vsl_storage_publisher_open_ex(&a, schema, &limits, &p));
    OK(vsl_storage_replica_open_ex(&b, schema, &limits, &r));
    OK(vsl_storage_publisher_head(p, &initial));
    OK(vsl_storage_publisher_checkpoint_packet(p, &packet));
    OK(vsl_live_packet_bytes(packet, &bytes));
    OK(vsl_storage_replica_receive(r, bytes, &delivery));
    CHECK(delivery.delivery == VSL_LIVE_APPLIED && equal(delivery.current, initial));
    vsl_live_packet_destroy(packet);

    OK(vsl_live_changes_create(&changes));
    OK(vsl_live_changes_splice(changes, STR("list"), 0, 0, &row, 1));
    OK(vsl_live_changes_set(changes, 23, STR("content"), value));
    CHECK(vsl_storage_publisher_publish(p, changes, 10, STR("op"), NULL) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_storage_publisher_head(p, &head));
    CHECK(equal(head, initial));
    OK(vsl_storage_publisher_publish(p, changes, 10, STR("op"), &packet));
    OK(vsl_storage_publisher_advance(p, 11, STR("skip")));
    OK(vsl_storage_publisher_head(p, &head));
    CHECK(head.revision == 1 && head.cursor == 10);
    OK(vsl_storage_publisher_flush(p, &current));
    CHECK(equal(head, current));
    vsl_storage_publisher_destroy(p);
    OK(vsl_live_packet_bytes(packet, &bytes));
    CHECK(bytes.size > 0);
    OK(vsl_storage_publisher_open(&a, schema, &p));
    VslLivePacket* retry;
    VslLiveBytes retried;
    OK(vsl_storage_publisher_publish(p, changes, 10, STR("op"), &retry));
    OK(vsl_live_packet_bytes(retry, &retried));
    CHECK(bytes.size == retried.size && !memcmp(bytes.data, retried.data, bytes.size));
    vsl_live_packet_destroy(retry);
    CHECK(vsl_storage_publisher_publish(p, changes, 12, STR("op"), &retry) != VSL_LIVE_OK && !retry);
    vsl_live_changes_destroy(changes);
    OK(vsl_storage_publisher_watermark(p, &watermark));
    CHECK(watermark == 11);
    OK(vsl_storage_publisher_durable_ack(p, &current));
    CHECK(equal(current, head));
    OK(vsl_storage_publisher_resume(p, initial, 1, 1, &batch));
    OK(vsl_live_resume_info(batch, &info));
    CHECK(info.reason == VSL_LIVE_BUDGET_EXCEEDED && info.required_bytes == bytes.size && !info.count);
    vsl_live_resume_destroy(batch);
    OK(vsl_storage_publisher_resume(p, initial, 4096, 1, &batch));
    OK(vsl_live_resume_info(batch, &info));
    CHECK(info.count == 1 && equal(info.next, head));
    VslLivePacket* replay;
    VslLiveBytes recovered;
    OK(vsl_live_resume_packet(batch, 0, &replay));
    vsl_live_resume_destroy(batch);
    OK(vsl_live_packet_bytes(replay, &recovered));
    CHECK(bytes.size == recovered.size && !memcmp(bytes.data, recovered.data, bytes.size));
    OK(vsl_storage_replica_receive(r, recovered, &delivery));
    CHECK(delivery.delivery == VSL_LIVE_APPLIED && equal(delivery.current, head));
    OK(vsl_storage_replica_receive(r, bytes, &delivery));
    CHECK(delivery.delivery == VSL_LIVE_DUPLICATE);
    vsl_live_packet_destroy(replay);
    vsl_live_packet_destroy(packet);
    OK(vsl_storage_replica_received_ack(r, &current));
    CHECK(equal(current, head));
    OK(vsl_storage_replica_flush(r, &current));
    CHECK(equal(current, head));
    OK(vsl_storage_replica_checkpoint(r, 256));
    OK(vsl_storage_publisher_checkpoint(p, 256));
    OK(vsl_storage_replica_compact(r));
    OK(vsl_storage_publisher_compact(p));
    uint64_t removed;
    CHECK(vsl_storage_publisher_receipt_stats(p, &stats) == VSL_LIVE_INVALID_ARGUMENT);
    stats.struct_size = sizeof(stats);
    stats.version = VSL_STORAGE_ABI_VERSION;
    OK(vsl_storage_publisher_receipt_stats(p, &stats));
    CHECK(stats.count == 2 && stats.bytes && stats.oldest_cursor == 10 && !stats.released_through);
    CHECK(vsl_storage_publisher_release_receipts_through(p, 10, NULL) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_storage_publisher_release_receipts_through(p, 10, &removed));
    CHECK(removed == 1);
    vsl_storage_replica_destroy(r);
    vsl_storage_publisher_destroy(p);

    b.permission_version++;
    CHECK(vsl_storage_replica_open(&b, schema, &r) != VSL_LIVE_OK && !r);
    b.permission_version--;
    OK(vsl_storage_publisher_open(&a, schema, &p));
    OK(vsl_storage_publisher_receipt_stats(p, &stats));
    CHECK(stats.count == 1 && stats.oldest_cursor == 11 && stats.released_through == 10);
    OK(vsl_storage_publisher_release_receipts_through(p, 10, &removed));
    CHECK(!removed);
    OK(vsl_storage_publisher_resume(p, initial, 4096, 1, &batch));
    OK(vsl_live_resume_info(batch, &info));
    CHECK(!info.count && info.reason == VSL_LIVE_HISTORY_EXPIRED);
    vsl_live_resume_destroy(batch);
    OK(vsl_storage_replica_open(&b, schema, &r));
    OK(vsl_storage_replica_durable_ack(r, &current));
    CHECK(equal(current, head));
    OK(vsl_replica_view_ack(vsl_storage_replica_view(r), &current));
    CHECK(equal(current, head));
    CHECK(vsl_storage_replica_ids(r, STR("list"), NULL, 0, &required) == VSL_LIVE_BUFFER_TOO_SMALL && required == 1);
    OK(vsl_storage_replica_ids(r, STR("list"), &id, 1, &required));
    CHECK(id == 23);
    OK(vsl_storage_publisher_get(p, id, STR("content"), &value));
    CHECK(value.kind == VSL_LIVE_STRING && value.text.size == 3 && !memcmp(value.text.data, "a\0b", 3));
    vsl_storage_replica_destroy(r);
    b.backend = VSL_STORAGE_MEMORY;
    b.path = STR("");
    OK(vsl_storage_replica_open(&b, schema, &r));
    const VslReplicaView* view = vsl_storage_replica_view(r);
    vsl_live_schema_destroy(schema);
    transfer(p, r);
    OK(vsl_replica_view_ack(view, &current));
    CHECK(equal(current, head));
    OK(vsl_storage_replica_ack(r, &current));
    CHECK(equal(current, head));
    OK(vsl_storage_replica_get(r, id, STR("content"), &value));
    CHECK(value.text.size == 3 && !memcmp(value.text.data, "a\0b", 3));
    OK(vsl_storage_replica_flush(r, &current));
    CHECK(equal(current, (VslLiveAck){0}));
    vsl_storage_replica_destroy(r);
    vsl_storage_publisher_destroy(p);
    remove_sqlite_files(pub);
    remove_sqlite_files(rep);
    return 0;
}
