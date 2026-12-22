#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/sema/uid.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::vcs {

/// One dependency edge observed inside a single document at one revision.
struct DependencyEdge {
    std::string from_uid;   // explicit `#[Uid]` of the source entry, empty when absent
    std::string from_path;  // canonical path of the source entry ("" for package-level)
    /// Canonical path of the target when it resolves inside the same document,
    /// otherwise the reference exactly as written (e.g. a cross-package ref).
    std::string to_path;
    std::string link_kind;  // "using" | "head" | "type" | "value" | "eval" | "decorator"
    bool resolved = false;  // true when to_path is a canonical path in this document
};

/// Extract every cross-entry / cross-package reference in one document.
/// Paths follow the same naming rules as the L3 scope tree.
std::vector<DependencyEdge> extract_dependencies(const Model& m);

struct RevisionRecord {
    int64_t rev_id = 0;
    /// document path -> extracted edges
    std::unordered_map<std::string, std::vector<DependencyEdge>> docs;
    /// document path -> UID index
    std::unordered_map<std::string, sema::UidIndex> uids;

    /// source path -> edges leaving it, and target path -> edges entering it.
    ///
    /// Built once at ingest. Without these, every as-of query scanned every
    /// edge of every document in the revision, so a tool asking about N paths
    /// paid O(N x total edges).
    std::unordered_map<std::string, std::vector<const DependencyEdge*>> by_from;
    std::unordered_map<std::string, std::vector<const DependencyEdge*>> by_to;

    RevisionRecord() = default;
    RevisionRecord(RevisionRecord&&) noexcept = default;
    RevisionRecord& operator=(RevisionRecord&&) noexcept = default;
    RevisionRecord(const RevisionRecord& other)
        : rev_id(other.rev_id), docs(other.docs), uids(other.uids) {
        rebuild_edge_indices();
    }
    RevisionRecord& operator=(const RevisionRecord& other) {
        if (this == &other) return *this;
        rev_id = other.rev_id;
        docs = other.docs;
        uids = other.uids;
        rebuild_edge_indices();
        return *this;
    }

    void rebuild_edge_indices() {
        by_from.clear();
        by_to.clear();
        for (const auto& [_, edges] : docs) {
            for (const auto& e : edges) {
                by_from[e.from_path].push_back(&e);
                by_to[e.to_path].push_back(&e);
            }
        }
    }
};

/// Bi-temporal index over a sequence of revisions.
///
/// Supports "as of revision R" dependency queries and time-travel resolution of
/// an explicit UID across renames. Revisions are queried newest-first at or
/// before the requested id, so a UID that moved is resolved to where it lived
/// at that point in time.
class TemporalIndex {
public:
    /// Record one revision. `docs` maps document path -> Model.
    bool ingest(int64_t rev_id, const std::vector<std::pair<std::string, Model>>& docs);

    std::vector<int64_t> revisions() const;
    bool has_revision(int64_t rev_id) const;
    const RevisionRecord* find(int64_t rev_id) const;

    /// Edges whose SOURCE is `path` as of `rev_id`.
    std::vector<DependencyEdge> dependencies_as_of(std::string_view path, int64_t rev_id) const;

    /// Edges whose TARGET is `path` as of `rev_id`.
    std::vector<DependencyEdge> dependents_as_of(std::string_view path, int64_t rev_id) const;

    /// Canonical path of the entry carrying `uid` as of `rev_id`, following renames.
    /// Empty when the UID did not exist at or before that revision.
    std::optional<std::string> resolve_uid_as_of(std::string_view uid, int64_t rev_id) const;

    /// Revision ids at which `uid` changed path (rename events), oldest-first.
    std::vector<int64_t> rename_revisions(std::string_view uid) const;

    std::size_t revision_count() const { return records_.size(); }

private:
    /// Newest revision id <= rev_id, or 0 when none.
    int64_t floor_revision(int64_t rev_id) const;

    std::unordered_map<int64_t, RevisionRecord> records_;
};

}  // namespace vsl::vcs
