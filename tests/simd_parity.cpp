#include "../src/opus_codec.cpp"
#include <cstdio>

#if defined(OPUSCPP_HAS_SIMD)
namespace {

struct Sequence {
  opus_uint32 state;

  opus_uint32 next() noexcept {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
  }

  template <class T, std::size_t N> auto samples() {
    std::array<T, N> values;
    for (auto& value : values)
      value = static_cast<T>(next());
    return values;
  }
};

bool check_decoder_gain() {
  Sequence seq{22129607u};
  for (int trial = 0; trial < 4096; ++trial) {
    const bool wide = (trial & 1) != 0;
    const int n = 1 + ((trial >> 1) % 80);
    const auto gain = static_cast<opus_int32>(seq.next());
    const auto taps = seq.samples<opus_int16, 16>();
    auto history = seq.samples<opus_int32, 96>();
    auto reference = history;
    auto actual = seq.samples<opus_int16, 81>();
    auto expected = actual;
    for (int j = 0; j < n; ++j) {
      auto& x = reference[j + 16];
      const auto pred = silk_lpc_prediction_loop(&x, taps.data(), wide ? 16 : 10);
      x = saturating_add_int32(x, saturating_left_shift<4>(pred));
      expected[j] = scale_and_saturate_q14<8>(x, gain);
    }
    silk_decode_lpc_subframe_q14(history.data(), actual.data(), n, taps.data(), gain, wide);
    if (history != reference || actual != expected)
      return false;
  }
  return true;
}

bool check_finiteness() {
  std::array<float, 81> x{};
  Sequence seq{6726277u};
  for (int n = 0; n <= 72; ++n) {
    for (int j = 0; j <= n; ++j) {
      auto* p = x.data() + (j & 7);
      for (int i = 0; i < n; ++i)
        p[i] = std::bit_cast<float>(seq.next() & 0xfeffffffU);
      if (!opuscpp_simd::finite_samples(p, n))
        return false;
      for (const auto bits : {0x7f7fffffu, 0xff7fffffu, 0x7f800000u, 0xff800000u, 0x7f800001u, 0xffc02301u}) {
        p[j] = std::bit_cast<float>(bits);
        const bool finite = j == n || (bits & 0x7f800000u) != 0x7f800000u;
        if (opuscpp_simd::finite_samples(p, n) != finite)
          return false;
      }
    }
  }
  return true;
}

bool check_whitening() {
  Sequence seq{850914131u};
  std::array<float, 1000> input{};
  for (int trial = 0; trial < 4096; ++trial) {
    const int n = 5 + trial % 988;
    const int offset = trial % 8;
    float* x = input.data() + offset;
    std::array<float, 5> taps{}, ac{};
    for (auto& tap : taps)
      tap = static_cast<opus_int16>(seq.next()) / 32768.f;
    for (int i = 0; i < n; ++i)
      x[i] = static_cast<opus_int16>(seq.next()) / 32768.f;
    if (trial % 7 == 2)
      x[n - 1] = std::bit_cast<float>(0x7fc51234u);
    if (trial % 11 == 7)
      x[trial % n] = std::bit_cast<float>(0x7f800000u);
    if (trial % 9 == 1)
      taps[trial % 5] = std::bit_cast<float>(0xffc13647u);
    const bool checked = _celt_autocorr(x, ac.data(), nullptr, 0, 4, n);
    if (checked && (trial % 7 == 2 || trial % 11 == 7))
      return false;
    auto reference = input;
    celt_fir5_c(reference.data() + offset, taps.data(), n);
    celt_fir5(x, taps.data(), n, checked);
    if (std::memcmp(reference.data(), input.data(), input.size() * sizeof(float)) != 0)
      return false;
  }
  return true;
}

bool check_silk_integers() {
  Sequence seq{52201661u};
  for (int trial = 0; trial < 4096; ++trial) {
    const int count = trial % 321;
    const int shift = trial % 32;
    auto x = seq.samples<opus_int16, 323>();
    if (trial % 5 == 0)
      x.fill(std::numeric_limits<opus_int16>::min());
    const auto initial = seq.next();
    auto expected = initial;
    for (int i = 0; i < count; i += 2) {
      auto pair = static_cast<opus_uint32>(x[i + 1] * x[i + 1]);
      if (i + 1 < count)
        pair += static_cast<opus_uint32>(x[i + 2] * x[i + 2]);
      expected += pair >> shift;
    }
    const auto actual = silk_shifted_sum_sqr({x.data() + 1, static_cast<std::size_t>(count)}, shift, static_cast<opus_int32>(initial));
    if (static_cast<opus_uint32>(actual) != expected)
      return false;

    auto signal = seq.samples<opus_int32, 323>();
    auto scaled = signal;
    const auto gain = static_cast<opus_int32>(seq.next());
    for (int i = 1; i <= count; ++i)
      scaled[i] = static_cast<opus_int32>((static_cast<opus_int64>(signal[i]) * gain) >> 16);
    scale_q16_buffer(signal.data() + 1, count, gain);
    if (scaled != signal)
      return false;

    auto magnitudes = seq.samples<opus_uint8, 16>();
    for (auto& p : magnitudes)
      p >>= trial % 9;
    auto reference = magnitudes;
    silk_shell_tree tree, scalar;
    int total, shifts = 0;
    while (silk_combine_pulses<opus_uint8>(scalar.pairs, reference, silk_max_pulses_table[0]) ||
           silk_combine_pulses<opus_uint8>(scalar.quads, scalar.pairs, silk_max_pulses_table[1]) ||
           silk_combine_pulses<opus_uint8>(scalar.octets, scalar.quads, silk_max_pulses_table[2]) ||
           silk_combine_pulses(std::span<int>{&total, 1}, scalar.octets, silk_max_pulses_table[3])) {
      ++shifts;
      for (auto& p : reference)
        p >>= 1;
    }
    if (silk_make_shell_tree(magnitudes, tree) != (total | shifts << 5) || magnitudes != reference ||
        scalar.pairs != tree.pairs || scalar.quads != tree.quads || scalar.octets != tree.octets)
      return false;
  }
  return true;
}

bool check_nlsf() {
  Sequence seq{389572247u};
  unsigned visited = 0;
  for (int trial = 0; trial < 300000; ++trial) {
    auto memory = seq.samples<opus_int16, 10>();
    auto cost = seq.samples<opus_int32, 10>();
    const auto rates = seq.samples<opus_uint8, 8>();
    const auto target = static_cast<opus_int16>(seq.next());
    const int predictor = seq.next() & 255;
    const int step = trial & 1 ? silk_nlsf_quant_step_nb_mb_q16 : fixed_q<16>(0.15);
    const auto inverse = static_cast<opus_int16>(trial % 3 == 0 ? seq.next() : trial & 1 ? 356
                                                                                         : 427);
    const auto weight = static_cast<opus_int16>(trial % 32 ? seq.next() : 0);
    const auto mu = static_cast<opus_int16>(trial % 32 ? seq.next() : 0);
    auto expected_memory = memory;
    auto expected_cost = cost;
    std::array<opus_int8, 4> indices;
    std::array<int, 4> order, expected_order;
    for (int lane = 0; lane < 4; ++lane) {
      const int predicted = silk_mul_i16_shift<8>(predictor, memory[1 + lane]);
      const int lower = std::clamp(silk_mul_i16_shift<16>(inverse, target - predicted), -10, 9);
      indices[lane] = static_cast<opus_int8>(lower);
      const int left = lane + 1, right = left + 4;
      for (int i : {0, 1}) {
        const int index = lower + i;
        visited |= 1u << (10 + index);
        const int slot = left + 4 * i;
        expected_memory[slot] = static_cast<opus_int16>(predicted + silk_nlsf_levels(step)[index]);
        const auto error = static_cast<opus_int16>(target - expected_memory[slot]);
        const auto distortion = static_cast<opus_uint32>(error * error) * static_cast<opus_uint32>(weight);
        const auto rate = static_cast<opus_uint32>(mu * silk_nlsf_rate_q5(rates.data(), index));
        expected_cost[slot] = std::bit_cast<opus_int32>(static_cast<opus_uint32>(cost[left]) + distortion + rate);
      }
      expected_order[lane] = lane;
      if (expected_cost[left] > expected_cost[right]) {
        expected_order[lane] += 4;
        std::swap(expected_memory[left], expected_memory[right]);
        std::swap(expected_cost[left], expected_cost[right]);
      }
    }
    const auto chosen = opuscpp_simd::nlsf_step4<fixed_q<10>(0.1)>(memory.data() + 1, cost.data() + 1, order.data(), target, weight, rates.data(), predictor, step, inverse, mu);
    if (indices != chosen || memory != expected_memory || cost != expected_cost || order != expected_order) {
      std::fprintf(stderr, "NLSF mismatch at trial %d\n", trial);
      return false;
    }
  }
  return visited == (1u << 21) - 1;
}

bool check_excitation() {
  Sequence seq{0xab17c451u};
  for (int trial = 0; trial < 250000; ++trial) {
    auto pulses = seq.samples<opus_int16, 18>();
    if (!(trial % 13))
      pulses.fill(0);
    else if (!(trial % 9))
      for (auto& pulse : pulses)
        pulse = static_cast<opus_int16>(static_cast<int>(seq.next() % 11) - 5);
    const auto prediction = seq.samples<opus_int32, 18>();
    auto history = seq.samples<opus_int32, 18>(), residual = seq.samples<opus_int32, 18>();
    auto low = seq.samples<opus_uint16, 18>();
    auto high = seq.samples<opus_int8, 18>();
    auto expected_low = low;
    auto expected_high = high;
    auto expected_residual = residual, expected_history = history;
    auto seed = static_cast<opus_int32>(seq.next()), expected_seed = seed;
    const bool store = (trial & 1) != 0, voiced = (trial & 2) != 0;
    const int offset = silk_Quantization_Offsets_Q10[(trial >> 2) & 1][(trial >> 3) & 1] >> 2;
    const int first = 1 + (trial / 4) % 8;
    for (int i = first; i < first + 8; ++i) {
      const int p = pulses[i];
      expected_seed = silk_next_rand_seed(expected_seed);
      const int code = 256 * p + offset + (p < 0 ? 20 : p > 0 ? -20
                                                              : 0);
      const int value = expected_seed < 0 ? -code : code;
      expected_seed = wrap_add(expected_seed, p);
      if (store) {
        expected_low[i] = static_cast<opus_uint16>(value);
        expected_high[i] = static_cast<opus_int8>(value >> 16);
      }
      expected_residual[i] = wrap_shift_left(value, 6);
      if (voiced) {
        expected_residual[i] = wrap_add(expected_residual[i], wrap_shift_left(prediction[i], 1));
        expected_history[i] = wrap_shift_left(expected_residual[i], 1);
      }
    }
    opuscpp_simd::excitation8<silk_rand_multiplier, silk_rand_increment>(pulses.data() + first, store ? low.data() + first : nullptr, store ? high.data() + first : nullptr, residual.data() + first, voiced ? history.data() + first : nullptr, voiced ? prediction.data() + first : nullptr, offset, seed);
    if (seed != expected_seed || history != expected_history || residual != expected_residual || low != expected_low || high != expected_high) {
      std::fprintf(stderr, "Excitation mismatch at trial %d\n", trial);
      return false;
    }
  }
  return true;
}

OPUSCPP_COLD_NOINLINE int scalar_spreading(float* data, int n, float gain, bool& valid) {
  unsigned invalid = 0;
  const int score = celt_spreading_band_score(n, [&](int j) {
    data[j] *= gain;
    const auto bits = std::bit_cast<opus_uint32>(data[j]);
    const auto magnitude = bits & 0x7fffffffu;
    const bool safe = magnitude == 0 || (magnitude >= 0x20000000u && magnitude <= 0x40000000u);
    invalid |= !safe;
    return std::bit_cast<float>(bits & (0u - static_cast<unsigned>(safe)));
  });
  valid = invalid == 0;
  return score;
}

bool check_spreading() {
  Sequence seq{88172645u};
  constexpr unsigned edges[] = {0, 1, 0x7fffff, 0x800000, 0x1fffffff, 0x20000000, 0x20000001, 0x3fffffff, 0x40000000, 0x40000001, 0x7f7fffff, 0x7f800000, 0x7fa52e9d, 0x7fc459a1};
  for (int mode : {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO}) {
    if (std::fesetround(mode))
      return false;
    for (int n = 16; n <= celt_max_band_samples; n += 8) {
      for (int trial = 0; trial < 1200; trial++) {
        std::array<float, celt_max_band_samples + 6> expected{};
        const int pad = 1 + static_cast<int>(seq.next() % 4);
        const float gain = trial % 4 ? 1.f : std::ldexp(.5f + (seq.next() & 65535) * (1.f / 65536), static_cast<int>(seq.next() % 110) - 76);
        const float limit = trial % 3 == 0 ? .25f : trial % 3 == 1 ? .0625f
                                                                   : .015625f;
        const auto threshold = std::bit_cast<opus_uint32>(std::sqrt(limit / n));
        for (int j = 0; j < n; ++j) {
          auto bits = seq.next();
          if (trial % 5 < 3) {
            const int delta = trial % 5 ? static_cast<int>(seq.next() % 9) - 4 : j < n / 2 ? 0
                                                                                           : -1;
            bits = (bits & 0x80000000u) | (threshold + delta);
          } else if (trial % 5 == 3) {
            bits = (bits & 0x80000000u) | edges[seq.next() % std::size(edges)];
          }
          expected[j + pad] = std::bit_cast<float>(bits);
        }
        auto data = expected;
        bool good = true, valid = true;
        std::feclearexcept(FE_ALL_EXCEPT);
        const int score = scalar_spreading(expected.data() + pad, n, gain, good);
        const int flags = std::fetestexcept(FE_ALL_EXCEPT);
        std::feclearexcept(FE_ALL_EXCEPT);
        const int actual = opuscpp_simd::normalise_spreading(data.data() + pad, n, gain, valid);
        if (flags != std::fetestexcept(FE_ALL_EXCEPT) || good != valid || score != actual || std::memcmp(expected.data(), data.data(), data.size() * sizeof(float)) != 0) {
          std::fprintf(stderr, "Spreading mismatch at rounding mode %d, length %d, trial %d\n", mode, n, trial);
          return false;
        }
      }
    }
  }
  return true;
}
}
#endif

int main() {
#if defined(OPUSCPP_HAS_SIMD)
  if (!check_decoder_gain() || !check_finiteness() || !check_whitening() || !check_silk_integers() || !check_nlsf() || !check_excitation())
    return 1;
  std::fenv_t env;
  if (std::fegetenv(&env))
    return 1;
  const bool ok = check_spreading();
  if (std::fesetenv(&env) || !ok)
    return 1;
  std::puts("SIMD pitch whitening, integer arithmetic, pulse trees, predictor, excitation and spreading match the scalar results");
#else
  std::puts("Skipped because SIMD is disabled");
#endif
}
