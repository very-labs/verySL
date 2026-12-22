#pragma once

#include "vsl/model/arena.hpp"

#include <map>
#include <string>
#include <vector>

namespace vsl::bake {

struct Document {
    Model model;
    std::vector<std::string> dependencies;
};
using Documents = std::map<std::string, Document>;

// Resolve flattened documents, fold static Eval values and return dependency-first
// relative paths. Each document records its sorted, direct dependencies only.
std::vector<std::string> resolve_project(Documents& docs);

}  // namespace vsl::bake
