#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/vcs/version_store.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace vsl::vcs {

/// One layer in the mounted file system.
struct VfsMount {
    std::string prefix;  // e.g. "/Game", "/Schema"
    int priority = 0;    // higher priority shadows lower
    bool writable = false;
    std::shared_ptr<IVersionStore> store;
    /// Revision this layer is pinned to. 0 means "latest branch head" and is
    /// resolved lazily; a non-zero value gives a time-travel read.
    int64_t revision = 0;
};

/// Layered virtual file system over one or more `IVersionStore`s.
///
/// Higher-priority layers shadow lower ones. A tombstone in a layer hides the
/// path in every lower-priority layer without mutating them, so a writable
/// overlay can mask a read-only base.
class MountedVfs {
public:
    void mount(VfsMount m);
    bool unmount(std::string_view prefix);

    /// Mounts ordered by descending priority.
    std::vector<const VfsMount*> mounts() const;
    const VfsMount* find_mount(std::string_view prefix) const;

    /// Read `path` from the highest-priority layer that provides it and is not
    /// tombstoned above. Returns false when no layer provides it.
    bool read(std::string_view path, Model& out, std::string& err) const;

    bool exists(std::string_view path) const;

    /// Write into the highest-priority writable layer, creating a new revision
    /// there. Returns the new revision id, or 0 on failure.
    int64_t write(std::string_view path, const Model& m, std::string& err);

    /// Tombstone `path` in the top writable layer, hiding lower layers.
    bool remove(std::string_view path, std::string& err);

    bool is_tombstoned(std::string_view path) const;

    /// Union of visible paths under `prefix`, sorted, with higher layers winning.
    std::vector<std::string> list(std::string_view prefix) const;

private:
    /// Resolve the effective revision for a mount (0 = latest head).
    static int64_t effective_revision(const VfsMount& m);
    const VfsMount* top_writable() const;

    std::vector<VfsMount> mounts_;
    std::unordered_set<std::string> tombstones_;
};

}  // namespace vsl::vcs
