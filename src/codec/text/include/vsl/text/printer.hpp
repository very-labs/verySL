#pragma once

#include "vsl/model/arena.hpp"

#include <string>

namespace vsl::text {

/// Pure canonical printer: Model -> canonical .vsl text.
/// Guaranteed fixed point: parse(print(m)) == m and print(parse(print(m))) == print(m).
std::string print_model(const Model& m);

/// Comment-preserving formatter: canonicalizes structure while replaying standalone `//` comments.
/// Guaranteed to preserve L0 structural hash (`hash_model(parse(out)) == hash_model(parse(src))`).
std::string format_preserving_comments(std::string_view src);

}  // namespace vsl::text
