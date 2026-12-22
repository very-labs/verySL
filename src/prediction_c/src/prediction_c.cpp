#include "vsl/vsl_prediction_c.h"
#include "vsl/live/predictions.hpp"
#include "bridge.hpp"
#include "replica_view.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::live_c;

template<class T> void validate(const T* value) {
    require(value && value->struct_size >= sizeof(T), "prediction structure too small");
    if (value->version != VSL_PREDICTION_VERSION)
        throw Failure{VSL_LIVE_UNSUPPORTED_VERSION, "unsupported prediction version"};
}

struct Record {
    VslPredictionResult result{};
    u64 id;
    std::string field;
    size_t kind;
    u64 base_cursor;
};

void check_replica(const VslPredictionResult& r, live::Ack ack) {
    require(ack.stream == r.stream && (ack.epoch > r.expected_epoch ||
            (ack.epoch == r.expected_epoch && ack.revision >= r.expected_revision)));
}

void advance(const Record& record, const live::Replica& replica, VslPredictionResult& next) {
    const auto ack = replica.ack();
    check_replica(next, ack);
    if (ack.epoch != next.expected_epoch) {
        next.conflict_reason = VSL_PREDICTION_REASON_EPOCH_CHANGED;
    } else {
        try {
            if (replica.view().get(record.id, record.field).index() != record.kind)
                next.conflict_reason = VSL_PREDICTION_REASON_TYPE_CHANGED;
        } catch (const std::out_of_range&) {
            next.conflict_reason = VSL_PREDICTION_REASON_MISSING_INSTANCE_OR_FIELD;
        }
        if (!next.conflict_reason && next.status == VSL_PREDICTION_APPLIED) {
            if (ack.revision == next.result_revision && ack.cursor == next.result_cursor) next.active = 0;
            else if (ack.revision > next.result_revision && ack.cursor > next.result_cursor) next.active = 0;
            else if (ack.revision >= next.result_revision || ack.cursor >= next.result_cursor)
                next.conflict_reason = VSL_PREDICTION_REASON_CURSOR_MISMATCH;
        }
    }
    if (next.conflict_reason) {
        next.status = VSL_PREDICTION_CONFLICT;
        next.active = 0;
    }
}

void write_result(VslPredictionResult* out, const VslPredictionResult& result) {
    validate(out);
    const auto capacity = out->struct_size;
    *out = result;
    out->struct_size = capacity;
}
} // namespace

struct VslPredictions {
    vsl::live::Predictions overlay;
    vsl::compose::Scalar borrowed;
    std::vector<Record> records;

    size_t index(uint64_t request) const {
        auto it = std::find_if(records.begin(), records.end(), [=](const Record& r) {
            return r.result.request_id == request;
        });
        if (it == records.end()) throw Failure{VSL_LIVE_NOT_FOUND, "unknown prediction request"};
        return static_cast<size_t>(it - records.begin());
    }

    void commit(Record& record, const VslPredictionResult& result) {
        if (record.result.active && !result.active) overlay.resolve(result.request_id);
        record.result = result;
    }
};

extern "C" {
VslLiveStatus vsl_predictions_create(VslPredictions** out) {
    return guard([&] {
        require(out);
        *out = nullptr;
        *out = new VslPredictions;
    });
}

void vsl_predictions_destroy(VslPredictions* p) { delete p; }

VslLiveStatus vsl_predictions_predict(VslPredictions* p, const VslLiveReplica* sub,
                                      const VslPredictionRequest* request, uint64_t id,
                                      VslLiveString field, VslLiveScalar value) {
    return vsl_predictions_predict_view(p, vsl_live_replica_view(sub), request, id, field, value);
}

VslLiveStatus vsl_predictions_predict_view(VslPredictions* p, const VslReplicaView* sub,
                                           const VslPredictionRequest* request, uint64_t id,
                                           VslLiveString field, VslLiveScalar value) {
    return guard([&] {
        require(p && sub && id);
        validate(request);
        const auto current = applied(sub).ack();
        require(request->request_id && current.stream == request->stream && current.epoch &&
                current.epoch == request->expected_epoch && current.revision == request->expected_revision);
        for (const auto& r : p->records) {
            if (r.result.request_id == request->request_id) throw std::invalid_argument("duplicate prediction ID");
        }
        auto edit = compose::SetField{id, str(field), scalar(value)};
        VslPredictionResult result{};
        result.version = VSL_PREDICTION_VERSION;
        result.request_id = request->request_id;
        result.stream = current.stream;
        result.expected_epoch = current.epoch;
        result.expected_revision = current.revision;
        result.active = 1;
        p->records.push_back({result, id, edit.field, edit.value.index(), current.cursor});
        try {
            p->overlay.predict(applied(sub), result.request_id, std::move(edit));
        } catch (...) {
            p->records.pop_back();
            throw;
        }
    });
}

VslLiveStatus vsl_predictions_get(VslPredictions* p, const VslLiveReplica* sub, uint64_t id,
                                  VslLiveString field, VslLiveScalar* out) {
    return vsl_predictions_get_view(p, vsl_live_replica_view(sub), id, field, out);
}

VslLiveStatus vsl_predictions_get_view(VslPredictions* p, const VslReplicaView* sub, uint64_t id,
                                       VslLiveString field, VslLiveScalar* out) {
    return guard([&] {
        require(p && sub && out);
        p->borrowed = p->overlay.get(applied(sub), id, str(field));
        *out = scalar(p->borrowed);
    });
}

VslLiveStatus vsl_predictions_resolve(VslPredictions* p, const VslLiveReplica* sub,
                                     const VslPredictionRequest* request, const VslPredictionReceipt* receipt) {
    return vsl_predictions_resolve_view(p, vsl_live_replica_view(sub), request, receipt);
}

VslLiveStatus vsl_predictions_resolve_view(VslPredictions* p, const VslReplicaView* sub,
                                          const VslPredictionRequest* request, const VslPredictionReceipt* receipt) {
    return guard([&] {
        require(p && sub);
        validate(request);
        validate(receipt);
        require(receipt->status >= VSL_PREDICTION_ACCEPTED && receipt->status <= VSL_PREDICTION_EXPIRED);
        auto& record = p->records[p->index(request->request_id)];
        auto next = record.result;
        require(request->stream == next.stream && request->expected_epoch == next.expected_epoch &&
                request->expected_revision == next.expected_revision, "receipt identity mismatch");
        check_replica(next, applied(sub).ack());
        if (next.conflict_reason && next.conflict_reason != VSL_PREDICTION_REASON_REMOTE_CONFLICT) return;
        if (applied(sub).ack().epoch != next.expected_epoch && next.active) {
            advance(record, applied(sub), next);
            p->commit(record, next);
            return;
        }
        if (next.status >= VSL_PREDICTION_APPLIED || next.status == receipt->status) {
            if (next.status != VSL_PREDICTION_ACCEPTED && receipt->status == VSL_PREDICTION_ACCEPTED) return;
            if (next.status != receipt->status || next.reason_code != receipt->reason_code ||
                next.result_revision != receipt->result_revision || next.result_cursor != receipt->result_cursor)
                throw std::invalid_argument("inconsistent prediction receipt");
            if (!next.active) return;
        }
        next.status = receipt->status;
        next.reason_code = receipt->reason_code;
        next.result_revision = receipt->result_revision;
        next.result_cursor = receipt->result_cursor;
        if (next.status == VSL_PREDICTION_APPLIED)
            require(next.result_revision > next.expected_revision && next.result_cursor > record.base_cursor);
        if (next.status >= VSL_PREDICTION_REJECTED) {
            next.active = 0;
            if (next.status == VSL_PREDICTION_CONFLICT) next.conflict_reason = VSL_PREDICTION_REASON_REMOTE_CONFLICT;
        } else {
            advance(record, applied(sub), next);
        }
        p->commit(record, next);
    });
}

VslLiveStatus vsl_predictions_reconcile(VslPredictions* p, const VslLiveReplica* sub) {
    return vsl_predictions_reconcile_view(p, vsl_live_replica_view(sub));
}

VslLiveStatus vsl_predictions_reconcile_view(VslPredictions* p, const VslReplicaView* sub) {
    return guard([&] {
        require(p && sub);
        // Validate and stage all reads before removing any overlay entries.
        std::vector<std::pair<Record*, VslPredictionResult>> changed;
        for (auto& record : p->records) {
            if (!record.result.active) continue;
            auto next = record.result;
            advance(record, applied(sub), next);
            if (!next.active) changed.emplace_back(&record, next);
        }
        for (auto& [record, next] : changed) p->commit(*record, next);
    });
}

VslLiveStatus vsl_predictions_count(const VslPredictions* p, uint64_t* out) {
    return guard([&] {
        require(p && out);
        *out = p->records.size();
    });
}

VslLiveStatus vsl_predictions_at(const VslPredictions* p, uint64_t index, VslPredictionResult* out) {
    return guard([&] {
        require(p && index < p->records.size());
        write_result(out, p->records[static_cast<size_t>(index)].result);
    });
}

VslLiveStatus vsl_predictions_result(const VslPredictions* p, uint64_t request_id, VslPredictionResult* out) {
    return guard([&] {
        require(p);
        write_result(out, p->records[p->index(request_id)].result);
    });
}

VslLiveStatus vsl_predictions_forget(VslPredictions* p, uint64_t request_id) {
    return guard([&] {
        require(p);
        const auto index = p->index(request_id);
        require(!p->records[index].result.active, "prediction is still active");
        p->records.erase(p->records.begin() + static_cast<std::ptrdiff_t>(index));
    });
}
} // extern "C"
