#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace vsl {

namespace xxh3_detail {

inline constexpr std::uint32_t kPrime32_1 = 0x9E3779B1u;
inline constexpr std::uint32_t kPrime32_2 = 0x85EBCA77u;
inline constexpr std::uint32_t kPrime32_3 = 0xC2B2AE3Du;

inline constexpr std::uint64_t kPrime64_1 = 0x9E3779B185EBCA87ull;
inline constexpr std::uint64_t kPrime64_2 = 0xC2B2AE3D27D4EB4Full;
inline constexpr std::uint64_t kPrime64_3 = 0x165667B19E3779F9ull;
inline constexpr std::uint64_t kPrime64_4 = 0x85EBCA77C2B2AE63ull;
inline constexpr std::uint64_t kPrime64_5 = 0x27D4EB2F165667C5ull;

inline constexpr std::uint64_t kPrimeMx1 = 0x165667919E3779F9ull;
inline constexpr std::uint64_t kPrimeMx2 = 0x9FB21C651E98DF25ull;

// Official XXH3 default secret (192 bytes)
inline constexpr std::uint8_t kSecret[192] = {
    0xb8, 0xfe, 0x6c, 0x39, 0x23, 0xa4, 0x4b, 0xbe, 0x7c, 0x01, 0x81, 0x2c, 0xf7, 0x21, 0xad, 0x1c,
    0xde, 0xd4, 0x6d, 0xe9, 0x83, 0x90, 0x97, 0xdb, 0x72, 0x40, 0xa4, 0xa4, 0xb7, 0xb3, 0x67, 0x1f,
    0xcb, 0x79, 0xe6, 0x4e, 0xcc, 0xc0, 0xe5, 0x78, 0x82, 0x5a, 0xd0, 0x7d, 0xcc, 0xff, 0x72, 0x21,
    0xb8, 0x08, 0x46, 0x74, 0xf7, 0x43, 0x24, 0x8e, 0xe0, 0x35, 0x90, 0xe6, 0x81, 0x3a, 0x26, 0x4c,
    0x3c, 0x28, 0x52, 0xbb, 0x91, 0xc3, 0x00, 0xcb, 0x88, 0xd0, 0x65, 0x8b, 0x1b, 0x53, 0x2e, 0xa3,
    0x71, 0x64, 0x48, 0x97, 0xa2, 0x0d, 0xf9, 0x4e, 0x38, 0x19, 0xef, 0x46, 0xa9, 0xde, 0xac, 0xd8,
    0xa8, 0xfa, 0x76, 0x3f, 0xe3, 0x9c, 0x34, 0x3f, 0xf9, 0xdc, 0xbb, 0xc7, 0xc7, 0x0b, 0x4f, 0x1d,
    0x8a, 0x51, 0xe0, 0x4b, 0xcd, 0xb4, 0x59, 0x31, 0xc8, 0x9f, 0x7e, 0xc9, 0xd9, 0x78, 0x73, 0x64,
    0xea, 0xc5, 0xac, 0x83, 0x34, 0xd3, 0xeb, 0xc3, 0xc5, 0x81, 0xa0, 0xff, 0xfa, 0x13, 0x63, 0xeb,
    0x17, 0x0d, 0xdd, 0x51, 0xb7, 0xf0, 0xda, 0x49, 0xd3, 0x16, 0x55, 0x26, 0x29, 0xd4, 0x68, 0x9e,
    0x2b, 0x16, 0xbe, 0x58, 0x7d, 0x47, 0xa1, 0xfc, 0x8f, 0xf8, 0xb8, 0xd1, 0x7a, 0xd0, 0x31, 0xce,
    0x45, 0xcb, 0x3a, 0x8f, 0x95, 0x16, 0x04, 0x28, 0xaf, 0xd7, 0xfb, 0xca, 0xbb, 0x4b, 0x40, 0x7e,
};

inline std::uint32_t read_le32(const std::uint8_t* p) {
    std::uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

inline std::uint64_t read_le64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

inline std::uint32_t bswap32(std::uint32_t v) {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}

inline std::uint64_t bswap64(std::uint64_t v) {
    return ((v & 0x00000000000000FFull) << 56) | ((v & 0x000000000000FF00ull) << 40) |
           ((v & 0x0000000000FF0000ull) << 24) | ((v & 0x00000000FF000000ull) << 8) |
           ((v & 0x000000FF00000000ull) >> 8) | ((v & 0x0000FF0000000000ull) >> 24) |
           ((v & 0x00FF000000000000ull) >> 40) | ((v & 0xFF00000000000000ull) >> 56);
}

inline std::uint64_t mul128_fold64(std::uint64_t lhs, std::uint64_t rhs) {
#if defined(__SIZEOF_INT128__)
    __uint128_t prod = static_cast<__uint128_t>(lhs) * static_cast<__uint128_t>(rhs);
    return static_cast<std::uint64_t>(prod) ^ static_cast<std::uint64_t>(prod >> 64);
#elif defined(_MSC_VER) && defined(_M_X64)
    std::uint64_t hi = 0;
    std::uint64_t lo = _umul128(lhs, rhs, &hi);
    return lo ^ hi;
#else
    std::uint64_t lo_lo = (lhs & 0xFFFFFFFFull) * (rhs & 0xFFFFFFFFull);
    std::uint64_t hi_lo = (lhs >> 32) * (rhs & 0xFFFFFFFFull);
    std::uint64_t lo_hi = (lhs & 0xFFFFFFFFull) * (rhs >> 32);
    std::uint64_t hi_hi = (lhs >> 32) * (rhs >> 32);
    std::uint64_t cross = (lo_lo >> 32) + (hi_lo & 0xFFFFFFFFull) + lo_hi;
    std::uint64_t hi = (hi_lo >> 32) + (cross >> 32) + hi_hi;
    std::uint64_t lo = (cross << 32) | (lo_lo & 0xFFFFFFFFull);
    return lo ^ hi;
#endif
}

inline std::uint64_t xorshift64(std::uint64_t v, int shift) { return v ^ (v >> shift); }

inline std::uint64_t avalanche_xxh64(std::uint64_t h) {
    h ^= h >> 33;
    h *= kPrime64_2;
    h ^= h >> 29;
    h *= kPrime64_3;
    h ^= h >> 32;
    return h;
}

inline std::uint64_t avalanche(std::uint64_t h) {
    h = xorshift64(h, 37);
    h *= kPrimeMx1;
    h = xorshift64(h, 32);
    return h;
}

inline std::uint64_t rrmxmx(std::uint64_t h, std::uint64_t len) {
    h ^= std::rotl(h, 49) ^ std::rotl(h, 24);
    h *= kPrimeMx2;
    h ^= (h >> 35) + len;
    h *= kPrimeMx2;
    return xorshift64(h, 28);
}

inline std::uint64_t mix16b(const std::uint8_t* input, const std::uint8_t* secret, std::uint64_t seed) {
    std::uint64_t in_lo = read_le64(input);
    std::uint64_t in_hi = read_le64(input + 8);
    return mul128_fold64(in_lo ^ (read_le64(secret) + seed),
                         in_hi ^ (read_le64(secret + 8) - seed));
}

inline std::uint64_t len_1to3(const std::uint8_t* input, std::size_t len,
                              const std::uint8_t* secret, std::uint64_t seed) {
    std::uint8_t c1 = input[0];
    std::uint8_t c2 = input[len >> 1];
    std::uint8_t c3 = input[len - 1];
    std::uint32_t combined = (static_cast<std::uint32_t>(c1) << 16) |
                             (static_cast<std::uint32_t>(c2) << 24) |
                             (static_cast<std::uint32_t>(c3) << 0) |
                             (static_cast<std::uint32_t>(len) << 8);
    std::uint64_t bitflip = (read_le32(secret) ^ read_le32(secret + 4)) + seed;
    return avalanche_xxh64(static_cast<std::uint64_t>(combined) ^ bitflip);
}

inline std::uint64_t len_4to8(const std::uint8_t* input, std::size_t len,
                              const std::uint8_t* secret, std::uint64_t seed) {
    seed ^= static_cast<std::uint64_t>(bswap32(static_cast<std::uint32_t>(seed))) << 32;
    std::uint32_t in1 = read_le32(input);
    std::uint32_t in2 = read_le32(input + len - 4);
    std::uint64_t bitflip = (read_le64(secret + 8) ^ read_le64(secret + 16)) - seed;
    std::uint64_t in64 = static_cast<std::uint64_t>(in2) + (static_cast<std::uint64_t>(in1) << 32);
    std::uint64_t keyed = in64 ^ bitflip;
    return rrmxmx(keyed, static_cast<std::uint64_t>(len));
}

inline std::uint64_t len_9to16(const std::uint8_t* input, std::size_t len,
                               const std::uint8_t* secret, std::uint64_t seed) {
    std::uint64_t bitflip1 = (read_le64(secret + 24) ^ read_le64(secret + 32)) + seed;
    std::uint64_t bitflip2 = (read_le64(secret + 40) ^ read_le64(secret + 48)) - seed;
    std::uint64_t in_lo = read_le64(input) ^ bitflip1;
    std::uint64_t in_hi = read_le64(input + len - 8) ^ bitflip2;
    std::uint64_t acc = static_cast<std::uint64_t>(len) + bswap64(in_lo) + in_hi +
                        mul128_fold64(in_lo, in_hi);
    return avalanche(acc);
}

inline std::uint64_t len_0to16(const std::uint8_t* input, std::size_t len,
                               const std::uint8_t* secret, std::uint64_t seed) {
    if (len > 8) return len_9to16(input, len, secret, seed);
    if (len >= 4) return len_4to8(input, len, secret, seed);
    if (len > 0) return len_1to3(input, len, secret, seed);
    return avalanche_xxh64(seed ^ (read_le64(secret + 56) ^ read_le64(secret + 64)));
}

inline std::uint64_t len_17to128(const std::uint8_t* input, std::size_t len,
                                 const std::uint8_t* secret, std::uint64_t seed) {
    std::uint64_t acc = static_cast<std::uint64_t>(len) * kPrime64_1;
    if (len > 32) {
        if (len > 64) {
            if (len > 96) {
                acc += mix16b(input + 48, secret + 96, seed);
                acc += mix16b(input + len - 64, secret + 112, seed);
            }
            acc += mix16b(input + 32, secret + 64, seed);
            acc += mix16b(input + len - 48, secret + 80, seed);
        }
        acc += mix16b(input + 16, secret + 32, seed);
        acc += mix16b(input + len - 32, secret + 48, seed);
    }
    acc += mix16b(input + 0, secret + 0, seed);
    acc += mix16b(input + len - 16, secret + 16, seed);
    return avalanche(acc);
}

inline std::uint64_t len_129to240(const std::uint8_t* input, std::size_t len,
                                  const std::uint8_t* secret, std::uint64_t seed) {
    std::uint64_t acc = static_cast<std::uint64_t>(len) * kPrime64_1;
    const std::size_t nb_rounds = len / 16;
    for (std::size_t i = 0; i < 8; ++i) {
        acc += mix16b(input + 16 * i, secret + 16 * i, seed);
    }
    acc = avalanche(acc);
    for (std::size_t i = 8; i < nb_rounds; ++i) {
        acc += mix16b(input + 16 * i, secret + 16 * (i - 8) + 3, seed);
    }
    acc += mix16b(input + len - 16, secret + 136 - 17, seed);
    return avalanche(acc);
}

inline void accumulate_512(std::uint64_t* acc, const std::uint8_t* input, const std::uint8_t* secret) {
    for (std::size_t i = 0; i < 8; ++i) {
        std::uint64_t data_val = read_le64(input + 8 * i);
        std::uint64_t data_key = data_val ^ read_le64(secret + 8 * i);
        acc[i ^ 1] += data_val;
        acc[i] += static_cast<std::uint64_t>(static_cast<std::uint32_t>(data_key)) *
                  static_cast<std::uint64_t>(data_key >> 32);
    }
}

inline void scramble_acc(std::uint64_t* acc, const std::uint8_t* secret) {
    for (std::size_t i = 0; i < 8; ++i) {
        acc[i] = xorshift64(acc[i], 47);
        acc[i] ^= read_le64(secret + 8 * i);
        acc[i] *= kPrime32_1;
    }
}

inline std::uint64_t merge_accs(const std::uint64_t* acc, const std::uint8_t* secret, std::uint64_t start) {
    std::uint64_t res = start;
    for (std::size_t i = 0; i < 4; ++i) {
        res += mul128_fold64(acc[2 * i] ^ read_le64(secret + 16 * i),
                             acc[2 * i + 1] ^ read_le64(secret + 16 * i + 8));
    }
    return avalanche(res);
}

std::uint64_t hash_long_internal(const std::uint8_t* input, std::size_t len,
                                 const std::uint8_t* secret) noexcept;

inline void init_custom_secret(std::uint8_t* custom_secret, std::uint64_t seed) {
    for (std::size_t i = 0; i < 192 / 16; ++i) {
        std::uint64_t lo = read_le64(kSecret + 16 * i) + seed;
        std::uint64_t hi = read_le64(kSecret + 16 * i + 8) - seed;
        std::memcpy(custom_secret + 16 * i, &lo, 8);
        std::memcpy(custom_secret + 16 * i + 8, &hi, 8);
    }
}

}  // namespace xxh3_detail

/// Standard XXH3_64bits (zero-dependency, deterministic across platforms/compilers).
inline std::uint64_t xxh3_64(const void* data, std::size_t len, std::uint64_t seed = 0) {
    const auto* input = static_cast<const std::uint8_t*>(data);
    if (len <= 16) return xxh3_detail::len_0to16(input, len, xxh3_detail::kSecret, seed);
    if (len <= 128) return xxh3_detail::len_17to128(input, len, xxh3_detail::kSecret, seed);
    if (len <= 240) return xxh3_detail::len_129to240(input, len, xxh3_detail::kSecret, seed);
    if (seed == 0) return xxh3_detail::hash_long_internal(input, len, xxh3_detail::kSecret);
    std::uint8_t custom_secret[192];
    xxh3_detail::init_custom_secret(custom_secret, seed);
    return xxh3_detail::hash_long_internal(input, len, custom_secret);
}

inline std::uint64_t xxh3_64(std::string_view sv, std::uint64_t seed = 0) {
    return xxh3_64(sv.data(), sv.size(), seed);
}

}  // namespace vsl
