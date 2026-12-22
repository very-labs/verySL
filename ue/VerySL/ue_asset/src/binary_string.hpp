#pragma once
#include "vsl/model/arena.hpp"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {

template<class Fail>
bool read_binary_string(std::span<const u8> bytes, size_t& pos, std::string& out, Fail fail) {
    out.clear();
    i32 length;
    if (pos > bytes.size() || bytes.size() - pos < 4) return fail("truncated FString length");
    length = static_cast<i32>(bytes[pos] | u32(bytes[pos + 1]) << 8 | u32(bytes[pos + 2]) << 16 |
                              u32(bytes[pos + 3]) << 24);
    pos += 4;
    if (!length) return true;
    const size_t stride = length < 0 ? 2 : 1;
    const size_t n = length < 0 ? size_t(-std::int64_t(length)) : size_t(length);
    if (n > (bytes.size() - pos) / stride) return fail("truncated FString");
    const size_t end = pos + n * stride;
    auto unit = [&]() -> u32 {
        u32 v = bytes[pos++];
        if (stride == 2) v |= u32(bytes[pos++]) << 8;
        return v;
    };
    while (pos < end - stride) {
        u32 cp = unit();
        if (cp >= 0xd800 && cp <= 0xdfff) {
            if (cp >= 0xdc00 || pos == end - stride) return fail("invalid UTF-16");
            const u32 low = unit();
            if (low < 0xdc00 || low > 0xdfff) return fail("invalid UTF-16");
            cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00;
        }
        if (cp < 128) out += char(cp);
        else {
            if (cp < 0x800) out += char(0xc0 | (cp >> 6));
            else {
                if (cp < 0x10000) out += char(0xe0 | (cp >> 12));
                else {
                    out += char(0xf0 | (cp >> 18));
                    out += char(0x80 | ((cp >> 12) & 63));
                }
                out += char(0x80 | ((cp >> 6) & 63));
            }
            out += char(0x80 | (cp & 63));
        }
    }
    return unit() == 0 || fail("unterminated FString");
}

inline bool append_binary_string(std::vector<u8>& out, std::string_view value) {
    if (value.size() >= std::numeric_limits<i32>::max() || value.find('\0') != value.npos) return false;
    auto word = [&](u32 n) { for (unsigned i = 0; i < 32; i += 8) out.push_back(u8(n >> i)); };
    if (value.empty()) { word(0); return true; }
    bool ascii = true;
    for (unsigned char ch : value) if (ch > 127) ascii = false;
    if (ascii) {
        word(static_cast<u32>(value.size() + 1));
        out.insert(out.end(), value.begin(), value.end());
        out.push_back(0);
        return true;
    }
    std::vector<u16> units;
    for (size_t i = 0; i < value.size();) {
        unsigned char ch = value[i++];
        if (ch < 128) { units.push_back(ch); continue; }
        if (ch < 0xc2 || ch > 0xf4) return false;
        unsigned extra = ch < 0xe0 ? 1 : ch < 0xf0 ? 2 : 3;
        u32 cp = ch & (0x3f >> extra);
        for (unsigned j = 0; j < extra; ++j) {
            if (i == value.size() || (value[i] & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (value[i++] & 63);
        }
        if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
            (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) return false;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            units.push_back(u16(0xd800 + (cp >> 10)));
            cp = 0xdc00 + (cp & 1023);
        }
        units.push_back(u16(cp));
    }
    units.push_back(0);
    word(0u - static_cast<u32>(units.size()));
    for (auto unit : units) { out.push_back(u8(unit)); out.push_back(u8(unit >> 8)); }
    return true;
}

}  // namespace vsl::ext::ue_asset
