#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/model/diff.hpp"

#include <string>
#include <vector>

namespace vsl::live {

/// Transportable hot-patch frame emitted by a `LivePatchSession`.
/// Uses minimal zero-path DLT3 encoding when only leaf values changed, and falls back
/// to full structural DLT6 encoding when entries/types/containers changed.
struct LivePatchFrame {
    u64 seq = 0;
    u64 base_hash = 0;
    u64 target_hash = 0;
    bool is_value_only = false;
    std::vector<u8> wire_bytes;
    std::vector<std::string> dirty_paths;
};

/// Stateful real-time hot-patch session supporting both sender (`diff_and_commit`)
/// and receiver (`apply_frame`) workflows with atomic rollback.
class LivePatchSession {
public:
    explicit LivePatchSession(Model initial = {});

    const Model& current() const noexcept { return current_; }
    u64 current_hash() const noexcept { return current_hash_; }
    u64 sequence() const noexcept { return seq_; }
    size_t rollback_depth() const noexcept { return undo_stack_.size(); }

    /// Compute the minimal hot-patch frame from `current()` to `next`, commit `next`
    /// as the active model, push an inverse patch onto the rollback stack, and return the frame.
    LivePatchFrame diff_and_commit(const Model& next);

    /// Receiver-side atomic frame application: validates `base_hash`, decodes DLT3/DLT6,
    /// verifies `target_hash`, and commits atomically (unchanged on failure).
    bool apply_frame(const LivePatchFrame& frame, std::string& err);

    /// Atomically roll back to the previous revision.
    bool rollback(std::string& err);

private:
    struct UndoRecord {
        Patch inverse_patch;
        u64 prev_hash = 0;
        u64 prev_seq = 0;
    };

    Model current_;
    u64 current_hash_ = 0;
    u64 seq_ = 0;
    std::vector<UndoRecord> undo_stack_;
};

}  // namespace vsl::live
