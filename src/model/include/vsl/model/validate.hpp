#pragma once

#include "vsl/model/arena.hpp"

#include <string>

namespace vsl {

/// Limits applied while validating a model.
///
/// A flat arena can describe a cycle (an entry whose body contains that entry) or a
/// very deep chain, and both make a naive traversal run out of stack. The limits turn
/// that into a reported failure instead, the same shape FlatBuffers' Verifier uses for
/// untrusted buffers: an explicit depth ceiling and a total node budget.
struct ValidateLimits {
    static constexpr u64 offline_max_nodes = 8'000'000;

    u32 max_depth = 8192;
    u64 max_nodes = 4'000'000;
    /// When true, also cycle/depth-check every record in the arenas even if
    /// `root_entries` is empty (needed for Patch::payload_arena).
    bool check_all_records = false;
    bool fragment_roots = false;
};

struct ValidateReport {
    bool ok = true;
    std::string error;
    /// Nodes actually visited; useful to size the limits or to spot a sparse model.
    u64 visited = 0;
    u32 deepest = 0;
};

/// Check that every id in `m` is in range and that the reachable structure is a tree
/// of bounded depth and size.
///
/// This is the public entry point for "is this model safe to walk". Decoding already
/// rejects a malformed container, but a model built in memory, or one produced by a
/// codec that trusted its input, can still hold an out-of-range id or a cycle.
ValidateReport validate(const Model& m, ValidateLimits limits = {});

/// Convenience overload that also fills `error` (empty when the model is valid).
bool validate(const Model& m, std::string* error, ValidateLimits limits = {});

}  // namespace vsl
