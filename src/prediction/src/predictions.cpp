#include "vsl/live/predictions.hpp"
#include <algorithm>
#include <stdexcept>

namespace vsl::live {
using namespace compose;
void Predictions::predict(const Replica& replica, u64 request, SetField edit) {
    auto ack = replica.ack();
    if (!pending_.empty() && (ack.stream != stream_ || ack.epoch != epoch_))
        throw std::logic_error("reconcile predictions before changing generation");
    if (!request || replica.view().get(edit.id, edit.field).index() != edit.value.index() ||
        std::any_of(pending_.begin(), pending_.end(), [=](const auto& p) { return p.request == request; }))
        throw std::invalid_argument("invalid prediction");
    pending_.push_back({request, std::move(edit)});
    stream_ = ack.stream;
    epoch_ = ack.epoch;
}
void Predictions::resolve(u64 request) {
    std::erase_if(pending_, [=](const auto& p) { return p.request == request; });
}
std::vector<u64> Predictions::reconcile(const Replica& replica) {
    std::vector<u64> conflicts;
    const auto ack = replica.ack();
    conflicts.reserve(pending_.size());
    std::erase_if(pending_, [&](const auto& p) {
        try {
            if (ack.stream == stream_ && ack.epoch == epoch_ &&
                replica.view().get(p.edit.id, p.edit.field).index() == p.edit.value.index()) return false;
        } catch (const std::out_of_range&) {}
        conflicts.push_back(p.request);
        return true;
    });
    return conflicts;
}
Scalar Predictions::get(const Replica& replica, u64 id, std::string_view field) const {
    auto value = replica.view().get(id, field);
    if (replica.ack().stream != stream_ || replica.ack().epoch != epoch_) return value;
    for (auto it = pending_.rbegin(); it != pending_.rend(); ++it)
        if (it->edit.id == id && it->edit.field == field && it->edit.value.index() == value.index())
            return it->edit.value;
    return value;
}
} // namespace vsl::live
