#pragma once

#include "vsl/json/json.hpp"
#include "vsl/model/arena.hpp"

#include <string>
#include <string_view>

namespace vsl::json {

/// Encode an L0 Model as JSON.
///
/// Captures everything that participates in `model_hash`: package, usings,
/// entries, containers, tails, values, types, refs, parts and mounts.
/// Spans and source text are excluded because they are not part of the hash.
Value to_json(const Model& m);

/// Decode JSON produced by `to_json` back into an L0 Model.
/// Returns false and fills `err` on malformed input.
bool from_json(const Value& v, Model& out, std::string& err);

/// Convenience: text form. `indent < 0` is compact.
std::string model_to_json_string(const Model& m, int indent = -1);
bool model_from_json_string(std::string_view text, Model& out, std::string& err);

}  // namespace vsl::json
