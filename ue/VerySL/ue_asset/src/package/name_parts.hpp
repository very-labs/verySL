#pragma once

#include "vsl/model/arena.hpp"

#include <charconv>
#include <cstdint>
#include <string_view>
#include <system_error>

namespace vsl::ext::ue_asset::field_detail {

struct NameParts {
    std::string_view base;
    u32 number;
};

inline NameParts split_name(std::string_view text) {
    const auto split = text.rfind('_');
    if (split == text.npos || !split || split + 1 == text.size()) return {text, 0};
    const auto suffix = text.substr(split + 1);
    if (suffix.size() > 1 && suffix.front() == '0') return {text, 0};
    u32 n;
    const auto r = std::from_chars(suffix.data(), suffix.data() + suffix.size(), n);
    if (r.ec != std::errc{} || r.ptr != suffix.data() + suffix.size() || n >= INT32_MAX) return {text, 0};
    return {text.substr(0, split), n + 1};
}

}
