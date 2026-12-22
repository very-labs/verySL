#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/text/diag.hpp"

#include <string_view>

namespace vsl::text {

struct ParseResult {
    Model model;
    Diags diags;
};

ParseResult parse_text(std::string_view src);

}  // namespace vsl::text
