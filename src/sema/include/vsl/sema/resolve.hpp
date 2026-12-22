#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::sema {

/// Document-scoped reference resolution.
///
/// Mirrors the L3 scope rules: a bare ref walks enclosing scopes upward,
/// `.Member` starts at the entry's own scope, `..Parent` at the outer scope,
/// `../P` climbs `up_levels`, and absolute / `./` refs resolve directly.
/// Paths use the same naming as the scope tree, so a resolved path matches the
/// `Graph` path of the target Entry.
///
/// This is deliberately document-local: a cross-package reference cannot be
/// resolved without a Workspace, and `resolve` reports that by returning false
/// rather than guessing.
class LocalResolver {
public:
    explicit LocalResolver(const Model& m);

    /// Canonical path of the Entry `ref_id` points at when read from
    /// `from_path`. Returns false when the target is not in this document.
    bool resolve(std::string_view from_path, u32 ref_id, std::string& out) const;

    bool has(std::string_view canonical_path) const;
    const std::unordered_map<std::string, u32>& by_path() const { return by_path_; }

    /// Reference segments retain quoted names and standalone list indices.
    static std::vector<std::string> ref_segments(const Model& m, u32 ref_id);

private:
    const Model& m_;
    std::unordered_map<std::string, u32> by_path_;
};

}  // namespace vsl::sema
