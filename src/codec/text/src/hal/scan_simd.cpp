#include "scan_simd.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define VSL_TEXT_SIMD_NEON 1
#elif defined(__AVX2__)
#include <immintrin.h>
#define VSL_TEXT_SIMD_AVX2 1
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define VSL_TEXT_SIMD_SSE2 1
#endif

namespace vsl::text::hal {

namespace {

bool is_ident_cont_scalar(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return (static_cast<unsigned char>((u | 0x20u) - 'a') < 26u) ||
           (static_cast<unsigned char>(u - '0') < 10u) ||
           (u == '_');
}

#if defined(VSL_TEXT_SIMD_NEON)
std::uint64_t neon_mask64(uint8x16_t mask) noexcept {
    const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(mask), 4);
    return vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
}
#endif

}  // namespace

std::size_t skip_hspace_simd(const char* data, std::size_t i, std::size_t n) noexcept {
#if defined(VSL_TEXT_SIMD_NEON)
    if constexpr (std::endian::native == std::endian::little) {
        const uint8x16_t v_sp = vdupq_n_u8(static_cast<std::uint8_t>(' '));
        const uint8x16_t v_tb = vdupq_n_u8(static_cast<std::uint8_t>('\t'));
        while (i + 16 <= n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + i));
            const uint8x16_t ok = vorrq_u8(vceqq_u8(v, v_sp), vceqq_u8(v, v_tb));
            const std::uint64_t bits = neon_mask64(vmvnq_u8(ok));
            if (bits) return i + (static_cast<std::size_t>(std::countr_zero(bits)) >> 2);
            i += 16;
        }
    }
#elif defined(VSL_TEXT_SIMD_AVX2)
    const __m256i v_sp = _mm256_set1_epi8(' ');
    const __m256i v_tb = _mm256_set1_epi8('\t');
    while (i + 32 <= n) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        const __m256i ok = _mm256_or_si256(_mm256_cmpeq_epi8(v, v_sp), _mm256_cmpeq_epi8(v, v_tb));
        const std::uint32_t mask = ~static_cast<std::uint32_t>(_mm256_movemask_epi8(ok));
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 32;
    }
#elif defined(VSL_TEXT_SIMD_SSE2)
    const __m128i v_sp = _mm_set1_epi8(' ');
    const __m128i v_tb = _mm_set1_epi8('\t');
    while (i + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        const __m128i ok = _mm_or_si128(_mm_cmpeq_epi8(v, v_sp), _mm_cmpeq_epi8(v, v_tb));
        const std::uint32_t mask = (~static_cast<std::uint32_t>(_mm_movemask_epi8(ok))) & 0xFFFFu;
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 16;
    }
#endif
    while (i < n && (data[i] == ' ' || data[i] == '\t')) ++i;
    return i;
}

std::size_t skip_line_comment_simd(const char* data, std::size_t i, std::size_t n) noexcept {
#if defined(VSL_TEXT_SIMD_NEON)
    if constexpr (std::endian::native == std::endian::little) {
        const uint8x16_t v_lf = vdupq_n_u8(static_cast<std::uint8_t>('\n'));
        const uint8x16_t v_cr = vdupq_n_u8(static_cast<std::uint8_t>('\r'));
        while (i + 16 <= n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + i));
            const uint8x16_t hit = vorrq_u8(vceqq_u8(v, v_lf), vceqq_u8(v, v_cr));
            const std::uint64_t bits = neon_mask64(hit);
            if (bits) return i + (static_cast<std::size_t>(std::countr_zero(bits)) >> 2);
            i += 16;
        }
    }
#elif defined(VSL_TEXT_SIMD_AVX2)
    const __m256i v_lf = _mm256_set1_epi8('\n');
    const __m256i v_cr = _mm256_set1_epi8('\r');
    while (i + 32 <= n) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        const __m256i hit = _mm256_or_si256(_mm256_cmpeq_epi8(v, v_lf), _mm256_cmpeq_epi8(v, v_cr));
        const std::uint32_t mask = static_cast<std::uint32_t>(_mm256_movemask_epi8(hit));
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 32;
    }
#elif defined(VSL_TEXT_SIMD_SSE2)
    const __m128i v_lf = _mm_set1_epi8('\n');
    const __m128i v_cr = _mm_set1_epi8('\r');
    while (i + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        const __m128i hit = _mm_or_si128(_mm_cmpeq_epi8(v, v_lf), _mm_cmpeq_epi8(v, v_cr));
        const std::uint32_t mask = static_cast<std::uint32_t>(_mm_movemask_epi8(hit));
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 16;
    }
#endif
    while (i < n && data[i] != '\n' && data[i] != '\r') ++i;
    return i;
}

std::size_t skip_ident_cont_simd(const char* data, std::size_t i, std::size_t n) noexcept {
#if defined(VSL_TEXT_SIMD_NEON)
    if constexpr (std::endian::native == std::endian::little) {
        const uint8x16_t v_case = vdupq_n_u8(0x20u);
        const uint8x16_t v_a = vdupq_n_u8(static_cast<std::uint8_t>('a'));
        const uint8x16_t v_26 = vdupq_n_u8(26u);
        const uint8x16_t v_0 = vdupq_n_u8(static_cast<std::uint8_t>('0'));
        const uint8x16_t v_10 = vdupq_n_u8(10u);
        const uint8x16_t v_us = vdupq_n_u8(static_cast<std::uint8_t>('_'));
        while (i + 16 <= n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + i));
            const uint8x16_t lo = vorrq_u8(v, v_case);
            const uint8x16_t alpha = vcltq_u8(vsubq_u8(lo, v_a), v_26);
            const uint8x16_t digit = vcltq_u8(vsubq_u8(v, v_0), v_10);
            const uint8x16_t ok = vorrq_u8(vorrq_u8(alpha, digit), vceqq_u8(v, v_us));
            const std::uint64_t bits = neon_mask64(vmvnq_u8(ok));
            if (bits) return i + (static_cast<std::size_t>(std::countr_zero(bits)) >> 2);
            i += 16;
        }
    }
#elif defined(VSL_TEXT_SIMD_AVX2)
    const __m256i v_case = _mm256_set1_epi8(0x20);
    const __m256i v_a_bias = _mm256_set1_epi8(static_cast<char>('a' - 128));
    const __m256i v_26_bias = _mm256_set1_epi8(static_cast<char>(26 - 128));
    const __m256i v_0_bias = _mm256_set1_epi8(static_cast<char>('0' - 128));
    const __m256i v_10_bias = _mm256_set1_epi8(static_cast<char>(10 - 128));
    const __m256i v_us = _mm256_set1_epi8('_');
    while (i + 32 <= n) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        const __m256i lo = _mm256_or_si256(v, v_case);
        const __m256i alpha = _mm256_cmpgt_epi8(v_26_bias, _mm256_sub_epi8(lo, v_a_bias));
        const __m256i digit = _mm256_cmpgt_epi8(v_10_bias, _mm256_sub_epi8(v, v_0_bias));
        const __m256i ok = _mm256_or_si256(_mm256_or_si256(alpha, digit), _mm256_cmpeq_epi8(v, v_us));
        const std::uint32_t mask = ~static_cast<std::uint32_t>(_mm256_movemask_epi8(ok));
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 32;
    }
#elif defined(VSL_TEXT_SIMD_SSE2)
    const __m128i v_case = _mm_set1_epi8(0x20);
    const __m128i v_a_bias = _mm_set1_epi8(static_cast<char>('a' - 128));
    const __m128i v_26_bias = _mm_set1_epi8(static_cast<char>(26 - 128));
    const __m128i v_0_bias = _mm_set1_epi8(static_cast<char>('0' - 128));
    const __m128i v_10_bias = _mm_set1_epi8(static_cast<char>(10 - 128));
    const __m128i v_us = _mm_set1_epi8('_');
    while (i + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        const __m128i lo = _mm_or_si128(v, v_case);
        const __m128i alpha = _mm_cmpgt_epi8(v_26_bias, _mm_sub_epi8(lo, v_a_bias));
        const __m128i digit = _mm_cmpgt_epi8(v_10_bias, _mm_sub_epi8(v, v_0_bias));
        const __m128i ok = _mm_or_si128(_mm_or_si128(alpha, digit), _mm_cmpeq_epi8(v, v_us));
        const std::uint32_t mask = (~static_cast<std::uint32_t>(_mm_movemask_epi8(ok))) & 0xFFFFu;
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 16;
    }
#endif
    while (i < n && is_ident_cont_scalar(data[i])) ++i;
    return i;
}

std::size_t skip_string_plain_simd(const char* data, std::size_t i, std::size_t n, char quote) noexcept {
#if defined(VSL_TEXT_SIMD_NEON)
    if constexpr (std::endian::native == std::endian::little) {
        const uint8x16_t v_q = vdupq_n_u8(static_cast<std::uint8_t>(quote));
        const uint8x16_t v_bs = vdupq_n_u8(static_cast<std::uint8_t>('\\'));
        const uint8x16_t v_lf = vdupq_n_u8(static_cast<std::uint8_t>('\n'));
        while (i + 16 <= n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + i));
            const uint8x16_t hit = vorrq_u8(vorrq_u8(vceqq_u8(v, v_q), vceqq_u8(v, v_bs)), vceqq_u8(v, v_lf));
            const std::uint64_t bits = neon_mask64(hit);
            if (bits) return i + (static_cast<std::size_t>(std::countr_zero(bits)) >> 2);
            i += 16;
        }
    }
#elif defined(VSL_TEXT_SIMD_AVX2)
    const __m256i v_q = _mm256_set1_epi8(quote);
    const __m256i v_bs = _mm256_set1_epi8('\\');
    const __m256i v_lf = _mm256_set1_epi8('\n');
    while (i + 32 <= n) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        const __m256i hit = _mm256_or_si256(
            _mm256_or_si256(_mm256_cmpeq_epi8(v, v_q), _mm256_cmpeq_epi8(v, v_bs)),
            _mm256_cmpeq_epi8(v, v_lf));
        const std::uint32_t mask = static_cast<std::uint32_t>(_mm256_movemask_epi8(hit));
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 32;
    }
#elif defined(VSL_TEXT_SIMD_SSE2)
    const __m128i v_q = _mm_set1_epi8(quote);
    const __m128i v_bs = _mm_set1_epi8('\\');
    const __m128i v_lf = _mm_set1_epi8('\n');
    while (i + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        const __m128i hit = _mm_or_si128(
            _mm_or_si128(_mm_cmpeq_epi8(v, v_q), _mm_cmpeq_epi8(v, v_bs)),
            _mm_cmpeq_epi8(v, v_lf));
        const std::uint32_t mask = static_cast<std::uint32_t>(_mm_movemask_epi8(hit));
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 16;
    }
#endif
    while (i < n && data[i] != quote && data[i] != '\\' && data[i] != '\n') ++i;
    return i;
}

std::size_t skip_qident_plain_simd(const char* data, std::size_t i, std::size_t n) noexcept {
#if defined(VSL_TEXT_SIMD_NEON)
    if constexpr (std::endian::native == std::endian::little) {
        const uint8x16_t v_bt = vdupq_n_u8(static_cast<std::uint8_t>('`'));
        const uint8x16_t v_lf = vdupq_n_u8(static_cast<std::uint8_t>('\n'));
        while (i + 16 <= n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + i));
            const uint8x16_t hit = vorrq_u8(vceqq_u8(v, v_bt), vceqq_u8(v, v_lf));
            const std::uint64_t bits = neon_mask64(hit);
            if (bits) return i + (static_cast<std::size_t>(std::countr_zero(bits)) >> 2);
            i += 16;
        }
    }
#elif defined(VSL_TEXT_SIMD_AVX2)
    const __m256i v_bt = _mm256_set1_epi8('`');
    const __m256i v_lf = _mm256_set1_epi8('\n');
    while (i + 32 <= n) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        const __m256i hit = _mm256_or_si256(_mm256_cmpeq_epi8(v, v_bt), _mm256_cmpeq_epi8(v, v_lf));
        const std::uint32_t mask = static_cast<std::uint32_t>(_mm256_movemask_epi8(hit));
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 32;
    }
#elif defined(VSL_TEXT_SIMD_SSE2)
    const __m128i v_bt = _mm_set1_epi8('`');
    const __m128i v_lf = _mm_set1_epi8('\n');
    while (i + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        const __m128i hit = _mm_or_si128(_mm_cmpeq_epi8(v, v_bt), _mm_cmpeq_epi8(v, v_lf));
        const std::uint32_t mask = static_cast<std::uint32_t>(_mm_movemask_epi8(hit));
        if (mask) return i + static_cast<std::size_t>(std::countr_zero(mask));
        i += 16;
    }
#endif
    while (i < n && data[i] != '`' && data[i] != '\n') ++i;
    return i;
}

}  // namespace vsl::text::hal
