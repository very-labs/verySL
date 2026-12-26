#pragma once

#include "vsl/model/arena.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace vsl::sema {

struct FieldOrderInvariant {
    std::string object_path;
    std::string lhs_field;
    std::string rhs_field;
    bool allow_equal = true;
};

struct RequiredWhenInvariant {
    std::string object_path;
    std::string condition_field;
    std::string condition_value;
    std::string required_field;
};

struct CardinalityInvariant {
    std::string field_path;
    std::size_t min_items = 0;
    std::optional<std::size_t> max_items;
};

struct InvariantSet {
    std::vector<FieldOrderInvariant> field_orders;
    std::vector<RequiredWhenInvariant> required_when;
    std::vector<CardinalityInvariant> cardinalities;
    bool no_dangling_refs = false;
};

struct InvariantViolation {
    std::string rule;
    std::string path;
    std::string message;
};

std::vector<InvariantViolation> check_invariants(const Model& m, const InvariantSet& rules);

}  // namespace vsl::sema
