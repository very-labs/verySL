#pragma once

#include "vsl/wire/vslb.hpp"
#include "vsl/model/xxh3.hpp"

#include <cstring>
#include <stdexcept>
#include <unordered_map>

namespace vsl::wire::vslb_detail {

inline constexpr char kMagic[4] = {'V', 'S', 'L', 'B'};
inline constexpr u16 kVersion = 0;
inline constexpr u16 kHeaderSize = 32;
inline constexpr u32 kSectionHeaderSize = 16;

inline u16 read_u16(std::span<const u8> s, size_t off) {
    u16 v = 0;
    std::memcpy(&v, s.data() + off, 2);
    return v;
}
inline u32 read_u32(std::span<const u8> s, size_t off) {
    u32 v = 0;
    std::memcpy(&v, s.data() + off, 4);
    return v;
}
inline u64 read_u64(std::span<const u8> s, size_t off) {
    u64 v = 0;
    std::memcpy(&v, s.data() + off, 8);
    return v;
}

inline u32 hash_address(std::string_view s) {
    // XXH3-64 truncated to u32; deterministic across platforms and builds.
    return static_cast<u32>(xxh3_64(s));
}

struct SectionMap {
    u32 flags = 0;
    u64 model_hash = 0;
    std::unordered_map<std::string, std::span<const u8>> map;
};

inline SectionMap parse_sections(std::span<const u8> bytes) {
    if (bytes.size() < kHeaderSize) throw std::runtime_error("VSLB: truncated header");
    if (std::memcmp(bytes.data(), kMagic, 4) != 0) throw std::runtime_error("VSLB: bad magic");
    u16 ver = read_u16(bytes, 4);
    if (ver != kVersion) throw std::runtime_error("VSLB: unsupported version");
    SectionMap sm;
    sm.flags = read_u32(bytes, 8);
    u16 nsec = read_u16(bytes, 12);
    sm.model_hash = read_u64(bytes, 24);
    if (bytes.size() < kHeaderSize + static_cast<size_t>(nsec) * kSectionHeaderSize) {
        throw std::runtime_error("VSLB: truncated section table");
    }
    for (u16 i = 0; i < nsec; ++i) {
        size_t pos = kHeaderSize + static_cast<size_t>(i) * kSectionHeaderSize;
        std::string tag(reinterpret_cast<const char*>(bytes.data() + pos), 4);
        u32 off = read_u32(bytes, pos + 8);
        u32 ln = read_u32(bytes, pos + 12);
        if (static_cast<size_t>(off) + ln > bytes.size()) {
            throw std::runtime_error("VSLB: section out of bounds: " + tag);
        }
        if (!sm.map.emplace(std::move(tag), bytes.subspan(off, ln)).second)
            throw std::runtime_error("VSLB: duplicate section");
    }
    return sm;
}

}  // namespace vsl::wire::vslb_detail
