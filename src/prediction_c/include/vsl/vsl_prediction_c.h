#ifndef VSL_PREDICTION_C_H
#define VSL_PREDICTION_C_H

#include <stdint.h>
#include "vsl/vsl_live_c.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VSL_PREDICTION_VERSION 1u
typedef struct VslPredictions VslPredictions;

enum {
    VSL_PREDICTION_PENDING = 0,
    VSL_PREDICTION_ACCEPTED = 1,
    VSL_PREDICTION_APPLIED = 2,
    VSL_PREDICTION_REJECTED = 3,
    VSL_PREDICTION_CONFLICT = 4,
    VSL_PREDICTION_SUPERSEDED = 5,
    VSL_PREDICTION_EXPIRED = 6
};

enum {
    VSL_PREDICTION_REASON_NONE = 0,
    VSL_PREDICTION_REASON_EPOCH_CHANGED = 1,
    VSL_PREDICTION_REASON_MISSING_INSTANCE_OR_FIELD = 2,
    VSL_PREDICTION_REASON_TYPE_CHANGED = 3,
    VSL_PREDICTION_REASON_CURSOR_MISMATCH = 4,
    VSL_PREDICTION_REASON_REMOTE_CONFLICT = 5
};

/* Initialize struct_size and version on every input and output structure. */
typedef struct VslPredictionRequest {
    uint32_t struct_size, version;
    uint64_t request_id, stream, expected_epoch, expected_revision;
} VslPredictionRequest;

typedef struct VslPredictionReceipt {
    uint32_t struct_size, version;
    uint32_t status, reason_code;
    uint64_t result_revision, result_cursor;
} VslPredictionReceipt;

typedef struct VslPredictionResult {
    uint32_t struct_size, version;
    uint64_t request_id, stream, expected_epoch, expected_revision;
    uint64_t result_revision, result_cursor;
    uint32_t status, reason_code, conflict_reason, active;
} VslPredictionResult;

/* Serialize access with the replica. Errors use vsl_live_last_error(). */
VslLiveStatus vsl_predictions_create(VslPredictions** out);
void vsl_predictions_destroy(VslPredictions* predictions);

/* All inputs are copied. A request ID stays reserved until forget. */
VslLiveStatus vsl_predictions_predict(VslPredictions*, const VslLiveReplica*, const VslPredictionRequest*,
                                      uint64_t id, VslLiveString field, VslLiveScalar value);
/* Returned text is borrowed until the next successful get or destruction. */
VslLiveStatus vsl_predictions_get(VslPredictions*, const VslLiveReplica*, uint64_t id,
                                  VslLiveString field, VslLiveScalar* out);
/* Accepted remains active. Applied requires a matching authoritative revision and cursor. */
VslLiveStatus vsl_predictions_resolve(VslPredictions*, const VslLiveReplica*, const VslPredictionRequest*,
                                      const VslPredictionReceipt*);
VslLiveStatus vsl_predictions_reconcile(VslPredictions*, const VslLiveReplica*);

/* Same contracts for borrowed Live or Storage views. No view is retained. */
VslLiveStatus vsl_predictions_predict_view(VslPredictions*, const VslReplicaView*, const VslPredictionRequest*,
                                           uint64_t id, VslLiveString field, VslLiveScalar value);
VslLiveStatus vsl_predictions_get_view(VslPredictions*, const VslReplicaView*, uint64_t id,
                                       VslLiveString field, VslLiveScalar* out);
VslLiveStatus vsl_predictions_resolve_view(VslPredictions*, const VslReplicaView*, const VslPredictionRequest*,
                                           const VslPredictionReceipt*);
VslLiveStatus vsl_predictions_reconcile_view(VslPredictions*, const VslReplicaView*);

/* Enumerate active and completed requests in submission order. Forget only completed ones. */
VslLiveStatus vsl_predictions_count(const VslPredictions*, uint64_t* out);
VslLiveStatus vsl_predictions_at(const VslPredictions*, uint64_t index, VslPredictionResult* out);
VslLiveStatus vsl_predictions_result(const VslPredictions*, uint64_t request_id, VslPredictionResult* out);
VslLiveStatus vsl_predictions_forget(VslPredictions*, uint64_t request_id);

#ifdef __cplusplus
}
#endif
#endif
