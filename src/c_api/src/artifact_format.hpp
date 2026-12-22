#pragma once

#include <vsl/vsl_delivery.h>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace vsl::artifact {
inline constexpr std::string_view magic = "VSLA0001";
inline constexpr std::string_view typed_magic = "VSLA0002";
inline constexpr size_t header_size = magic.size() + sizeof(uint64_t);
struct Writer {
    size_t limit;
    std::vector<uint8_t> data;
    void number(uint32_t n) {
        if (data.size() > limit || limit - data.size() < 4) throw std::length_error("artifact size");
        for (unsigned i = 0; i < 4; ++i) data.push_back(static_cast<uint8_t>(n >> (8 * i)));
    }
    void field(std::string_view value) {
        if (value.size() > UINT32_MAX) throw std::length_error("artifact field");
        number(static_cast<uint32_t>(value.size()));
        if (value.size() > limit - data.size()) throw std::length_error("artifact size");
        data.insert(data.end(), value.begin(), value.end());
    }
};
struct Cursor {
    std::string_view rest;
    std::string_view take(size_t n) {
        if (n > rest.size()) throw std::invalid_argument("truncated artifact");
        auto part = rest.substr(0, n);
        rest.remove_prefix(n);
        return part;
    }
    template<class T> T number() {
        auto data = take(sizeof(T));
        T result{};
        for (size_t i = 0; i < data.size(); ++i) result |= T(static_cast<uint8_t>(data[i])) << (8 * i);
        return result;
    }
    std::string_view field() { return take(number<uint32_t>()); }
};
vsl_status pack_types(const vsl_context*, vsl_package*, const vsl_string*, const vsl_string*,
                      Writer&, vsl_delivery_info&, vsl_named_diagnostic*);
vsl_status unpack_types(const vsl_context*, Cursor&, size_t&, vsl_delivery_info&, vsl_schema**);
vsl_status retain_schema(vsl_schema*) noexcept;
inline bool valid_path(std::string_view path) {
    if (path.find_first_of("\\\0", 0, 2) != path.npos) return false;
    for (;;) {
        auto slash = path.find('/');
        auto segment = path.substr(0, slash);
        if (segment.empty() || segment == "." || segment == "..") return false;
        if (slash == path.npos) return true;
        path.remove_prefix(slash + 1);
    }
}
}
