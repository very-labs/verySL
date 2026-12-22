#pragma once

#include "abi_internal.hpp"
#include <cstdint>
#include <cstring>
#include <string_view>

namespace vsl::abi {
const vsl_provider& local_provider() noexcept;
const vsl_provider& pack_provider() noexcept;
bool matches_repository(const vsl_repository*, std::string_view provider, std::string_view identity) noexcept;
#ifdef VSL_WITH_LORE
const vsl_provider& lore_provider() noexcept;
const vsl_writer& lore_writer() noexcept;
const vsl_publisher& lore_publisher() noexcept;
#endif

inline bool valid_text(vsl_string text) noexcept {
    return text.data && text.size && text.size <= UINT32_MAX && !std::memchr(text.data, 0, text.size);
}
inline vsl_string slice(std::string_view text) noexcept { return {text.data(), text.size()}; }
inline vsl_bytes bytes(std::string_view key) noexcept {
    return {reinterpret_cast<const uint8_t*>(key.data()), key.size()};
}
}
