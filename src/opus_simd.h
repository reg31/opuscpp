#ifndef OPUSCPP_INTERNAL_SIMD_H
#define OPUSCPP_INTERNAL_SIMD_H

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) || defined(_M_ARM64)
#define OPUSCPP_SIMD_NEON 1
#if defined(_MSC_VER) && !defined(__clang__)
#include <arm64_neon.h>
#else
#include <arm_neon.h>
#endif
#elif defined(__x86_64__) || defined(_M_X64)
#define OPUSCPP_SIMD_AVX2 1
#include <immintrin.h>
#endif

#if defined(OPUSCPP_SIMD_NEON) || defined(OPUSCPP_SIMD_AVX2)
#define OPUSCPP_HAS_SIMD 1
namespace opuscpp_simd {

#if defined(OPUSCPP_SIMD_NEON)
inline int32x4_t lpc_terms(int16x8_t h, uint16x8_t l, int16x8_t c) noexcept {
  const auto words = vreinterpretq_u16_s16(h);
  const auto a = vreinterpretq_s32_u16(vzip1q_u16(l, words));
  const auto b = vreinterpretq_s32_u16(vzip2q_u16(l, words));
  return vaddq_s32(vqdmulhq_s32(a, vshll_n_s16(vget_low_s16(c), 15)),
                   vqdmulhq_s32(b, vshll_high_n_s16(c, 15)));
}

#else
inline __m256i lpc_terms(__m256i h, __m256i l, __m256i c) noexcept {
  const auto floor = _mm256_sub_epi16(_mm256_mulhi_epu16(l, c), _mm256_and_si256(l, _mm256_srai_epi16(c, 15)));
  return _mm256_add_epi32(_mm256_madd_epi16(h, c), _mm256_madd_epi16(floor, _mm256_set1_epi16(1)));
}

#endif

[[nodiscard]] inline auto lpc_terms16(const std::int16_t* high, const std::uint16_t* low, const std::int16_t* taps) noexcept {
#if defined(OPUSCPP_SIMD_NEON)
  return vaddq_s32(lpc_terms(vld1q_s16(high), vld1q_u16(low), vld1q_s16(taps)),
                   lpc_terms(vld1q_s16(high + 8), vld1q_u16(low + 8), vld1q_s16(taps + 8)));
#else
  const auto h = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(high));
  const auto l = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(low));
  const auto c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(taps));
  return lpc_terms(h, l, c);
#endif
}

}
#endif
#endif
