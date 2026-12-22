#pragma once

#include <vsl/vsl_package.h>
#include <cstddef>
#include <memory>
#include <set>
#include <vector>

namespace vsl::abi {
struct MetadataProjection {
    std::shared_ptr<const vsl_document> expanded;
    std::set<size_t> dependencies;
};
vsl_status project_metadata(const vsl_package*, std::vector<MetadataProjection>&);
}
