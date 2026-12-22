#pragma once
#include "vsl/live/sync.hpp"

namespace vsl::live {
// Local display only. Resolve requests after their authoritative revision arrives.
class Predictions {
public:
    void predict(const Replica&, u64 request, compose::SetField edit);
    void resolve(u64 request);
    std::vector<u64> reconcile(const Replica&);
    compose::Scalar get(const Replica&, u64 id, std::string_view field) const;
private:
    struct Pending { u64 request; compose::SetField edit; };
    std::vector<Pending> pending_;
    u64 stream_ = 0, epoch_ = 0;
};
} // namespace vsl::live
