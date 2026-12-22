#pragma once

#include "vsl/model/arena.hpp"
#include <stdexcept>
#include <vector>

namespace vsl::sema {
inline std::vector<u32> projected_mounts(const Model& m, const EntryRec& entry) {
    try {
        return m.expanded_mounts(entry.mounts_off, entry.mounts_cnt);
    } catch (const std::invalid_argument&) {
    } catch (const std::length_error&) {
    }
    const auto first = m.chld.begin() + entry.mounts_off;
    return {first, first + entry.mounts_cnt};
}
}
