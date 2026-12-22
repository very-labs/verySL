#include "vsl/vsl_c.h"
#include "vsl/vsl_prediction_c.h"
#ifdef VSL_TEST_STORAGE_PREDICTIONS
#include "vsl/vsl_storage_c.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #condition, vsl_live_last_error()); exit(1); } } while (0)
#define OK(call) CHECK((call) == VSL_LIVE_OK)

static VslLiveString str(const char* s) {
    VslLiveString view = {s, strlen(s)};
    return view;
}
static VslLiveScalar integer(int64_t n) {
    VslLiveScalar value = {0};
    value.kind = VSL_LIVE_INT;
    value.integer = n;
    return value;
}
static VslPredictionRequest request(uint64_t id, uint64_t rev) {
    VslPredictionRequest req = {sizeof(req), VSL_PREDICTION_VERSION, id, 7, 1, rev};
    return req;
}
static VslPredictionReceipt receipt(uint32_t status, uint64_t revision, uint64_t cursor) {
    VslPredictionReceipt r = {sizeof(r), VSL_PREDICTION_VERSION, status, 0, revision, cursor};
    return r;
}
static VslPredictionResult result(VslPredictions* p, uint64_t id) {
    VslPredictionResult r = {0};
    r.struct_size = sizeof(r);
    r.version = VSL_PREDICTION_VERSION;
    OK(vsl_predictions_result(p, id, &r));
    CHECK(r.request_id == id);
    return r;
}
static void deliver(VslLiveReplica* sub, VslLivePacket* packet) {
    VslLiveBytes bytes;
    VslLiveReceiveResult info;
    OK(vsl_live_packet_bytes(packet, &bytes));
    OK(vsl_live_replica_receive(sub, bytes, NULL, &info));
    CHECK(info.delivery == VSL_LIVE_APPLIED);
    vsl_live_packet_destroy(packet);
}
static int64_t display(VslPredictions* p, VslLiveReplica* sub) {
    VslLiveScalar value;
    OK(vsl_predictions_get(p, sub, 1, str("priority"), &value));
    CHECK(value.kind == VSL_LIVE_INT);
    return value.integer;
}

#ifdef VSL_TEST_STORAGE_PREDICTIONS
static void persistent_prediction(VslLiveSchema* schema, VslLivePublisher* pub, VslLiveChanges* edits) {
    VslStorageOptions config;
    VslStorageReplica* replica;
    VslPredictions* predictions;
    VslLivePacket* packet;
    VslLiveBytes bytes;
    VslLiveReceiveResult delivery;
    VslLiveAck ack;
    VslLiveScalar value;
    VslLiveString field = str("priority");
    OK(vsl_storage_options_init(&config, sizeof(config)));
    config.stream = 7;
    const char* dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = getenv("TEMP");
    if (!dir || !*dir) dir = getenv("TMP");
    if (!dir || !*dir) dir = ".";
    size_t dlen = strlen(dir);
    const char* sep = (dlen > 0 && (dir[dlen - 1] == '/' || dir[dlen - 1] == '\\')) ? "" : "/";
    char path[256];
    for (unsigned i = 0; i < 100; ++i) {
        int n = snprintf(path, sizeof path, "%s%sprediction-%llu-%u.sqlite",
                         dir, sep, (unsigned long long)time(NULL), i);
        CHECK(n > 0 && n < (int)sizeof path);
        FILE* file = fopen(path, "wbx");
        if (file) {
            CHECK(fclose(file) == 0);
            config.path = str(path);
            break;
        }
    }
    CHECK(config.path.size);
    VslStorageLimits limits;
    OK(vsl_storage_limits_init(&limits, sizeof(limits)));
    limits.checkpoint_bytes = 1024;
    OK(vsl_storage_replica_open_ex(&config, schema, &limits, &replica));
    const VslReplicaView* view = vsl_storage_replica_view(replica);
    CHECK(view && !vsl_storage_replica_view(NULL));
    OK(vsl_predictions_create(&predictions));
    OK(vsl_live_publisher_checkpoint(pub, &packet));
    OK(vsl_live_packet_bytes(packet, &bytes));
    OK(vsl_storage_replica_receive(replica, bytes, &delivery));
    CHECK(delivery.delivery == VSL_LIVE_APPLIED);
    vsl_live_packet_destroy(packet);
    OK(vsl_replica_view_ack(view, &ack));
    CHECK(ack.revision == 1 && ack.cursor == 10);
    VslPredictionRequest req = request(101, ack.revision);
    VslPredictionReceipt applied = receipt(VSL_PREDICTION_APPLIED, 2, 20);
    OK(vsl_predictions_predict_view(predictions, view, &req, 1, field, integer(99)));
    OK(vsl_predictions_resolve_view(predictions, view, &req, &applied));
    OK(vsl_predictions_get_view(predictions, view, 1, field, &value));
    CHECK(value.integer == 99 && result(predictions, 101).active);
    OK(vsl_storage_replica_get(replica, 1, field, &value));
    CHECK(value.integer == 0);
    OK(vsl_live_changes_clear(edits));
    OK(vsl_live_changes_set(edits, 1, field, integer(42)));
    OK(vsl_live_publisher_publish(pub, edits, 20, &packet));
    OK(vsl_live_packet_bytes(packet, &bytes));
    OK(vsl_storage_replica_receive(replica, bytes, &delivery));
    CHECK(delivery.delivery == VSL_LIVE_APPLIED);
    vsl_live_packet_destroy(packet);
    OK(vsl_predictions_reconcile_view(predictions, view));
    OK(vsl_predictions_get_view(predictions, view, 1, field, &value));
    CHECK(value.integer == 42 && !result(predictions, 101).active);
    OK(vsl_replica_view_ack(view, &ack));
    CHECK(ack.revision == 2 && ack.cursor == 20);
    req = request(102, ack.revision);
    applied = receipt(VSL_PREDICTION_APPLIED, 3, 30);
    OK(vsl_predictions_predict_view(predictions, view, &req, 1, field, integer(7)));
    OK(vsl_predictions_resolve_view(predictions, view, &req, &applied));
    char large[2048] = {0};
    VslLiveScalar title = {VSL_LIVE_STRING, 0, 0, {large, sizeof large}};
    OK(vsl_live_changes_clear(edits));
    OK(vsl_live_changes_set(edits, 1, str("title"), title));
    OK(vsl_live_publisher_publish(pub, edits, 30, &packet));
    OK(vsl_live_packet_bytes(packet, &bytes));
    OK(vsl_storage_replica_receive(replica, bytes, &delivery));
    CHECK(delivery.delivery == VSL_LIVE_RESYNC && delivery.reason == VSL_LIVE_BUDGET_EXCEEDED);
    vsl_live_packet_destroy(packet);
    OK(vsl_storage_replica_received_ack(replica, &ack));
    CHECK(ack.revision == 3);
    OK(vsl_replica_view_ack(view, &ack));
    CHECK(ack.revision == 2);
    OK(vsl_predictions_reconcile_view(predictions, view));
    OK(vsl_predictions_get_view(predictions, view, 1, field, &value));
    CHECK(value.integer == 7 && result(predictions, 102).active);
    vsl_storage_replica_destroy(replica);
    OK(vsl_storage_replica_open(&config, schema, &replica));
    view = vsl_storage_replica_view(replica);
    OK(vsl_replica_view_ack(view, &ack));
    CHECK(ack.revision == 2 && ack.cursor == 20);
    OK(vsl_predictions_reconcile_view(predictions, view));
    OK(vsl_predictions_get_view(predictions, view, 1, field, &value));
    CHECK(value.integer == 7 && result(predictions, 102).active);
    OK(vsl_storage_replica_get(replica, 1, field, &value));
    CHECK(value.integer == 42);
    vsl_storage_replica_destroy(replica);
    vsl_predictions_destroy(predictions);
    CHECK(remove(path) == 0);
    char sidecar[320];
    if (snprintf(sidecar, sizeof sidecar, "%s-wal", path) > 0) remove(sidecar);
    if (snprintf(sidecar, sizeof sidecar, "%s-shm", path) > 0) remove(sidecar);
}
#endif

int main(void) {
    const char text[] = "Task : Row { priority = 0, title = \"\", weight = 0.5 }";
    VslModel* model = vsl_model_parse_text(text, sizeof(text) - 1, NULL);
    VslLiveSchema* schema = NULL;
    VslLivePublisher* pub = NULL;
    VslLiveReplica* sub = NULL;
    VslLiveChanges* edits = NULL;
    VslLivePacket* packet = NULL;
    VslPredictions* p = NULL;
    VslLiveInstance rows[] = {{1, {"Task", 4}}, {2, {"Task", 4}}};
    VslLiveString field = str("priority");
    VslLiveScalar value;
    VslLiveAck ack;
    uint64_t count = 0;
    CHECK(model);
    OK(vsl_live_schema_from_model(model, &schema));
    vsl_model_destroy(model);
    OK(vsl_live_publisher_create(schema, 7, 1, NULL, &pub));
    OK(vsl_live_replica_create(schema, 7, &sub));
    OK(vsl_live_changes_create(&edits));
    OK(vsl_live_changes_splice(edits, str("queue"), 0, 0, rows, 2));
    OK(vsl_live_publisher_publish(pub, edits, 10, &packet));
    vsl_live_packet_destroy(packet);
    OK(vsl_live_publisher_checkpoint(pub, &packet));
    deliver(sub, packet);
    OK(vsl_predictions_create(&p));
    const VslReplicaView* view = vsl_live_replica_view(sub);
    CHECK(view && !vsl_live_replica_view(NULL));
    CHECK(vsl_replica_view_ack(NULL, &ack) == VSL_LIVE_INVALID_ARGUMENT);
    CHECK(vsl_predictions_reconcile_view(p, NULL) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_replica_view_ack(view, &ack));
    CHECK(ack.stream == 7 && ack.revision == 1);

    VslPredictionRequest first = request(100, 1), later = request(101, 1), bad = request(102, 0);
    CHECK(vsl_predictions_predict(p, sub, &bad, 1, field, integer(1)) == VSL_LIVE_INVALID_ARGUMENT);
    CHECK(vsl_live_last_error()[0]);
    bad = first;
    bad.version++;
    CHECK(vsl_predictions_predict(p, sub, &bad, 1, field, integer(1)) == VSL_LIVE_UNSUPPORTED_VERSION);
    bad.struct_size = 4;
    CHECK(vsl_predictions_predict(p, sub, &bad, 1, field, integer(1)) == VSL_LIVE_INVALID_ARGUMENT);
    CHECK(vsl_predictions_predict(p, sub, &first, 1, str("title"), integer(1)) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_predictions_count(p, &count));
    CHECK(count == 0);
    OK(vsl_predictions_predict(p, sub, &first, 1, field, integer(11)));
    CHECK(vsl_predictions_predict(p, sub, &first, 1, field, integer(12)) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_predictions_predict(p, sub, &later, 1, field, integer(13)));
    CHECK(display(p, sub) == 13);
    OK(vsl_predictions_get_view(p, view, 1, field, &value));
    CHECK(value.integer == 13);
    OK(vsl_live_replica_get(sub, 1, field, &value));
    CHECK(value.integer == 0);
    VslPredictionReceipt rejected = receipt(VSL_PREDICTION_REJECTED, 0, 0);
    rejected.reason_code = 42;
    OK(vsl_predictions_resolve(p, sub, &later, &rejected));
    OK(vsl_predictions_resolve(p, sub, &later, &rejected));
    CHECK(display(p, sub) == 11 && result(p, 101).reason_code == 42);
    CHECK(vsl_predictions_forget(p, 100) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_predictions_forget(p, 101));
    CHECK(vsl_predictions_resolve(p, sub, &later, &rejected) == VSL_LIVE_NOT_FOUND);

    VslPredictionReceipt accepted = receipt(VSL_PREDICTION_ACCEPTED, 0, 0);
    OK(vsl_predictions_resolve(p, sub, &first, &accepted));
    OK(vsl_live_changes_clear(edits));
    OK(vsl_live_changes_set(edits, 1, field, integer(8)));
    OK(vsl_live_publisher_publish(pub, edits, 20, &packet));
    deliver(sub, packet);
    OK(vsl_predictions_reconcile(p, sub));
    CHECK(display(p, sub) == 11 && result(p, 100).status == VSL_PREDICTION_ACCEPTED);
    VslPredictionReceipt applied = receipt(VSL_PREDICTION_APPLIED, 3, 35);
    bad = first;
    bad.expected_epoch++;
    CHECK(vsl_predictions_resolve(p, sub, &bad, &applied) == VSL_LIVE_INVALID_ARGUMENT);
    OK(vsl_predictions_resolve(p, sub, &first, &applied));
    OK(vsl_predictions_resolve(p, sub, &first, &accepted));
    CHECK(result(p, 100).active && display(p, sub) == 11);
    OK(vsl_live_publisher_publish(pub, edits, 35, &packet));
    deliver(sub, packet);
    OK(vsl_predictions_reconcile(p, sub));
    OK(vsl_predictions_resolve(p, sub, &first, &applied));
    CHECK(vsl_predictions_resolve(p, sub, &first, &rejected) == VSL_LIVE_INVALID_ARGUMENT);
    CHECK(!result(p, 100).active && display(p, sub) == 8);
    OK(vsl_live_replica_ack(sub, &ack));
    CHECK(ack.revision == 3 && ack.cursor == 35);

    VslPredictionRequest text_req = request(103, 3), float_req = request(104, 3);
    char title[] = "draft";
    value.kind = VSL_LIVE_STRING;
    value.text = str(title);
    OK(vsl_predictions_predict(p, sub, &text_req, 1, str("title"), value));
    title[0] = 'X';
    OK(vsl_predictions_get(p, sub, 1, str("title"), &value));
    CHECK(value.text.size == 5 && memcmp(value.text.data, "draft", 5) == 0);
    VslPredictionReceipt expired = receipt(VSL_PREDICTION_EXPIRED, 0, 0);
    OK(vsl_predictions_resolve(p, sub, &text_req, &expired));
    CHECK(memcmp(value.text.data, "draft", 5) == 0 && !result(p, 103).active);
    value.kind = VSL_LIVE_FLOAT;
    value.real = 1.25;
    OK(vsl_predictions_predict(p, sub, &float_req, 1, str("weight"), value));
    OK(vsl_predictions_get(p, sub, 1, str("weight"), &value));
    CHECK(value.kind == VSL_LIVE_FLOAT && value.real == 1.25);
    VslPredictionReceipt superseded = receipt(VSL_PREDICTION_SUPERSEDED, 0, 0);
    OK(vsl_predictions_resolve(p, sub, &float_req, &superseded));
    CHECK(!result(p, 104).active);

    VslPredictionRequest removed = request(105, 3), conflict = request(106, 3);
    OK(vsl_predictions_predict(p, sub, &removed, 1, field, integer(15)));
    OK(vsl_predictions_predict(p, sub, &conflict, 1, field, integer(16)));
    VslPredictionReceipt remote = receipt(VSL_PREDICTION_CONFLICT, 3, 35);
    OK(vsl_predictions_resolve(p, sub, &conflict, &remote));
    CHECK(result(p, 106).conflict_reason == VSL_PREDICTION_REASON_REMOTE_CONFLICT);
    VslPredictionRequest late = request(107, 3), mismatch = request(108, 3);
    OK(vsl_predictions_predict(p, sub, &late, 2, field, integer(7)));
    OK(vsl_predictions_predict(p, sub, &mismatch, 2, field, integer(8)));
    applied = receipt(VSL_PREDICTION_APPLIED, 4, 51);
    OK(vsl_predictions_resolve(p, sub, &mismatch, &applied));
    OK(vsl_live_changes_clear(edits));
    OK(vsl_live_changes_splice(edits, str("queue"), 0, 1, NULL, 0));
    OK(vsl_live_publisher_publish(pub, edits, 50, &packet));
    deliver(sub, packet);
    OK(vsl_predictions_reconcile(p, sub));
    CHECK(result(p, 105).conflict_reason == VSL_PREDICTION_REASON_MISSING_INSTANCE_OR_FIELD);
    CHECK(result(p, 108).conflict_reason == VSL_PREDICTION_REASON_CURSOR_MISMATCH);
    CHECK(result(p, 107).active);
    applied = receipt(VSL_PREDICTION_APPLIED, 4, 50);
    OK(vsl_predictions_resolve(p, sub, &late, &applied));
    CHECK(!result(p, 107).active);
    OK(vsl_predictions_count(p, &count));
    CHECK(count == 7);
    VslPredictionResult item = result(p, 100);
    OK(vsl_predictions_at(p, 3, &item));
    CHECK(item.request_id == 105 && !item.active);
    CHECK(vsl_predictions_at(p, count, &item) == VSL_LIVE_INVALID_ARGUMENT);
    VslPredictionRequest previous = request(109, 4);
    OK(vsl_predictions_predict(p, sub, &previous, 2, field, integer(7)));
    vsl_live_publisher_destroy(pub);
    OK(vsl_live_publisher_create(schema, 7, 2, NULL, &pub));
    OK(vsl_live_publisher_checkpoint(pub, &packet));
    deliver(sub, packet);
    OK(vsl_predictions_reconcile(p, sub));
    CHECK(result(p, 109).conflict_reason == VSL_PREDICTION_REASON_EPOCH_CHANGED);
    OK(vsl_predictions_resolve(p, sub, &previous, &rejected));
    CHECK(result(p, 109).status == VSL_PREDICTION_CONFLICT);
    vsl_predictions_destroy(p);
    vsl_live_replica_destroy(sub);
    vsl_live_publisher_destroy(pub);
#ifdef VSL_TEST_STORAGE_PREDICTIONS
    OK(vsl_live_publisher_create(schema, 7, 1, NULL, &pub));
    OK(vsl_live_changes_clear(edits));
    OK(vsl_live_changes_splice(edits, str("queue"), 0, 0, rows, 2));
    OK(vsl_live_publisher_publish(pub, edits, 10, &packet));
    vsl_live_packet_destroy(packet);
    persistent_prediction(schema, pub, edits);
    vsl_live_publisher_destroy(pub);
#endif
    vsl_live_changes_destroy(edits);
    vsl_live_schema_destroy(schema);
    return 0;
}
