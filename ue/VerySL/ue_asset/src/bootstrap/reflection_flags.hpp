#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace vsl::ext::ue_asset {

inline std::optional<std::uint64_t> reflection_flags(std::string_view text) {
    if (!text.starts_with("0x") || text.size() < 3 || text.size() > 18) return std::nullopt;
    std::uint64_t bits = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data() + 2, end, bits, 16);
    if (result.ec != std::errc{} || result.ptr != end) return std::nullopt;
    return bits;
}

}
