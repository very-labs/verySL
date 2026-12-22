#pragma once

#include <cstddef>

namespace vsl::text::hal {

std::size_t skip_hspace_simd(const char* data, std::size_t i, std::size_t n) noexcept;
std::size_t skip_line_comment_simd(const char* data, std::size_t i, std::size_t n) noexcept;
std::size_t skip_ident_cont_simd(const char* data, std::size_t i, std::size_t n) noexcept;
std::size_t skip_string_plain_simd(const char* data, std::size_t i, std::size_t n, char quote) noexcept;
std::size_t skip_qident_plain_simd(const char* data, std::size_t i, std::size_t n) noexcept;

inline std::size_t skip_hspace(const char* data, std::size_t i, std::size_t n) noexcept {
    const std::size_t pre = (n - i < 8) ? n : i + 8;
    while (i < pre && (data[i] == ' ' || data[i] == '\t')) ++i;
    return (i < pre || i == n) ? i : skip_hspace_simd(data, i, n);
}

inline std::size_t skip_line_comment(const char* data, std::size_t i, std::size_t n) noexcept {
    return (n - i >= 16) ? skip_line_comment_simd(data, i, n) : [&] {
        while (i < n && data[i] != '\n' && data[i] != '\r') ++i;
        return i;
    }();
}

inline std::size_t skip_ident_cont(const char* data, std::size_t i, std::size_t n) noexcept {
    const std::size_t pre = (n - i < 12) ? n : i + 12;
    while (i < pre) {
        const auto u = static_cast<unsigned char>(data[i]);
        const bool ok = (static_cast<unsigned char>((u | 0x20u) - 'a') < 26u) ||
                        (static_cast<unsigned char>(u - '0') < 10u) ||
                        (u == '_');
        if (!ok) return i;
        ++i;
    }
    return (i == n) ? i : skip_ident_cont_simd(data, i, n);
}

inline std::size_t skip_string_plain(const char* data, std::size_t i, std::size_t n, char quote) noexcept {
    const std::size_t pre = (n - i < 12) ? n : i + 12;
    while (i < pre && data[i] != quote && data[i] != '\\' && data[i] != '\n') ++i;
    return (i < pre || i == n) ? i : skip_string_plain_simd(data, i, n, quote);
}

inline std::size_t skip_qident_plain(const char* data, std::size_t i, std::size_t n) noexcept {
    const std::size_t pre = (n - i < 12) ? n : i + 12;
    while (i < pre && data[i] != '`' && data[i] != '\n') ++i;
    return (i < pre || i == n) ? i : skip_qident_plain_simd(data, i, n);
}

}  // namespace vsl::text::hal
