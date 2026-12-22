#include "vsl/model/xxh3.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define VSL_XXH3_NEON 1
#elif defined(__AVX2__)
#include <immintrin.h>
#define VSL_XXH3_AVX2 1
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define VSL_XXH3_SSE2 1
#endif

namespace vsl::xxh3_detail {

namespace {

constexpr std::size_t kSecretSize = 192;
constexpr std::size_t kStripeLen = 64;
constexpr std::size_t kSecretConsumeRate = 8;
constexpr std::size_t kStripesPerBlock = (kSecretSize - kStripeLen) / kSecretConsumeRate;
constexpr std::size_t kBlockLen = kStripeLen * kStripesPerBlock;

#if defined(VSL_XXH3_NEON)
void accumulate_512_neon(uint64x2_t acc[4], const std::uint8_t* input,
                         const std::uint8_t* secret) noexcept {
    for (std::size_t i = 0; i < 4; ++i) {
        const uint64x2_t data_vec = vreinterpretq_u64_u8(vld1q_u8(input + 16 * i));
        const uint64x2_t key_vec = vreinterpretq_u64_u8(vld1q_u8(secret + 16 * i));
        const uint64x2_t data_key = veorq_u64(data_vec, key_vec);
        const uint32x2_t dk_lo = vmovn_u64(data_key);
        const uint32x2_t dk_hi = vshrn_n_u64(data_key, 32);
        const uint64x2_t data_swap = vextq_u64(data_vec, data_vec, 1);
        acc[i] = vmlal_u32(vaddq_u64(acc[i], data_swap), dk_lo, dk_hi);
    }
}

void scramble_acc_neon(uint64x2_t acc[4], const std::uint8_t* secret) noexcept {
    const uint32x2_t prime = vdup_n_u32(kPrime32_1);
    for (std::size_t i = 0; i < 4; ++i) {
        const uint64x2_t key_vec = vreinterpretq_u64_u8(vld1q_u8(secret + 16 * i));
        const uint64x2_t xored = veorq_u64(veorq_u64(acc[i], vshrq_n_u64(acc[i], 47)), key_vec);
        const uint32x2_t lo = vmovn_u64(xored);
        const uint32x2_t hi = vshrn_n_u64(xored, 32);
        const uint64x2_t prod_hi = vmull_u32(hi, prime);
        acc[i] = vmlal_u32(vshlq_n_u64(prod_hi, 32), lo, prime);
    }
}

std::uint64_t hash_long_simd(const std::uint8_t* input, std::size_t len,
                             const std::uint8_t* secret) noexcept {
    alignas(16) std::uint64_t init[8] = {
        kPrime32_3, kPrime64_1, kPrime64_2, kPrime64_3,
        kPrime64_4, kPrime32_2, kPrime64_5, kPrime32_1,
    };
    uint64x2_t acc[4] = {
        vld1q_u64(init + 0), vld1q_u64(init + 2),
        vld1q_u64(init + 4), vld1q_u64(init + 6),
    };

    const std::size_t nb_blocks = (len - 1) / kBlockLen;
    for (std::size_t n = 0; n < nb_blocks; ++n) {
        const std::uint8_t* block = input + n * kBlockLen;
        for (std::size_t s = 0; s < kStripesPerBlock; ++s) {
            accumulate_512_neon(acc, block + s * kStripeLen, secret + s * kSecretConsumeRate);
        }
        scramble_acc_neon(acc, secret + kSecretSize - kStripeLen);
    }

    const std::size_t nb_stripes = ((len - 1) - (kBlockLen * nb_blocks)) / kStripeLen;
    const std::uint8_t* tail = input + nb_blocks * kBlockLen;
    for (std::size_t s = 0; s < nb_stripes; ++s) {
        accumulate_512_neon(acc, tail + s * kStripeLen, secret + s * kSecretConsumeRate);
    }
    accumulate_512_neon(acc, input + len - kStripeLen, secret + kSecretSize - kStripeLen - 7);

    alignas(16) std::uint64_t out[8];
    for (std::size_t i = 0; i < 4; ++i) vst1q_u64(out + 2 * i, acc[i]);
    return merge_accs(out, secret + 11, static_cast<std::uint64_t>(len) * kPrime64_1);
}

#elif defined(VSL_XXH3_AVX2)
void accumulate_512_avx2(__m256i acc[2], const std::uint8_t* input,
                         const std::uint8_t* secret) noexcept {
    for (std::size_t i = 0; i < 2; ++i) {
        const __m256i data_vec = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input + 32 * i));
        const __m256i key_vec = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(secret + 32 * i));
        const __m256i data_key = _mm256_xor_si256(data_vec, key_vec);
        const __m256i product = _mm256_mul_epu32(data_key, _mm256_srli_epi64(data_key, 32));
        const __m256i data_swap = _mm256_shuffle_epi32(data_vec, _MM_SHUFFLE(1, 0, 3, 2));
        acc[i] = _mm256_add_epi64(_mm256_add_epi64(acc[i], data_swap), product);
    }
}

void scramble_acc_avx2(__m256i acc[2], const std::uint8_t* secret) noexcept {
    const __m256i prime = _mm256_set1_epi32(static_cast<int>(kPrime32_1));
    for (std::size_t i = 0; i < 2; ++i) {
        const __m256i key_vec = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(secret + 32 * i));
        const __m256i xored = _mm256_xor_si256(_mm256_xor_si256(acc[i], _mm256_srli_epi64(acc[i], 47)), key_vec);
        const __m256i prod_lo = _mm256_mul_epu32(xored, prime);
        const __m256i prod_hi = _mm256_mul_epu32(_mm256_srli_epi64(xored, 32), prime);
        acc[i] = _mm256_add_epi64(prod_lo, _mm256_slli_epi64(prod_hi, 32));
    }
}

std::uint64_t hash_long_simd(const std::uint8_t* input, std::size_t len,
                             const std::uint8_t* secret) noexcept {
    alignas(32) std::uint64_t init[8] = {
        kPrime32_3, kPrime64_1, kPrime64_2, kPrime64_3,
        kPrime64_4, kPrime32_2, kPrime64_5, kPrime32_1,
    };
    __m256i acc[2] = {
        _mm256_load_si256(reinterpret_cast<const __m256i*>(init + 0)),
        _mm256_load_si256(reinterpret_cast<const __m256i*>(init + 4)),
    };

    const std::size_t nb_blocks = (len - 1) / kBlockLen;
    for (std::size_t n = 0; n < nb_blocks; ++n) {
        const std::uint8_t* block = input + n * kBlockLen;
        for (std::size_t s = 0; s < kStripesPerBlock; ++s) {
            accumulate_512_avx2(acc, block + s * kStripeLen, secret + s * kSecretConsumeRate);
        }
        scramble_acc_avx2(acc, secret + kSecretSize - kStripeLen);
    }

    const std::size_t nb_stripes = ((len - 1) - (kBlockLen * nb_blocks)) / kStripeLen;
    const std::uint8_t* tail = input + nb_blocks * kBlockLen;
    for (std::size_t s = 0; s < nb_stripes; ++s) {
        accumulate_512_avx2(acc, tail + s * kStripeLen, secret + s * kSecretConsumeRate);
    }
    accumulate_512_avx2(acc, input + len - kStripeLen, secret + kSecretSize - kStripeLen - 7);

    alignas(32) std::uint64_t out[8];
    _mm256_store_si256(reinterpret_cast<__m256i*>(out + 0), acc[0]);
    _mm256_store_si256(reinterpret_cast<__m256i*>(out + 4), acc[1]);
    return merge_accs(out, secret + 11, static_cast<std::uint64_t>(len) * kPrime64_1);
}

#elif defined(VSL_XXH3_SSE2)
void accumulate_512_sse2(__m128i acc[4], const std::uint8_t* input,
                         const std::uint8_t* secret) noexcept {
    for (std::size_t i = 0; i < 4; ++i) {
        const __m128i data_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(input + 16 * i));
        const __m128i key_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(secret + 16 * i));
        const __m128i data_key = _mm_xor_si128(data_vec, key_vec);
        const __m128i product = _mm_mul_epu32(data_key, _mm_srli_epi64(data_key, 32));
        const __m128i data_swap = _mm_shuffle_epi32(data_vec, _MM_SHUFFLE(1, 0, 3, 2));
        acc[i] = _mm_add_epi64(_mm_add_epi64(acc[i], data_swap), product);
    }
}

void scramble_acc_sse2(__m128i acc[4], const std::uint8_t* secret) noexcept {
    const __m128i prime = _mm_set1_epi32(static_cast<int>(kPrime32_1));
    for (std::size_t i = 0; i < 4; ++i) {
        const __m128i key_vec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(secret + 16 * i));
        const __m128i xored = _mm_xor_si128(_mm_xor_si128(acc[i], _mm_srli_epi64(acc[i], 47)), key_vec);
        const __m128i prod_lo = _mm_mul_epu32(xored, prime);
        const __m128i prod_hi = _mm_mul_epu32(_mm_srli_epi64(xored, 32), prime);
        acc[i] = _mm_add_epi64(prod_lo, _mm_slli_epi64(prod_hi, 32));
    }
}

std::uint64_t hash_long_simd(const std::uint8_t* input, std::size_t len,
                             const std::uint8_t* secret) noexcept {
    alignas(16) std::uint64_t init[8] = {
        kPrime32_3, kPrime64_1, kPrime64_2, kPrime64_3,
        kPrime64_4, kPrime32_2, kPrime64_5, kPrime32_1,
    };
    __m128i acc[4] = {
        _mm_load_si128(reinterpret_cast<const __m128i*>(init + 0)),
        _mm_load_si128(reinterpret_cast<const __m128i*>(init + 2)),
        _mm_load_si128(reinterpret_cast<const __m128i*>(init + 4)),
        _mm_load_si128(reinterpret_cast<const __m128i*>(init + 6)),
    };

    const std::size_t nb_blocks = (len - 1) / kBlockLen;
    for (std::size_t n = 0; n < nb_blocks; ++n) {
        const std::uint8_t* block = input + n * kBlockLen;
        for (std::size_t s = 0; s < kStripesPerBlock; ++s) {
            accumulate_512_sse2(acc, block + s * kStripeLen, secret + s * kSecretConsumeRate);
        }
        scramble_acc_sse2(acc, secret + kSecretSize - kStripeLen);
    }

    const std::size_t nb_stripes = ((len - 1) - (kBlockLen * nb_blocks)) / kStripeLen;
    const std::uint8_t* tail = input + nb_blocks * kBlockLen;
    for (std::size_t s = 0; s < nb_stripes; ++s) {
        accumulate_512_sse2(acc, tail + s * kStripeLen, secret + s * kSecretConsumeRate);
    }
    accumulate_512_sse2(acc, input + len - kStripeLen, secret + kSecretSize - kStripeLen - 7);

    alignas(16) std::uint64_t out[8];
    for (std::size_t i = 0; i < 4; ++i) {
        _mm_store_si128(reinterpret_cast<__m128i*>(out + 2 * i), acc[i]);
    }
    return merge_accs(out, secret + 11, static_cast<std::uint64_t>(len) * kPrime64_1);
}
#endif

[[maybe_unused]] std::uint64_t hash_long_scalar(const std::uint8_t* input, std::size_t len,
                                                const std::uint8_t* secret) noexcept {
    std::uint64_t acc[8] = {
        kPrime32_3, kPrime64_1, kPrime64_2, kPrime64_3,
        kPrime64_4, kPrime32_2, kPrime64_5, kPrime32_1,
    };

    const std::size_t nb_blocks = (len - 1) / kBlockLen;
    for (std::size_t n = 0; n < nb_blocks; ++n) {
        for (std::size_t s = 0; s < kStripesPerBlock; ++s) {
            accumulate_512(acc, input + n * kBlockLen + s * kStripeLen,
                           secret + s * kSecretConsumeRate);
        }
        scramble_acc(acc, secret + kSecretSize - kStripeLen);
    }

    const std::size_t nb_stripes = ((len - 1) - (kBlockLen * nb_blocks)) / kStripeLen;
    for (std::size_t s = 0; s < nb_stripes; ++s) {
        accumulate_512(acc, input + nb_blocks * kBlockLen + s * kStripeLen,
                       secret + s * kSecretConsumeRate);
    }
    accumulate_512(acc, input + len - kStripeLen, secret + kSecretSize - kStripeLen - 7);
    return merge_accs(acc, secret + 11, static_cast<std::uint64_t>(len) * kPrime64_1);
}

}  // namespace

std::uint64_t hash_long_internal(const std::uint8_t* input, std::size_t len,
                                 const std::uint8_t* secret) noexcept {
#if defined(VSL_XXH3_NEON) || defined(VSL_XXH3_AVX2) || defined(VSL_XXH3_SSE2)
    if constexpr (std::endian::native == std::endian::little) {
        return hash_long_simd(input, len, secret);
    }
#endif
    return hash_long_scalar(input, len, secret);
}

}  // namespace vsl::xxh3_detail
