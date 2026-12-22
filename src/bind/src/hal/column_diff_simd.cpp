#include "column_diff_simd.hpp"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define VSL_BIND_SIMD_NEON 1
#elif defined(__AVX2__)
#include <immintrin.h>
#define VSL_BIND_SIMD_AVX2 1
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define VSL_BIND_SIMD_SSE2 1
#endif

namespace vsl::bind::hal {

namespace {

template <class T>
inline T load_u(const std::uint8_t* base, std::size_t idx) noexcept {
    T v{};
    std::memcpy(&v, base + idx * sizeof(T), sizeof(T));
    return v;
}

template <class T>
inline void store_u(std::uint8_t* base, std::size_t idx, T v) noexcept {
    std::memcpy(base + idx * sizeof(T), &v, sizeof(T));
}

inline bool f32_differs_eps(float a, float b, float eps) noexcept {
    if (std::isnan(a) && std::isnan(b)) return false;
    if (std::isnan(a) || std::isnan(b)) return true;
    return std::fabs(a - b) > eps;
}

inline bool f64_differs_eps(double a, double b, double eps) noexcept {
    if (std::isnan(a) && std::isnan(b)) return false;
    if (std::isnan(a) || std::isnan(b)) return true;
    return std::fabs(a - b) > eps;
}

#if defined(VSL_BIND_SIMD_NEON)
inline std::uint64_t neon_movemask_u8(uint8x16_t v) noexcept {
    const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(v), 4);
    return vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
}
#endif

}  // namespace

void diff_u8_exact(const void* cur_ptr,
                   void* shadow_ptr,
                   std::size_t count,
                   std::vector<std::uint32_t>& out_rows) {
    const auto* cur = static_cast<const std::uint8_t*>(cur_ptr);
    auto* shadow = static_cast<std::uint8_t*>(shadow_ptr);
    std::size_t i = 0;
#if defined(VSL_BIND_SIMD_NEON)
    while (i + 16u <= count) {
        const uint8x16_t a = vld1q_u8(cur + i);
        const uint8x16_t b = vld1q_u8(shadow + i);
        const uint8x16_t neq = vmvnq_u8(vceqq_u8(a, b));
        std::uint64_t mask = neon_movemask_u8(neq);
        while (mask != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(mask)) >> 2u;
            const std::size_t row = i + lane;
            shadow[row] = cur[row];
            out_rows.push_back(static_cast<std::uint32_t>(row));
            mask &= ~(std::uint64_t{0xFu} << (lane * 4u));
        }
        i += 16u;
    }
#elif defined(VSL_BIND_SIMD_AVX2)
    while (i + 32u <= count) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cur + i));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(shadow + i));
        const __m256i eq = _mm256_cmpeq_epi8(a, b);
        std::uint32_t neq_mask = ~static_cast<std::uint32_t>(_mm256_movemask_epi8(eq));
        while (neq_mask != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(neq_mask));
            const std::size_t row = i + lane;
            shadow[row] = cur[row];
            out_rows.push_back(static_cast<std::uint32_t>(row));
            neq_mask &= (neq_mask - 1u);
        }
        i += 32u;
    }
#elif defined(VSL_BIND_SIMD_SSE2)
    while (i + 16u <= count) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cur + i));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(shadow + i));
        const __m128i eq = _mm_cmpeq_epi8(a, b);
        std::uint32_t neq_mask = (~static_cast<std::uint32_t>(_mm_movemask_epi8(eq))) & 0xFFFFu;
        while (neq_mask != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(neq_mask));
            const std::size_t row = i + lane;
            shadow[row] = cur[row];
            out_rows.push_back(static_cast<std::uint32_t>(row));
            neq_mask &= (neq_mask - 1u);
        }
        i += 16u;
    }
#endif
    for (; i < count; ++i) {
        if (cur[i] != shadow[i]) {
            shadow[i] = cur[i];
            out_rows.push_back(static_cast<std::uint32_t>(i));
        }
    }
}

void diff_u32_exact(const void* cur_ptr,
                    void* shadow_ptr,
                    std::size_t count,
                    std::vector<std::uint32_t>& out_rows) {
    const auto* cur = static_cast<const std::uint8_t*>(cur_ptr);
    auto* shadow = static_cast<std::uint8_t*>(shadow_ptr);
    std::size_t i = 0;
#if defined(VSL_BIND_SIMD_NEON)
    while (i + 4u <= count) {
        const uint32x4_t a = vreinterpretq_u32_u8(vld1q_u8(cur + i * 4u));
        const uint32x4_t b = vreinterpretq_u32_u8(vld1q_u8(shadow + i * 4u));
        const uint32x4_t neq = vmvnq_u32(vceqq_u32(a, b));
        if (vmaxvq_u32(neq) != 0) {
            for (std::size_t k = 0; k < 4u; ++k) {
                const std::size_t row = i + k;
                const auto cv = load_u<std::uint32_t>(cur, row);
                if (cv != load_u<std::uint32_t>(shadow, row)) {
                    store_u<std::uint32_t>(shadow, row, cv);
                    out_rows.push_back(static_cast<std::uint32_t>(row));
                }
            }
        }
        i += 4u;
    }
#elif defined(VSL_BIND_SIMD_AVX2)
    while (i + 8u <= count) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cur + i * 4u));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(shadow + i * 4u));
        const __m256i eq = _mm256_cmpeq_epi32(a, b);
        std::uint32_t m = (~static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(eq)))) & 0xFFu;
        while (m != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(m));
            const std::size_t row = i + lane;
            store_u<std::uint32_t>(shadow, row, load_u<std::uint32_t>(cur, row));
            out_rows.push_back(static_cast<std::uint32_t>(row));
            m &= (m - 1u);
        }
        i += 8u;
    }
#elif defined(VSL_BIND_SIMD_SSE2)
    while (i + 4u <= count) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cur + i * 4u));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(shadow + i * 4u));
        const __m128i eq = _mm_cmpeq_epi32(a, b);
        std::uint32_t m = (~static_cast<std::uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(eq)))) & 0xFu;
        while (m != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(m));
            const std::size_t row = i + lane;
            store_u<std::uint32_t>(shadow, row, load_u<std::uint32_t>(cur, row));
            out_rows.push_back(static_cast<std::uint32_t>(row));
            m &= (m - 1u);
        }
        i += 4u;
    }
#endif
    for (; i < count; ++i) {
        const auto cv = load_u<std::uint32_t>(cur, i);
        if (cv != load_u<std::uint32_t>(shadow, i)) {
            store_u<std::uint32_t>(shadow, i, cv);
            out_rows.push_back(static_cast<std::uint32_t>(i));
        }
    }
}

void diff_u64_exact(const void* cur_ptr,
                    void* shadow_ptr,
                    std::size_t count,
                    std::vector<std::uint32_t>& out_rows) {
    const auto* cur = static_cast<const std::uint8_t*>(cur_ptr);
    auto* shadow = static_cast<std::uint8_t*>(shadow_ptr);
    std::size_t i = 0;
#if defined(VSL_BIND_SIMD_NEON)
    while (i + 2u <= count) {
        const uint64x2_t a = vreinterpretq_u64_u8(vld1q_u8(cur + i * 8u));
        const uint64x2_t b = vreinterpretq_u64_u8(vld1q_u8(shadow + i * 8u));
        const uint64x2_t x = veorq_u64(a, b);
        if ((vgetq_lane_u64(x, 0) | vgetq_lane_u64(x, 1)) != 0) {
            for (std::size_t k = 0; k < 2u; ++k) {
                const std::size_t row = i + k;
                const auto cv = load_u<std::uint64_t>(cur, row);
                if (cv != load_u<std::uint64_t>(shadow, row)) {
                    store_u<std::uint64_t>(shadow, row, cv);
                    out_rows.push_back(static_cast<std::uint32_t>(row));
                }
            }
        }
        i += 2u;
    }
#elif defined(VSL_BIND_SIMD_AVX2)
    while (i + 4u <= count) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cur + i * 8u));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(shadow + i * 8u));
        const __m256i eq = _mm256_cmpeq_epi64(a, b);
        std::uint32_t m = (~static_cast<std::uint32_t>(_mm256_movemask_pd(_mm256_castsi256_pd(eq)))) & 0xFu;
        while (m != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(m));
            const std::size_t row = i + lane;
            store_u<std::uint64_t>(shadow, row, load_u<std::uint64_t>(cur, row));
            out_rows.push_back(static_cast<std::uint32_t>(row));
            m &= (m - 1u);
        }
        i += 4u;
    }
#elif defined(VSL_BIND_SIMD_SSE2)
    while (i + 2u <= count) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cur + i * 8u));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(shadow + i * 8u));
        const __m128i eq32 = _mm_cmpeq_epi32(a, b);
        if (static_cast<std::uint32_t>(_mm_movemask_epi8(eq32)) != 0xFFFFu) {
            for (std::size_t k = 0; k < 2u; ++k) {
                const std::size_t row = i + k;
                const auto cv = load_u<std::uint64_t>(cur, row);
                if (cv != load_u<std::uint64_t>(shadow, row)) {
                    store_u<std::uint64_t>(shadow, row, cv);
                    out_rows.push_back(static_cast<std::uint32_t>(row));
                }
            }
        }
        i += 2u;
    }
#endif
    for (; i < count; ++i) {
        const auto cv = load_u<std::uint64_t>(cur, i);
        if (cv != load_u<std::uint64_t>(shadow, i)) {
            store_u<std::uint64_t>(shadow, i, cv);
            out_rows.push_back(static_cast<std::uint32_t>(i));
        }
    }
}

void diff_f32_epsilon(const void* cur_ptr,
                      void* shadow_ptr,
                      std::size_t count,
                      float eps,
                      std::vector<std::uint32_t>& out_rows) {
    const auto* cur = static_cast<const std::uint8_t*>(cur_ptr);
    auto* shadow = static_cast<std::uint8_t*>(shadow_ptr);
    std::size_t i = 0;
#if defined(VSL_BIND_SIMD_NEON)
    const float32x4_t v_eps = vdupq_n_f32(eps);
    while (i + 4u <= count) {
        const float32x4_t a = vreinterpretq_f32_u8(vld1q_u8(cur + i * 4u));
        const float32x4_t b = vreinterpretq_f32_u8(vld1q_u8(shadow + i * 4u));
        const float32x4_t diff = vabdq_f32(a, b);
        const uint32x4_t within = vcleq_f32(diff, v_eps);
        if (vminvq_u32(within) == 0) {
            for (std::size_t k = 0; k < 4u; ++k) {
                const std::size_t row = i + k;
                const float cv = load_u<float>(cur, row);
                if (f32_differs_eps(cv, load_u<float>(shadow, row), eps)) {
                    store_u<float>(shadow, row, cv);
                    out_rows.push_back(static_cast<std::uint32_t>(row));
                }
            }
        }
        i += 4u;
    }
#elif defined(VSL_BIND_SIMD_AVX2)
    const __m256 v_eps = _mm256_set1_ps(eps);
    const __m256 sign_mask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    while (i + 8u <= count) {
        const __m256 a = _mm256_castsi256_ps(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(cur + i * 4u)));
        const __m256 b = _mm256_castsi256_ps(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(shadow + i * 4u)));
        const __m256 diff = _mm256_and_ps(_mm256_sub_ps(a, b), sign_mask);
        const __m256 within = _mm256_cmp_ps(diff, v_eps, _CMP_LE_OQ);
        std::uint32_t m = (~static_cast<std::uint32_t>(_mm256_movemask_ps(within))) & 0xFFu;
        while (m != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(m));
            const std::size_t row = i + lane;
            const float cv = load_u<float>(cur, row);
            if (f32_differs_eps(cv, load_u<float>(shadow, row), eps)) {
                store_u<float>(shadow, row, cv);
                out_rows.push_back(static_cast<std::uint32_t>(row));
            }
            m &= (m - 1u);
        }
        i += 8u;
    }
#elif defined(VSL_BIND_SIMD_SSE2)
    const __m128 v_eps = _mm_set1_ps(eps);
    const __m128 sign_mask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    while (i + 4u <= count) {
        const __m128 a = _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cur + i * 4u)));
        const __m128 b = _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(shadow + i * 4u)));
        const __m128 diff = _mm_and_ps(_mm_sub_ps(a, b), sign_mask);
        const __m128 within = _mm_cmple_ps(diff, v_eps);
        std::uint32_t m = (~static_cast<std::uint32_t>(_mm_movemask_ps(within))) & 0xFu;
        while (m != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(m));
            const std::size_t row = i + lane;
            const float cv = load_u<float>(cur, row);
            if (f32_differs_eps(cv, load_u<float>(shadow, row), eps)) {
                store_u<float>(shadow, row, cv);
                out_rows.push_back(static_cast<std::uint32_t>(row));
            }
            m &= (m - 1u);
        }
        i += 4u;
    }
#endif
    for (; i < count; ++i) {
        const float cv = load_u<float>(cur, i);
        if (f32_differs_eps(cv, load_u<float>(shadow, i), eps)) {
            store_u<float>(shadow, i, cv);
            out_rows.push_back(static_cast<std::uint32_t>(i));
        }
    }
}

void diff_f64_epsilon(const void* cur_ptr,
                      void* shadow_ptr,
                      std::size_t count,
                      double eps,
                      std::vector<std::uint32_t>& out_rows) {
    const auto* cur = static_cast<const std::uint8_t*>(cur_ptr);
    auto* shadow = static_cast<std::uint8_t*>(shadow_ptr);
    std::size_t i = 0;
#if defined(VSL_BIND_SIMD_NEON)
    const float64x2_t v_eps = vdupq_n_f64(eps);
    while (i + 2u <= count) {
        const float64x2_t a = vreinterpretq_f64_u8(vld1q_u8(cur + i * 8u));
        const float64x2_t b = vreinterpretq_f64_u8(vld1q_u8(shadow + i * 8u));
        const float64x2_t diff = vabdq_f64(a, b);
        const uint64x2_t within = vcleq_f64(diff, v_eps);
        if ((vgetq_lane_u64(within, 0) & vgetq_lane_u64(within, 1)) == 0) {
            for (std::size_t k = 0; k < 2u; ++k) {
                const std::size_t row = i + k;
                const double cv = load_u<double>(cur, row);
                if (f64_differs_eps(cv, load_u<double>(shadow, row), eps)) {
                    store_u<double>(shadow, row, cv);
                    out_rows.push_back(static_cast<std::uint32_t>(row));
                }
            }
        }
        i += 2u;
    }
#elif defined(VSL_BIND_SIMD_AVX2)
    const __m256d v_eps = _mm256_set1_pd(eps);
    const __m256d sign_mask = _mm256_castsi256_pd(_mm256_set1_epi64x(0x7FFFFFFFFFFFFFFFll));
    while (i + 4u <= count) {
        const __m256d a = _mm256_castsi256_pd(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(cur + i * 8u)));
        const __m256d b = _mm256_castsi256_pd(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(shadow + i * 8u)));
        const __m256d diff = _mm256_and_pd(_mm256_sub_pd(a, b), sign_mask);
        const __m256d within = _mm256_cmp_pd(diff, v_eps, _CMP_LE_OQ);
        std::uint32_t m = (~static_cast<std::uint32_t>(_mm256_movemask_pd(within))) & 0xFu;
        while (m != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(m));
            const std::size_t row = i + lane;
            const double cv = load_u<double>(cur, row);
            if (f64_differs_eps(cv, load_u<double>(shadow, row), eps)) {
                store_u<double>(shadow, row, cv);
                out_rows.push_back(static_cast<std::uint32_t>(row));
            }
            m &= (m - 1u);
        }
        i += 4u;
    }
#elif defined(VSL_BIND_SIMD_SSE2)
    const __m128d v_eps = _mm_set1_pd(eps);
    const __m128d sign_mask = _mm_castsi128_pd(_mm_set1_epi64x(0x7FFFFFFFFFFFFFFFll));
    while (i + 2u <= count) {
        const __m128d a = _mm_castsi128_pd(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cur + i * 8u)));
        const __m128d b = _mm_castsi128_pd(_mm_loadu_si128(reinterpret_cast<const __m128i*>(shadow + i * 8u)));
        const __m128d diff = _mm_and_pd(_mm_sub_pd(a, b), sign_mask);
        const __m128d within = _mm_cmple_pd(diff, v_eps);
        std::uint32_t m = (~static_cast<std::uint32_t>(_mm_movemask_pd(within))) & 0x3u;
        while (m != 0) {
            const std::size_t lane = static_cast<std::size_t>(std::countr_zero(m));
            const std::size_t row = i + lane;
            const double cv = load_u<double>(cur, row);
            if (f64_differs_eps(cv, load_u<double>(shadow, row), eps)) {
                store_u<double>(shadow, row, cv);
                out_rows.push_back(static_cast<std::uint32_t>(row));
            }
            m &= (m - 1u);
        }
        i += 2u;
    }
#endif
    for (; i < count; ++i) {
        const double cv = load_u<double>(cur, i);
        if (f64_differs_eps(cv, load_u<double>(shadow, i), eps)) {
            store_u<double>(shadow, i, cv);
            out_rows.push_back(static_cast<std::uint32_t>(i));
        }
    }
}

}  // namespace vsl::bind::hal
