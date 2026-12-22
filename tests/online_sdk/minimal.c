#include <vsl/vsl_c.h>
#include <vsl/vsl_live_c.h>
#include <stdio.h>

#define TRY(call) do { if ((call) != VSL_LIVE_OK) { puts(vsl_live_last_error()); goto cleanup; } } while (0)

int main(void) {
    const char source[] = "Item : Row { body = \"\" }";
    VslModel *model = vsl_model_parse_text(source, sizeof source - 1, NULL);
    if (!model) return 1;
    VslLiveSchema *schema = NULL;
    VslLivePublisher *publisher = NULL;
    VslLiveReplica *replica = NULL;
    VslLiveChanges *changes = NULL;
    VslLivePacket *base = NULL, *delta = NULL;
    VslLiveInstance row = {1, {"Item", 4}};
    VslLiveString rows = {"rows", 4};
    VslLiveBytes bytes;
    VslLiveReceiveResult received;
    int result = 1;
    TRY(vsl_live_schema_from_model(model, &schema));
    TRY(vsl_live_publisher_create(schema, 1, 1, NULL, &publisher));
    TRY(vsl_live_replica_create(schema, 1, &replica));
    TRY(vsl_live_publisher_checkpoint(publisher, &base));
    TRY(vsl_live_packet_bytes(base, &bytes));
    TRY(vsl_live_replica_receive(replica, bytes, NULL, &received));
    if (received.delivery != VSL_LIVE_APPLIED) goto cleanup;
    TRY(vsl_live_changes_create(&changes));
    TRY(vsl_live_changes_splice(changes, rows, 0, 0, &row, 1));
    TRY(vsl_live_publisher_publish(publisher, changes, 1, &delta));
    TRY(vsl_live_packet_bytes(delta, &bytes));
    TRY(vsl_live_replica_receive(replica, bytes, NULL, &received));
    if (received.delivery == VSL_LIVE_APPLIED && received.current.revision == 1) result = 0;
cleanup:
    vsl_live_packet_destroy(delta);
    vsl_live_packet_destroy(base);
    vsl_live_changes_destroy(changes);
    vsl_live_replica_destroy(replica);
    vsl_live_publisher_destroy(publisher);
    vsl_live_schema_destroy(schema);
    vsl_model_destroy(model);
    return result;
}
