#pragma once

#include "vsl/live/sync.hpp"
#include "vsl/vsl_live_c.h"

namespace vsl::live_c {
inline const VslReplicaView* borrow(const live::Replica& replica) noexcept {
    return reinterpret_cast<const VslReplicaView*>(&replica);
}
inline const live::Replica& applied(const VslReplicaView* view) noexcept {
    return *reinterpret_cast<const live::Replica*>(view);
}
}
