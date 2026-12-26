#pragma once

#include "vsl/model/arena.hpp"

#include <string>

namespace vsl::sema {

std::string export_json_schema(const Model& m, const std::string& title = {}, int indent = 2);

}  // namespace vsl::sema
