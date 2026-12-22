#pragma once

#include "vsl/refactor/workspace_resolve.hpp"

namespace vsl::refactor::detail {
// Both workspaces have identical entry IDs. Only declaration names have changed.
bool update_field_refs(const RefactorWorkspace& before, RefactorWorkspace& after,
                       std::string& error);
}
