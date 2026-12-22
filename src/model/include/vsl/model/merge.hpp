#pragma once

#include "vsl/model/arena.hpp"

#include <string>

namespace vsl {

/// One model assembled out of several.
///
/// The workspace use case is many files that each parse into their own Model and then
/// have to be inspected together: cross-file references, one root listing, one hash. A
/// plain clone of every entry would be enough to walk the result, but the pieces a
/// caller actually holds are roots and usings, so this is the unit the API takes.
struct MergeOptions {
    /// Carry the source's `using` clauses over (deduplicated by text).
    bool merge_usings = true;
    /// Append the source's root entries. Turn off to merge only the usings.
    bool merge_roots = true;
    /// Reject a package mismatch instead of silently keeping the destination's.
    bool require_same_package = true;
};

struct MergeReport {
    bool ok = true;
    std::string error;
    /// Root entries appended to the destination.
    u32 roots_added = 0;
    /// Using clauses appended (clauses already present are skipped).
    u32 usings_added = 0;
};

/// Clone everything reachable from `src` into `m` and append its roots and usings.
///
/// The clone goes through the same `clone_entry_from` used by the patch path, so the
/// merged model is a normal arena model: every id in range, no sharing with `src`, and
/// safe to hash, validate, print and diff. `m` is left untouched when the merge is
/// rejected.
MergeReport merge_from(Model& m, const Model& src, MergeOptions options = {});

/// Convenience overload that also fills `error`.
bool merge_from(Model& m, const Model& src, std::string* error,
                MergeOptions options = {});

}  // namespace vsl
