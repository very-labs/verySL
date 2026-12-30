#pragma once

#include "vsl/model/arena.hpp"

#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

struct ApplyStep {
    std::string id, kind;
    std::map<std::string, std::string, std::less<>> fields;
    u32 value_id = 0;
    u32 path_id = 0;
    std::string_view get(std::string_view key) const;
};

struct ApplyPlan {
    std::string package, asset_class, parent, row_struct, source_blake3;
    std::vector<ApplyStep> steps;
    Model values;
};

bool compile_apply_plan(const Model&, std::span<const u8> base, bool create, ApplyPlan&, std::string& error);
std::string editor_plan_json(const ApplyPlan&);

}
