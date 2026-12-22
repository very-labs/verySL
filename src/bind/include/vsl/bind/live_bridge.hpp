#pragma once

#include "vsl/bind/bridge.hpp"
#include "vsl/compose/change.hpp"
#include "vsl/compose/edit_layer.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vsl::bind {

std::optional<compose::Scalar> value_to_scalar(const Value& value);
Value scalar_to_value(const compose::Scalar& scalar, FieldKind target_kind);

compose::ChangeSet diff_to_change_set(const SyncDiff& diff);

SyncDiff change_set_to_diff(const compose::ChangeSet& changes, const MemorySink& sink);
SyncDiff extract_view_diff(const compose::ComposedView& view,
                           const MemorySink& sink,
                           const std::vector<ObjectId>& object_ids);

ApplyReport apply_change_set(MemorySink& sink,
                             const compose::ChangeSet& changes,
                             const ApplyOptions& opts = {});

ApplyReport sync_from_view(MemorySink& sink,
                           const compose::ComposedView& view,
                           const std::vector<ObjectId>& object_ids,
                           const ApplyOptions& opts = {});

ApplyReport apply_change_set(SyncBridge& bridge,
                             const compose::ChangeSet& changes,
                             const ApplyOptions& opts = {});

ApplyReport sync_from_view(SyncBridge& bridge,
                           const compose::ComposedView& view,
                           const std::vector<ObjectId>& object_ids,
                           const ApplyOptions& opts = {});

}  // namespace vsl::bind
