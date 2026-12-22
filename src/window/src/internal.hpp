#pragma once
#include "vsl/window/window.hpp"

namespace vsl::window::detail {
inline constexpr std::size_t fixed_size = 8 + 1 + 11 * 8 + 4 + 8;
inline constexpr std::size_t row_size = 3 * 8 + 4;
inline Number text_hash(std::string_view s, Number hash = 14695981039346656037ULL) {
    for (unsigned char c : s) hash = (hash ^ c) * 1099511628211ULL;
    return hash;
}
inline Status compare(Identity a, Identity b) {
    if (a.collection != b.collection) return Status::WrongCollection;
    if (a.epoch != b.epoch) return Status::WrongEpoch;
    if (a.ordering != b.ordering) return Status::OrderingChanged;
    if (a.scope != b.scope) return Status::ScopeChanged;
    if (a.baseline != b.baseline) return Status::BaselineChanged;
    return Status::Applied;
}
inline void require(bool valid) {
    if (!valid) throw std::invalid_argument("invalid window data");
}
void validate(const Page&);
} // namespace vsl::window::detail
