#pragma once

#include "vsl/model/arena.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::sema {

/// A resolved entity with its identity.
struct EntityId {
    std::string uid;             // explicit `#[Uid{ id = "..." }]`, empty when absent
    std::string canonical_path;  // current address; NOT rename-stable
    u32 entry_id = 0;
    /// True when `uid` came from an explicit decorator. Only explicit UIDs can
    /// be followed across a rename; a path-derived fallback cannot.
    bool explicit_uid = false;
};

/// One entry in canonical pre-order, with L3-compatible naming.
struct WalkEntry {
    std::string canonical_path;
    u32 entry_id = 0;
};

/// Canonical pre-order shared by the graph, UID and ABI projections.
/// Object members use names; list items use their zero-based `#N` position.
std::vector<WalkEntry> walk_entries(const Model& m);

struct UidOptions {
    std::string decorator = "Uid";  // decorator Type name to read
    std::string field = "id";       // bag field holding the id
};

enum class RenameKind : u8 { Renamed, Added, Removed };

struct RenameEvent {
    RenameKind kind = RenameKind::Renamed;
    std::string uid;
    std::string from_path;
    std::string to_path;
};

struct UidAssignOptions {
    UidOptions uid;            // decorator / field names to write
    std::string prefix = "u";  // generated ids start with this
    /// Re-assign entries that already carry a UID. Off keeps the function
    /// idempotent, so running it twice never rewrites established identity.
    bool overwrite = false;
};

struct UidAssignResult {
    u32 assigned = 0;     // entries that received a generated UID
    u32 existing = 0;     // entries that already had one and were left alone
    u32 collisions = 0;   // generated ids that had to be disambiguated
    std::string error;
};

/// Persist deterministic `#[Uid{ id = "..." }]` values from paths and subtree hashes.
/// Once assigned, an explicit UID survives moves, renames and reordering.
UidAssignResult ensure_uids(Model& m, const UidAssignOptions& opts = {});

/// Index of stable entity identities for one Model.
class UidIndex {
public:
    void build(const Model& m, const UidOptions& opts = {});

    const EntityId* find_by_uid(std::string_view uid) const;
    const EntityId* find_by_path(std::string_view canonical_path) const;
    const std::vector<EntityId>& entities() const { return entities_; }

    /// Entities that carry an explicit `#[Uid]`.
    std::vector<const EntityId*> explicit_entities() const;

    /// Compare two revisions and report what happened to each explicit UID.
    /// A UID present in both with a different path is a rename.
    static std::vector<RenameEvent> detect_renames(const UidIndex& before, const UidIndex& after);

private:
    std::vector<EntityId> entities_;
    std::unordered_map<std::string, size_t> by_uid_;
    std::unordered_map<std::string, size_t> by_path_;
};

}  // namespace vsl::sema
