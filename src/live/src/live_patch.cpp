#include "vsl/live/live_patch.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <unordered_set>

namespace vsl::live {

namespace {

std::vector<std::string> collect_dirty_paths(const Patch& p) {
    std::unordered_set<std::string> seen;
    std::vector<std::string> out;
    for (const auto& op : p.ops) {
        if (!op.path.empty() && seen.insert(op.path).second) {
            out.push_back(op.path);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

LivePatchSession::LivePatchSession(Model initial)
    : current_(std::move(initial)), current_hash_(hash_model(current_)) {}

LivePatchFrame LivePatchSession::diff_and_commit(const Model& next) {
    LivePatchFrame frame;
    frame.base_hash = current_hash_;
    frame.target_hash = hash_model(next);

    if (frame.base_hash == frame.target_hash) {
        frame.seq = seq_;
        frame.is_value_only = true;
        return frame;
    }

    frame.seq = seq_ + 1;
    Patch structural = diff_models(current_, next);
    frame.dirty_paths = collect_dirty_paths(structural);

    if (auto vd = try_diff_values(current_, next); vd.has_value()) {
        frame.is_value_only = true;
        frame.wire_bytes = wire::encode_value_delta(*vd);
    } else {
        frame.is_value_only = false;
        frame.wire_bytes = wire::encode_patch(structural);
    }

    // Prepare copy & undo before mutating session state for strong exception safety.
    Model next_copy = next;
    UndoRecord undo;
    undo.inverse_patch = invert_patch(current_, structural);
    undo.prev_hash = current_hash_;
    undo.prev_seq = seq_;
    undo_stack_.push_back(std::move(undo));

    current_ = std::move(next_copy);
    current_hash_ = frame.target_hash;
    seq_ = frame.seq;
    return frame;
}

bool LivePatchSession::apply_frame(const LivePatchFrame& frame, std::string& err) {
    if (frame.base_hash != current_hash_) {
        err = "base hash mismatch: session and frame are out of sync";
        return false;
    }
    if (frame.wire_bytes.empty()) {
        if (frame.target_hash == current_hash_) return true;
        err = "empty wire_bytes for non-noop frame";
        return false;
    }

    try {
        Model next;
        Patch structural_for_undo;
        const bool bytes_are_dlt3 = wire::is_value_delta(frame.wire_bytes);
        if (frame.is_value_only != bytes_are_dlt3) {
            err = "frame wire format does not match is_value_only flag";
            return false;
        }
        if (bytes_are_dlt3) {
            ValueDelta vd = wire::decode_value_delta(frame.wire_bytes);
            next = apply_value_delta(current_, vd);
            structural_for_undo = diff_models(current_, next);
        } else {
            Patch p = wire::decode_patch(frame.wire_bytes);
            next = apply_patch(current_, p);
            structural_for_undo = std::move(p);
        }

        const u64 next_hash = hash_model(next);
        if (next_hash != frame.target_hash) {
            err = "post-apply hash mismatch";
            return false;
        }

        UndoRecord undo;
        undo.inverse_patch = invert_patch(current_, structural_for_undo);
        undo.prev_hash = current_hash_;
        undo.prev_seq = seq_;
        undo_stack_.push_back(std::move(undo));

        current_ = std::move(next);
        current_hash_ = next_hash;
        seq_ = frame.seq;
        return true;
    } catch (const std::exception& ex) {
        err = ex.what();
        return false;
    }
}

bool LivePatchSession::rollback(std::string& err) {
    if (undo_stack_.empty()) {
        err = "rollback stack is empty";
        return false;
    }
    try {
        const UndoRecord& top = undo_stack_.back();
        Model restored = apply_patch(current_, top.inverse_patch);
        const u64 h = hash_model(restored);
        if (h != top.prev_hash) {
            err = "rollback hash verification failed";
            return false;
        }
        const u64 prev_seq = top.prev_seq;
        undo_stack_.pop_back();
        current_ = std::move(restored);
        current_hash_ = h;
        seq_ = prev_seq;
        return true;
    } catch (const std::exception& ex) {
        err = ex.what();
        return false;
    }
}

}  // namespace vsl::live
