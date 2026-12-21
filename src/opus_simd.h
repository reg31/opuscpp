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

inline std::int32_t sum_words(int32x4_t sum) noexcept {
  return std::bit_cast<std::int32_t>(vaddvq_u32(vreinterpretq_u32_s32(sum)));
}
#else
inline std::int32_t sum_words(__m128i sum) noexcept {
  sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, _MM_SHUFFLE(1, 0, 3, 2)));
  sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, _MM_SHUFFLE(2, 3, 0, 1)));
  return _mm_cvtsi128_si32(sum);
}
inline __m256i lpc_terms(__m256i h, __m256i l, __m256i c) noexcept {
  const auto floor = _mm256_sub_epi16(_mm256_mulhi_epu16(l, c), _mm256_and_si256(l, _mm256_srai_epi16(c, 15)));
  return _mm256_add_epi32(_mm256_madd_epi16(h, c), _mm256_madd_epi16(floor, _mm256_set1_epi16(1)));
}

inline std::int32_t sum_words(__m256i sum) noexcept {
  return sum_words(_mm_add_epi32(_mm256_castsi256_si128(sum), _mm256_extracti128_si256(sum, 1)));
}
#endif

[[nodiscard]] inline std::int32_t lpc16(const std::int16_t* high, const std::uint16_t* low,
                                        const std::int16_t* taps) noexcept {
#if defined(OPUSCPP_SIMD_NEON)
  const auto total = vaddq_s32(lpc_terms(vld1q_s16(high), vld1q_u16(low), vld1q_s16(taps)),
                               lpc_terms(vld1q_s16(high + 8), vld1q_u16(low + 8), vld1q_s16(taps + 8)));
  return sum_words(total);
#else
  const auto h = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(high));
  const auto l = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(low));
  const auto c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(taps));
  return sum_words(lpc_terms(h, l, c));
#endif
}
inline void resampler_up2_hq(std::int32_t* state, std::int16_t* out, const std::int16_t* in, int length,
                             const std::array<std::int16_t, 3>& early,
                             const std::array<std::int16_t, 3>& late) noexcept {
#if defined(OPUSCPP_SIMD_NEON)
  using Pair = int32x2_t;
  const auto pair = [](int a, int b) {
    return vset_lane_s32(b, vdup_n_s32(a), 1);
  };
  const auto extend = [](int v) {
    return vdup_n_s32(v);
  };
  const auto add = [](Pair a, Pair b) {
    return vadd_s32(a, b);
  };
  const auto sub = [](Pair a, Pair b) {
    return vsub_s32(a, b);
  };
  const auto mul = [](Pair a, Pair b) {
    return vqdmulh_s32(a, b);
  };
  const auto low = [](Pair a) {
    return vget_lane_s32(a, 0);
  };
  const auto high = [](Pair a) {
    return vget_lane_s32(a, 1);
  };
  const auto coefficient_pair = [&](int i) {
    return vshl_n_s32(pair(early[i], late[i]), 15);
  };
#else
  using Pair = __m128i;
  const auto pair = [](int a, int b) {
    return _mm_setr_epi32(a, 0, b, 0);
  };
  const auto extend = [](int v) {
    return _mm_set1_epi32(v);
  };
  const auto add = [](Pair a, Pair b) {
    return _mm_add_epi32(a, b);
  };
  const auto sub = [](Pair a, Pair b) {
    return _mm_sub_epi32(a, b);
  };
  const auto mul = [](Pair a, Pair b) {
    return _mm_srli_epi64(_mm_mul_epi32(a, b), 16);
  };
  const auto low = [](Pair a) {
    return _mm_cvtsi128_si32(a);
  };
  const auto high = [](Pair a) {
    return _mm_extract_epi32(a, 2);
  };
  const auto coefficient_pair = [&](int i) {
    return pair(early[i], late[i]);
  };
#endif
  Pair s0 = pair(state[0], state[3]), s1 = pair(state[1], state[4]), s2 = pair(state[2], state[5]);
  const auto c0 = coefficient_pair(0);
  const auto c1 = coefficient_pair(1);
  const auto c2 = coefficient_pair(2);
  const auto filter = [&]<bool Last>(Pair v, Pair& state, Pair c) {
    const auto delta = sub(v, state);
    auto scaled = mul(delta, c);
    if constexpr (Last)
      scaled = add(scaled, delta);
    const auto y = add(state, scaled);
    state = add(v, scaled);
    return y;
  };
  for (int i = 0; i < length; ++i) {
    auto v = extend(static_cast<std::int32_t>(in[i]) * 1024);
    v = filter.template operator()<false>(v, s0, c0);
    v = filter.template operator()<false>(v, s1, c1);
    v = filter.template operator()<true>(v, s2, c2);
#if defined(OPUSCPP_SIMD_NEON)
    if constexpr (std::endian::native == std::endian::little) {
      const auto rounded = vrshr_n_s32(v, 10);
      const auto bounded = vmin_s32(vmax_s32(rounded, vdup_n_s32(-32768)), vdup_n_s32(32767));
      const auto narrowed = vmovn_s32(vcombine_s32(bounded, bounded));
      const auto packed = vget_lane_u32(vreinterpret_u32_s16(narrowed), 0);
      std::memcpy(out + 2 * i, &packed, sizeof(packed));
    } else {
      const auto round = [](std::int32_t sample) noexcept {
        return static_cast<std::int16_t>(std::clamp(((sample >> 9) + 1) >> 1, -32768, 32767));
      };
      out[2 * i] = round(low(v));
      out[2 * i + 1] = round(high(v));
    }
#else
    const auto rounded = _mm_srai_epi32(_mm_add_epi32(_mm_srai_epi32(v, 9), _mm_set1_epi32(1)), 1);
    const auto packed_lanes = _mm_shuffle_epi32(rounded, _MM_SHUFFLE(2, 0, 2, 0));
    const auto packed = _mm_cvtsi128_si32(_mm_packs_epi32(packed_lanes, packed_lanes));
    std::memcpy(out + 2 * i, &packed, 4);
#endif
  }
  state[0] = low(s0);
  state[1] = low(s1);
  state[2] = low(s2);
  state[3] = high(s0);
  state[4] = high(s1);
  state[5] = high(s2);
}

#if defined(OPUSCPP_SIMD_NEON)
inline std::int32_t fir_dot8(int16x8_t samples, int16x8_t coefficients) noexcept {
  const auto products = vmull_s16(vget_low_s16(samples), vget_low_s16(coefficients));
  return vaddvq_s32(vmlal_high_s16(products, samples, coefficients));
}

struct FirThreePhases {
  int16x8_t first, second, third;

  FirThreePhases(const std::int16_t* phase_first, const std::int16_t* phase_second, const std::int16_t* phase_third) noexcept
      : first(vld1q_s16(phase_first)), second(vld1q_s16(phase_second)), third(vld1q_s16(phase_third)) {}

  template <bool AdvanceThird = true>
  auto operator()(const std::int16_t* window) const noexcept -> std::array<std::int32_t, 3> {
    const auto samples = vld1q_s16(window);
    return {fir_dot8(samples, first), fir_dot8(samples, second), fir_dot8(AdvanceThird ? vld1q_s16(window + 1) : samples, third)};
  }
};
#else
struct FirThreePhases {
  __m256i first_two;
  __m128i third;

  FirThreePhases(const std::int16_t* phase_first, const std::int16_t* phase_second, const std::int16_t* phase_third) noexcept
      : first_two(_mm256_set_m128i(_mm_loadu_si128(reinterpret_cast<const __m128i*>(phase_second)),
                                   _mm_loadu_si128(reinterpret_cast<const __m128i*>(phase_first)))),
        third(_mm_loadu_si128(reinterpret_cast<const __m128i*>(phase_third))) {}

  template <bool AdvanceThird = true>
  auto operator()(const std::int16_t* window) const noexcept -> std::array<std::int32_t, 3> {
    const auto samples = _mm_loadu_si128(reinterpret_cast<const __m128i*>(window));
    auto pairs = _mm256_madd_epi16(_mm256_broadcastsi128_si256(samples), first_two);
    pairs = _mm256_add_epi32(pairs, _mm256_shuffle_epi32(pairs, _MM_SHUFFLE(1, 0, 3, 2)));
    pairs = _mm256_add_epi32(pairs, _mm256_shuffle_epi32(pairs, _MM_SHUFFLE(2, 3, 0, 1)));
    const auto tail = AdvanceThird ? _mm_loadu_si128(reinterpret_cast<const __m128i*>(window + 1)) : samples;
    return {_mm_cvtsi128_si32(_mm256_castsi256_si128(pairs)),
            _mm_cvtsi128_si32(_mm256_extracti128_si256(pairs, 1)), sum_words(_mm_madd_epi16(tail, third))};
  }
};
#endif

struct DecoderLpcTaps {
#if defined(OPUSCPP_SIMD_NEON)
  std::array<std::int32_t, 12> older{};
#else
  std::array<std::int16_t, 16> older{};
#endif
  std::array<std::int16_t, 4> newest{};
};

inline DecoderLpcTaps prepare_decoder_lpc(const std::int16_t* coefficients) noexcept {
  DecoderLpcTaps taps;
#if defined(OPUSCPP_SIMD_AVX2)
  constexpr int slots[]{0, 1, 2, 3, 8, 9, 10, 11, 4, 5, 6, 7};
  for (int i = 0; i < 12; ++i)
    taps.older[slots[i]] = coefficients[15 - i];
#else
  for (int i = 0; i < 12; ++i)
    taps.older[i] = static_cast<std::int32_t>(coefficients[15 - i]) * 32768;
#endif
  for (int i = 0; i < 4; ++i)
    taps.newest[i] = coefficients[i];
  return taps;
}

[[nodiscard]] inline std::int32_t decoder_lpc16(const std::int32_t* end, const DecoderLpcTaps& taps, std::int32_t h1, std::int32_t h2,
                                                std::int32_t h3, std::int32_t h4) noexcept {
#if defined(OPUSCPP_SIMD_NEON)
  const auto* coefficients = taps.older.data();
  const auto a = vqdmulhq_s32(vld1q_s32(end - 16), vld1q_s32(coefficients));
  const auto b = vqdmulhq_s32(vld1q_s32(end - 12), vld1q_s32(coefficients + 4));
  const auto c = vqdmulhq_s32(vld1q_s32(end - 8), vld1q_s32(coefficients + 8));
  const auto older = sum_words(vaddq_s32(vaddq_s32(a, b), c));
#else
  const auto a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(end - 16));
  const auto b = _mm256_zextsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(end - 8)));
  const auto h = _mm256_packs_epi32(_mm256_srai_epi32(a, 16), _mm256_srai_epi32(b, 16));
  const auto l = _mm256_packs_epi32(_mm256_srai_epi32(_mm256_slli_epi32(a, 16), 16), _mm256_srai_epi32(_mm256_slli_epi32(b, 16), 16));
  const auto older = sum_words(lpc_terms(h, l, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(taps.older.data()))));
#endif
  const auto tap = [&](std::int32_t value, int i) {
    const auto h = static_cast<std::int64_t>(value);
    return static_cast<std::uint32_t>((h * taps.newest[i]) >> 16);
  };
  return std::bit_cast<std::int32_t>(8u + static_cast<std::uint32_t>(older) + tap(h2, 1) + tap(h3, 2) + tap(h4, 3) + tap(h1, 0));
}

#if defined(OPUSCPP_SIMD_NEON)
template <unsigned ExponentLimit = 255>
#endif
inline bool finite_samples(const float* input, int count) noexcept {
  int i = 0;
#if defined(OPUSCPP_SIMD_AVX2)
  const auto exponent = _mm256_set1_epi32(0x7f800000);
  auto exceptions = _mm256_setzero_si256();
  for (; i + 8 <= count; i += 8) {
    const auto bits = _mm256_castps_si256(_mm256_loadu_ps(input + i));
    exceptions = _mm256_or_si256(exceptions, _mm256_cmpeq_epi32(_mm256_and_si256(bits, exponent), exponent));
  }
  if (!_mm256_testz_si256(exceptions, exceptions))
    return false;
#else
  auto largest = vdupq_n_u32(0);
  auto other = largest;
  for (; i + 8 <= count; i += 8) {
    const auto a = vreinterpretq_u32_f32(vld1q_f32(input + i));
    const auto b = vreinterpretq_u32_f32(vld1q_f32(input + i + 4));
    largest = vmaxq_u32(largest, vshlq_n_u32(a, 1));
    other = vmaxq_u32(other, vshlq_n_u32(b, 1));
  }
  largest = vmaxq_u32(largest, other);
  for (; i + 4 <= count; i += 4) {
    const auto bits = vreinterpretq_u32_f32(vld1q_f32(input + i));
    largest = vmaxq_u32(largest, vshlq_n_u32(bits, 1));
  }
  if (vmaxvq_u32(largest) >= (ExponentLimit << 24))
    return false;
#endif
  for (; i < count; ++i)
#if defined(OPUSCPP_SIMD_NEON)
    if ((std::bit_cast<std::uint32_t>(input[i]) & 0x7f800000U) >= (ExponentLimit << 23))
#else
    if ((std::bit_cast<std::uint32_t>(input[i]) & 0x7f800000U) == 0x7f800000U)
#endif
      return false;
  return true;
}

#if defined(OPUSCPP_SIMD_AVX2)
using pvq_key_t = __m256i;
inline auto pvq_key(std::uint32_t i) noexcept {
  return _mm256_set1_epi32(static_cast<std::int32_t>(i));
}
inline auto pvq_index(__m256i k) noexcept {
  return static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(k)));
}
[[nodiscard]] inline int pvq_floor8(const std::uint32_t* table, int top, pvq_key_t& key, int& sign) noexcept {
  const auto t = pvq_key(table[top + 1]);
  const auto next = _mm256_min_epu32(key, _mm256_sub_epi32(key, t));
  sign = ~static_cast<int>(pvq_index(_mm256_cmpeq_epi32(key, next)));
  int lo = std::max(0, top - 7);
  for (;;) {
    const auto e = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(table + lo));
    const auto valid = _mm256_cmpeq_epi32(_mm256_min_epu32(e, next), e);
    const auto mask = static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(valid)));
    if (mask) {
      auto d = _mm256_sub_epi32(next, e);
      d = _mm256_min_epu32(d, _mm256_permute2x128_si256(d, d, 1));
      d = _mm256_min_epu32(d, _mm256_shuffle_epi32(d, _MM_SHUFFLE(1, 0, 3, 2)));
      key = _mm256_min_epu32(d, _mm256_shuffle_epi32(d, _MM_SHUFFLE(2, 3, 0, 1)));
      return lo + std::popcount(mask) - 1;
    }
    lo = std::max(0, lo - 8);
  }
}

#else
// Largest j in [0, top] with table[j] <= value. Preconditions: table is non-decreasing over
// [0, max(top + 1, 7)], table[0] <= value and table[top + 1] > value. Scans 8-entry windows downward
// from top, so a decrement below 8 costs one compare and one well-predicted branch.
[[nodiscard]] inline int monotone_floor8(const std::uint32_t* table, int top, std::uint32_t value) noexcept {
  int lo = std::max(0, top - 7);
  const auto key = vdupq_n_u32(value);
  for (;;) {
    const auto low = vreinterpretq_s32_u32(vcleq_u32(vld1q_u32(table + lo), key));
    const auto high = vreinterpretq_s32_u32(vcleq_u32(vld1q_u32(table + lo + 4), key));
    const int below = -vaddvq_s32(vaddq_s32(low, high));
    if (below != 0)
      return lo + below - 1;
    lo = std::max(0, lo - 8);
  }
}
#endif

namespace nsq {
#if defined(OPUSCPP_SIMD_AVX2)
using Vector = __m128i;
inline auto load(const std::int32_t* x) {
  return _mm_loadu_si128(reinterpret_cast<const __m128i*>(x));
}
inline void store(std::int32_t* x, Vector y) {
  _mm_storeu_si128(reinterpret_cast<__m128i*>(x), y);
}
inline auto set(int x) {
  return _mm_set1_epi32(x);
}
inline auto add(Vector a, Vector b) {
  return _mm_add_epi32(a, b);
}
inline auto sub(Vector a, Vector b) {
  return _mm_sub_epi32(a, b);
}
inline auto mul(Vector a, Vector b) {
  return _mm_mullo_epi32(a, b);
}
inline auto minimum(Vector a, Vector b) {
  return _mm_min_epi32(a, b);
}
inline auto maximum(Vector a, Vector b) {
  return _mm_max_epi32(a, b);
}
inline auto abs(Vector a) {
  return _mm_abs_epi32(a);
}
inline auto eq(Vector a, Vector b) {
  return _mm_cmpeq_epi32(a, b);
}
inline auto gt(Vector a, Vector b) {
  return _mm_cmpgt_epi32(a, b);
}
inline auto vand(Vector a, Vector b) {
  return _mm_and_si128(a, b);
}
inline auto select(Vector mask, Vector yes, Vector no) {
  return _mm_blendv_epi8(no, yes, mask);
}
inline auto any(Vector a) {
  return !_mm_testz_si128(a, a);
}
template <int N> inline auto shr(Vector a) {
  return _mm_srai_epi32(a, N);
}
template <int N> inline auto shl(Vector a) {
  return _mm_slli_epi32(a, N);
}

inline void advance_feedback(const std::int32_t* diff, std::int32_t* state, int order, std::int16_t warping) noexcept {
  const auto low = set(static_cast<std::uint16_t>(warping));
  const auto high = shl<16>(low);
  const auto correction = set(warping < 0 ? 65535 : 0);
  const auto warp = [=](Vector delta) {
    return add(_mm_madd_epi16(delta, high), sub(_mm_mulhi_epu16(delta, low), vand(delta, correction)));
  };
  auto last = set(0);
  auto previous = load(diff);
  for (int i = 0; i < order; ++i) {
    const auto next = load(state + 4 * i);
    last = add(previous, warp(sub(next, last)));
    store(state + 4 * i, last);
    previous = next;
  }
}
#else
using Vector = int32x4_t;
inline auto load(const std::int32_t* x) {
  return vld1q_s32(x);
}
inline void store(std::int32_t* x, Vector y) {
  vst1q_s32(x, y);
}
inline auto set(int x) {
  return vdupq_n_s32(x);
}
inline auto add(Vector a, Vector b) {
  return vaddq_s32(a, b);
}
inline auto sub(Vector a, Vector b) {
  return vsubq_s32(a, b);
}
inline auto mul(Vector a, Vector b) {
  return vmulq_s32(a, b);
}
inline auto minimum(Vector a, Vector b) {
  return vminq_s32(a, b);
}
inline auto maximum(Vector a, Vector b) {
  return vmaxq_s32(a, b);
}
inline auto abs(Vector a) {
  return vabsq_s32(a);
}
inline auto eq(Vector a, Vector b) {
  return vreinterpretq_s32_u32(vceqq_s32(a, b));
}
inline auto gt(Vector a, Vector b) {
  return vreinterpretq_s32_u32(vcgtq_s32(a, b));
}
inline auto vand(Vector a, Vector b) {
  return vandq_s32(a, b);
}
inline auto select(Vector mask, Vector yes, Vector no) {
  return vbslq_s32(vreinterpretq_u32_s32(mask), yes, no);
}
inline auto any(Vector a) {
  return vmaxvq_u32(vreinterpretq_u32_s32(a)) != 0;
}
template <int N> inline auto shr(Vector a) {
  return vshrq_n_s32(a, N);
}
template <int N> inline auto shl(Vector a) {
  return vshlq_n_s32(a, N);
}
#endif

inline bool select_four(std::int32_t* selected_levels, std::int32_t* selected_costs,
                        std::int32_t* alternate_levels, std::int32_t* alternate_costs,
                        int lambda, int offset, bool exact_retry_ties) {
  const auto zero = set(0);
  const auto residual = load(alternate_levels);
  const auto shifted = sub(residual, set(offset));
  auto bin = shr<10>(shifted);
  if (lambda > 2048) {
    const auto deadzone = set(lambda / 2 - 512);
    const auto positive = maximum(sub(shifted, deadzone), zero);
    const auto negative = minimum(add(shifted, deadzone), set(-1));
    bin = shr<10>(select(gt(zero, shifted), negative, positive));
  }
  const auto sign = minimum(maximum(bin, set(-1)), set(1));
  const auto first = add(sub(shl<10>(bin), mul(sign, set(80))), set(offset));
  const auto narrow = eq(shr<1>(bin), bin);
  const auto second = add(add(first, set(1024)), vand(narrow, set(-80)));
  const auto cost = [&](Vector level) {
#if defined(OPUSCPP_SIMD_AVX2)
    const auto error = sub(residual, level);
    const auto lhs = _mm_blend_epi16(error, shl<16>(abs(level)), 0xaa);
    const auto rhs = _mm_blend_epi16(error, shl<16>(set(lambda)), 0xaa);
    return _mm_madd_epi16(lhs, rhs);
#else
    const auto error = vmovn_s32(sub(residual, level));
    return vmlal_n_s16(vmull_s16(error, error), vmovn_s32(abs(level)), static_cast<std::int16_t>(lambda));
#endif
  };
  const auto cost1 = cost(first);
  const auto cost2 = cost(second);
  if (exact_retry_ties && any(eq(cost1, cost2)))
    return false;
  const auto candidate1 = shr<10>(cost1);
  const auto candidate2 = shr<10>(cost2);
  const auto choose_first = gt(candidate2, candidate1);
  const auto prior = load(alternate_costs);
  store(selected_levels, select(choose_first, first, second));
  store(alternate_levels, select(choose_first, second, first));
  store(selected_costs, add(prior, select(choose_first, candidate1, candidate2)));
  store(alternate_costs, add(prior, select(choose_first, candidate2, candidate1)));
  return true;
}
}

inline int silk_dot_groups(double& result, const float* a, const float* b, int length) noexcept {
  int i = 0;
  for (; i < length - 3; i += 4) {
#if defined(OPUSCPP_SIMD_AVX2)
    const auto products = _mm256_mul_pd(_mm256_cvtps_pd(_mm_loadu_ps(a + i)),
                                        _mm256_cvtps_pd(_mm_loadu_ps(b + i)));
    const auto low = _mm256_castpd256_pd128(products);
    const auto high = _mm256_extractf128_pd(products, 1);
    const auto first = _mm_cvtsd_f64(_mm_add_sd(low, _mm_unpackhi_pd(low, low)));
    const auto third = _mm_cvtsd_f64(high);
    const auto fourth = _mm_cvtsd_f64(_mm_unpackhi_pd(high, high));
#else
    const auto left = vld1q_f32(a + i);
    const auto right = vld1q_f32(b + i);
    const auto low = vmulq_f64(vcvt_f64_f32(vget_low_f32(left)), vcvt_f64_f32(vget_low_f32(right)));
    const auto high = vmulq_f64(vcvt_high_f64_f32(left), vcvt_high_f64_f32(right));
    const auto first = vgetq_lane_f64(low, 0) + vgetq_lane_f64(low, 1);
    const auto third = vgetq_lane_f64(high, 0);
    const auto fourth = vgetq_lane_f64(high, 1);
#endif
    result += (first + third) + fourth;
  }
  return i;
}

template <bool Masked = false>
inline void pitch_xcorr(const float* x, const float* y, float* out, int length, [[maybe_unused]] int lags = 8) noexcept {
#if defined(OPUSCPP_SIMD_AVX2)
  __m256i mask;
  if constexpr (Masked)
    mask = _mm256_cmpgt_epi32(_mm256_set1_epi32(lags), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
  auto sum = _mm256_setzero_ps();
  for (int i = 0; i < length; ++i) {
    __m256 product;
    if constexpr (Masked)
      product = _mm256_mul_ps(_mm256_broadcast_ss(x + i), _mm256_maskload_ps(y + i, mask));
    else
      product = _mm256_mul_ps(_mm256_set1_ps(x[i]), _mm256_loadu_ps(y + i));
    sum = _mm256_add_ps(sum, product);
  }
  if constexpr (Masked)
    _mm256_maskstore_ps(out, mask, sum);
  else
    _mm256_storeu_ps(out, sum);
#else
  const int second_offset = Masked ? lags - 4 : 4;
  auto first = vdupq_n_f32(0.f), second = first;
  for (int i = 0; i < length; ++i) {
    const auto sample = vdupq_n_f32(x[i]);
    first = vaddq_f32(first, vmulq_f32(sample, vld1q_f32(y + i)));
    second = vaddq_f32(second, vmulq_f32(sample, vld1q_f32(y + i + second_offset)));
  }
  if constexpr (Masked) {
    vst1q_f32(out + second_offset, second);
    vst1q_f32(out, first);
  } else {
    vst1q_f32(out, first);
    vst1q_f32(out + 4, second);
  }
#endif
}

inline void ltp_prediction_5tap8(const std::int32_t* history, const std::int16_t* coefficients, std::int32_t* prediction) noexcept {
#if defined(OPUSCPP_SIMD_AVX2)
  auto sum = _mm256_set1_epi32(2);
  const auto mask = _mm256_set1_epi32(65535);
  for (int tap = 0; tap < 5; ++tap) {
    const auto state = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(history - tap));
    const auto tap_q14 = _mm256_set1_epi32(coefficients[tap]);
    const auto upper = _mm256_mullo_epi32(_mm256_srai_epi32(state, 16), tap_q14);
    const auto lower = _mm256_srai_epi32(_mm256_mullo_epi32(_mm256_and_si256(state, mask), tap_q14), 16);
    sum = _mm256_add_epi32(sum, _mm256_add_epi32(upper, lower));
  }
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(prediction), sum);
#elif defined(OPUSCPP_SIMD_NEON)
  auto lo = vdupq_n_s32(2);
  auto hi = lo;
  for (int tap = 0; tap < 5; ++tap) {
    const auto coefficient = vdupq_n_s32(static_cast<std::int32_t>(coefficients[tap]) * 32768);
    lo = vaddq_s32(lo, vqdmulhq_s32(vld1q_s32(history - tap), coefficient));
    hi = vaddq_s32(hi, vqdmulhq_s32(vld1q_s32(history + 4 - tap), coefficient));
  }
  vst1q_s32(prediction, lo);
  vst1q_s32(prediction + 4, hi);
#endif
}

template <std::int16_t bias> [[nodiscard]] inline auto nlsf_step4(std::int16_t* memory, std::int32_t* cost, int* order, std::int16_t target, std::int16_t weight, const std::uint8_t* rates, int predictor, int step, std::int16_t inverse, std::int16_t mu) noexcept -> std::array<std::int8_t, 4> {
#if defined(OPUSCPP_SIMD_AVX2)
  const auto prior = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cost));
  const auto y = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(memory));
  const auto products = _mm_mullo_epi32(_mm_cvtepi16_epi32(y), _mm_set1_epi32(predictor));
  const auto prediction = _mm_srai_epi32(products, 8);
  const auto pred = _mm_packs_epi32(prediction, prediction);
  const auto input = _mm_set1_epi16(target);
  const auto floor = _mm_mulhi_epi16(_mm_sub_epi16(input, pred), _mm_set1_epi16(inverse));
  const auto lower = _mm_max_epi16(_mm_set1_epi16(-10), _mm_min_epi16(floor, _mm_set1_epi16(9)));
  const auto index = _mm_add_epi16(lower, _mm_setr_epi16(0, 0, 0, 0, 1, 1, 1, 1));
  const auto adjusted = _mm_sub_epi16(_mm_slli_epi16(index, 10), _mm_sign_epi16(_mm_set1_epi16(bias), index));
  const auto output = _mm_add_epi16(pred, _mm_mulhi_epi16(adjusted, _mm_set1_epi16(static_cast<std::int16_t>(step))));
  const auto mag = _mm_abs_epi16(index);
  const auto table = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(rates));
  const auto keys = _mm_or_si128(_mm_add_epi16(index, _mm_set1_epi16(4)), _mm_set1_epi16(-256));
  const auto short_rates = _mm_shuffle_epi8(table, keys);
  const auto other = _mm_add_epi16(_mm_set1_epi16(108), _mm_mullo_epi16(mag, _mm_set1_epi16(43)));
  const auto rate = _mm_blendv_epi8(short_rates, other, _mm_cmpgt_epi16(mag, _mm_set1_epi16(3)));
  const auto d = _mm256_cvtepu16_epi32(_mm_sub_epi16(input, output));
  const auto distortion = _mm256_mullo_epi32(_mm256_madd_epi16(d, d), _mm256_set1_epi32(weight));
  const auto price = _mm256_madd_epi16(_mm256_cvtepu16_epi32(rate), _mm256_set1_epi16(mu));
  const auto sum = _mm256_add_epi32(_mm256_broadcastsi128_si256(prior), _mm256_add_epi32(distortion, price));
  const auto left = _mm256_castsi256_si128(sum), right = _mm256_extracti128_si256(sum, 1);
  const auto exchange = _mm_cmpgt_epi32(left, right);
  const auto sorting = _mm_or_si128(_mm_setr_epi32(0, 1, 2, 3), _mm_and_si128(exchange, _mm_set1_epi32(4)));
  const auto paired = _mm_shuffle_epi32(output, _MM_SHUFFLE(1, 0, 3, 2));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(order), sorting);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(memory), _mm_blendv_epi8(output, paired, _mm_packs_epi32(exchange, exchange)));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(cost), _mm_min_epi32(left, right));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(cost + 4), _mm_max_epi32(left, right));
  return std::bit_cast<std::array<std::int8_t, 4>>(_mm_cvtsi128_si32(_mm_packs_epi16(lower, lower)));
#else
  const auto prior = vld1q_s32(cost);
  const auto pred = vshrn_n_s32(vmull_n_s16(vld1_s16(memory), static_cast<std::int16_t>(predictor)), 8);
  const auto floor = vshrn_n_s32(vmull_n_s16(vsub_s16(vdup_n_s16(target), pred), inverse), 16);
  const auto lower = vmax_s16(vdup_n_s16(-10), vmin_s16(floor, vdup_n_s16(9)));
  const auto index = vcombine_s16(lower, vadd_s16(lower, vdup_n_s16(1)));
  const auto sign = vsubq_s16(vreinterpretq_s16_u16(vcltzq_s16(index)), vreinterpretq_s16_u16(vcgtzq_s16(index)));
  const auto adjusted = vmlsq_n_s16(vshlq_n_s16(index, 10), sign, bias);
  const auto level = [&](int16x4_t z) {
    return vadd_s16(pred, vshrn_n_s32(vmull_n_s16(z, static_cast<std::int16_t>(step)), 16));
  };
  const auto a = level(vget_low_s16(adjusted)), b = level(vget_high_s16(adjusted));
  const auto mag = vabsq_s16(index);
  const auto keys = vorrq_s16(vaddq_s16(index, vdupq_n_s16(4)), vdupq_n_s16(-256));
  const auto table = vcombine_u8(vld1_u8(rates), vdup_n_u8(0));
  const auto short_rates = vreinterpretq_s16_u8(vqtbl1q_u8(table, vreinterpretq_u8_s16(keys)));
  const auto rate = vbslq_s16(vcgtq_s16(mag, vdupq_n_s16(3)), vmlaq_n_s16(vdupq_n_s16(108), mag, 43), short_rates);
  const auto total = [&](int16x4_t out, int16x4_t r) {
    const auto d = vsub_s16(vdup_n_s16(target), out);
    return vmlaq_n_s32(vmlal_n_s16(prior, r, mu), vmull_s16(d, d), weight);
  };
  const auto left = total(a, vget_low_s16(rate)), right = total(b, vget_high_s16(rate));
  const auto exchange = vcgtq_s32(left, right);
  const auto take = vmovn_u32(exchange);
  const int32x4_t sorting = {0, 1, 2, 3};
  vst1q_s32(order, vorrq_s32(sorting, vandq_s32(vreinterpretq_s32_u32(exchange), vdupq_n_s32(4))));
  vst1q_s16(memory, vcombine_s16(vbsl_s16(take, b, a), vbsl_s16(take, a, b)));
  vst1q_s32(cost, vminq_s32(left, right));
  vst1q_s32(cost + 4, vmaxq_s32(left, right));
  return std::bit_cast<std::array<std::int8_t, 4>>(vget_lane_s32(vreinterpret_s32_s8(vmovn_s16(vcombine_s16(lower, lower))), 0));
#endif
}

template <std::uint32_t a, std::uint32_t increment> inline void excitation8(const std::int16_t* pulses, std::uint16_t* low, std::int8_t* high, std::int32_t* residual, std::int32_t* history, const std::int32_t* prediction, int offset, std::int32_t& seed) noexcept {
  constexpr auto powers = [](std::uint32_t x) {
    std::array<std::uint32_t, 8> v{};
    v[0] = x;
    for (int i = 1; i < 8; ++i)
      v[i] = v[i - 1] * x;
    return v;
  }(a);
#if defined(OPUSCPP_SIMD_AVX2)
  const auto p = _mm256_cvtepi16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(pulses)));
  auto state = _mm256_add_epi32(p, _mm256_set1_epi32(increment));
  state = _mm256_add_epi32(state, _mm256_mullo_epi32(_mm256_slli_si256(state, 4), _mm256_set1_epi32(a)));
  state = _mm256_add_epi32(state, _mm256_mullo_epi32(_mm256_slli_si256(state, 8), _mm256_set1_epi32(std::bit_cast<int>(powers[1]))));
  const auto scale = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(powers.data()));
  const auto carry = _mm256_permutevar8x32_epi32(state, _mm256_set1_epi32(3));
  const auto upper = _mm256_permute2x128_si256(scale, scale, 8);
  state = _mm256_add_epi32(state, _mm256_mullo_epi32(carry, upper));
  state = _mm256_add_epi32(state, _mm256_mullo_epi32(scale, _mm256_set1_epi32(seed)));
  seed = _mm256_extract_epi32(state, 7);
  const auto sign = _mm256_srai_epi32(_mm256_sub_epi32(state, p), 31);
  const auto bias = _mm256_sub_epi32(_mm256_set1_epi32(offset), _mm256_sign_epi32(_mm256_set1_epi32(20), p));
  const auto value = _mm256_add_epi32(_mm256_slli_epi32(p, 8), bias);
  const auto compact = _mm256_sub_epi32(_mm256_xor_si256(sign, value), sign);
  if (low) {
    const auto mask = _mm_setr_epi8(0, 1, 4, 5, 8, 9, 12, 13, 2, 6, 10, 14, -1, -1, -1, -1);
    const auto bytes = _mm256_shuffle_epi8(compact, _mm256_broadcastsi128_si256(mask));
    const auto first = _mm256_castsi256_si128(bytes), last = _mm256_extracti128_si256(bytes, 1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(low), _mm_unpacklo_epi64(first, last));
    _mm_storel_epi64(reinterpret_cast<__m128i*>(high), _mm_unpackhi_epi32(first, last));
  }
  auto out = _mm256_slli_epi32(compact, 6);
  if (history) {
    const auto pred = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(prediction));
    out = _mm256_add_epi32(out, _mm256_slli_epi32(pred, 1));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(history), _mm256_slli_epi32(out, 1));
  }
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(residual), out);
#else
  const auto scale = vld1q_u32(powers.data());
  const auto zero = vdupq_n_u32(0);
  const auto decode = [&](int i) {
    const auto pulse = vmovl_s16(vld1_s16(pulses + i));
    auto state = vaddq_u32(vreinterpretq_u32_s32(pulse), vdupq_n_u32(increment));
    state = vmlaq_n_u32(state, vextq_u32(zero, state, 3), a);
    state = vmlaq_n_u32(state, vextq_u32(zero, state, 2), powers[1]);
    state = vmlaq_n_u32(state, scale, static_cast<std::uint32_t>(seed));
    seed = vgetq_lane_s32(vreinterpretq_s32_u32(state), 3);
    const auto flip = vcltzq_s32(vsubq_s32(vreinterpretq_s32_u32(state), pulse));
    const auto sign = vreinterpretq_s32_u32(vsubq_u32(vcltzq_s32(pulse), vcgtzq_s32(pulse)));
    const auto value = vaddq_s32(vshlq_n_s32(pulse, 8), vmlsq_n_s32(vdupq_n_s32(offset), sign, 20));
    const auto code = vbslq_s32(flip, vnegq_s32(value), value);
    auto out = vshlq_n_s32(code, 6);
    if (history) {
      out = vaddq_s32(out, vshlq_n_s32(vld1q_s32(prediction + i), 1));
      vst1q_s32(history + i, vshlq_n_s32(out, 1));
    }
    vst1q_s32(residual + i, out);
    return code;
  };
  const auto first = decode(0);
  const auto last = decode(4);
  if (low) {
    vst1q_u16(low, vreinterpretq_u16_s16(vcombine_s16(vmovn_s32(first), vmovn_s32(last))));
    vst1_s8(high, vmovn_s16(vcombine_s16(vshrn_n_s32(first, 16), vshrn_n_s32(last, 16))));
  }
#endif
}

[[nodiscard]] inline int normalise_spreading(float* data, int n, float scale, bool& valid) noexcept {
#if defined(OPUSCPP_SIMD_AVX2)
  const auto gain = _mm256_set1_ps(scale), width = _mm256_set1_ps(static_cast<float>(n));
  const auto zero = _mm256_setzero_si256();
  auto bad = zero, lo = zero, mid = zero, hi = zero;
  for (int j = 0; j < n; j += 8) {
    const auto y = _mm256_mul_ps(_mm256_loadu_ps(data + j), gain);
    _mm256_storeu_ps(data + j, y);
    const auto mag = _mm256_and_si256(_mm256_castps_si256(y), _mm256_set1_epi32(0x7fffffff));
    const auto safe = _mm256_and_si256(_mm256_cmpgt_epi32(mag, _mm256_set1_epi32(0x1fffffff)), _mm256_cmpgt_epi32(_mm256_set1_epi32(0x40000001), mag));
    bad = _mm256_or_si256(bad, _mm256_andnot_si256(safe, mag));
    const auto clean = _mm256_and_ps(y, _mm256_castsi256_ps(safe));
    const auto power = _mm256_mul_ps(_mm256_mul_ps(clean, clean), width);
    lo = _mm256_sub_epi32(lo, _mm256_castps_si256(_mm256_cmp_ps(power, _mm256_set1_ps(.25f), _CMP_LT_OQ)));
    mid = _mm256_sub_epi32(mid, _mm256_castps_si256(_mm256_cmp_ps(power, _mm256_set1_ps(.0625f), _CMP_LT_OQ)));
    hi = _mm256_sub_epi32(hi, _mm256_castps_si256(_mm256_cmp_ps(power, _mm256_set1_ps(.015625f), _CMP_LT_OQ)));
  }
  const auto counts = _mm256_or_si256(lo, _mm256_or_si256(_mm256_slli_epi32(mid, 8), _mm256_slli_epi32(hi, 16)));
  const unsigned total = opuscpp_simd::sum_words(_mm_add_epi32(_mm256_castsi256_si128(counts), _mm256_extracti128_si256(counts, 1)));
  valid = _mm256_testz_si256(bad, bad);
#else
  const auto width = vdupq_n_f32(static_cast<float>(n));
  const auto zero = vdupq_n_u32(0);
  auto bad = zero, lo = zero, mid = zero, hi = zero;
  for (int j = 0; j < n; j += 4) {
    const auto y = vmulq_n_f32(vld1q_f32(data + j), scale);
    vst1q_f32(data + j, y);
    const auto mag = vandq_u32(vreinterpretq_u32_f32(y), vdupq_n_u32(0x7fffffffU));
    const auto safe = vcleq_u32(vsubq_u32(mag, vdupq_n_u32(0x20000000)), vdupq_n_u32(0x20000000));
    bad = vorrq_u32(bad, vbicq_u32(mag, safe));
    const auto clean = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y), safe));
    const auto power = vmulq_f32(vmulq_f32(clean, clean), width);
    lo = vsubq_u32(lo, vcltq_f32(power, vdupq_n_f32(.25f)));
    mid = vsubq_u32(mid, vcltq_f32(power, vdupq_n_f32(.0625f)));
    hi = vsubq_u32(hi, vcltq_f32(power, vdupq_n_f32(.015625f)));
  }
  const unsigned total = vaddvq_u32(vorrq_u32(lo, vorrq_u32(vshlq_n_u32(mid, 8), vshlq_n_u32(hi, 16))));
  valid = vmaxvq_u32(bad) == 0;
#endif
  const unsigned half = static_cast<unsigned>(n / 2);
  return ((total & 255) >= half) + (((total >> 8) & 255) >= half) + ((total >> 16) >= half);
}

}
#endif
#endif
