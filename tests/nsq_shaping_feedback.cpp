#include "../src/opus_codec.cpp"
#include <cstdio>

static opus_int32 reference_feedback(opus_int32 diff, opus_int32* data, const opus_int16* coefficients, int order, int warping_q16) {
  const auto smlawb = [](opus_int32 a, opus_int32 b, opus_int32 c) {
    return wrap_add(a, silk_mul_wb(b, c));
  };
  opus_int32 tmp2 = smlawb(diff, data[0], warping_q16);
  opus_int32 tmp1 = smlawb(data[0], wrap_subtract(data[1], tmp2), warping_q16);
  data[0] = tmp2;
  opus_int32 out = order >> 1;
  out = smlawb(out, tmp2, coefficients[0]);
  for (int j = 2; j < order; j += 2) {
    tmp2 = smlawb(data[j - 1], wrap_subtract(data[j], tmp1), warping_q16);
    data[j - 1] = tmp1;
    out = smlawb(out, tmp1, coefficients[j - 1]);
    tmp1 = smlawb(data[j], wrap_subtract(data[j + 1], tmp2), warping_q16);
    data[j] = tmp2;
    out = smlawb(out, tmp2, coefficients[j]);
  }
  data[order - 1] = tmp1;
  out = smlawb(out, tmp1, coefficients[order - 1]);
  return wrap_shift_left(out, 1);
}

static bool onset_shaping_matches(float next, float residual, float gain, float chirp) {
  silk_encoder_state state{};
  state.subfr_length = 80;
  state.shapingLPCOrder = 16;
  silk_encoder_control_FLP control{};
  control.ResNrg[0] = 80.f * residual;
  control.Gains[0] = gain;
  std::ranges::fill(control.AR, 1.f);
  std::array<float, 160> samples;
  std::fill_n(samples.begin(), 80, 4.f);
  std::fill_n(samples.begin() + 80, 80, next);
  silk_limit_onset_shaping(state, control, samples.data());
  float expected = chirp;
  for (int i = 0; i < state.shapingLPCOrder; ++i) {
    if (control.AR[i] != expected)
      return false;
    expected *= chirp;
  }
  return std::all_of(control.AR + state.shapingLPCOrder, std::end(control.AR), [](float a) {
    return a == 1.f;
  });
}

static bool onset_retry_matches() {
  silk_encoder_state state{};
  state.nb_subfr = 4;
  state.subfr_length = 80;
  state.indices.signalType = 2;
  state.prevSignalType = 1;
  silk_encoder_control_FLP control{};
  std::array<opus_int16, 80> samples{};
  std::fill_n(samples.begin(), 40, 1000);
  const int pulses[] = {26, 42, 19, 25};
  const auto check = [&](float gain, opus_int16 peak, int excess, int first, int rest) {
    std::fill_n(samples.begin() + 40, 40, peak);
    control.Gains[0] = 500;
    control.Gains[1] = gain;
    const auto retry = silk_onset_retry(state, control, samples.data(), pulses, excess, 384);
    return retry[0] == first && retry[1] == rest && retry[2] == rest && retry[3] == rest;
  };
  if (!check(2000, 5000, 10, 160, 351) || !check(1500, 5000, 10, 192, 384) ||
      !check(1000, 5000, 10, 384, 384) || !check(2000, 4000, 10, 384, 384) ||
      !check(2000, 5000, 12, 384, 384))
    return false;
  state.prevSignalType = 2;
  if (!check(2000, 5000, 10, 384, 384))
    return false;
  state.prevSignalType = 1;
  state.nb_subfr = 2;
  if (!check(2000, 5000, 10, 384, 384))
    return false;
  state.indices.signalType = 1;
  const int rising_pulses[] = {30, 32, 44, 36};
  control.Gains[0] = 100;
  control.Gains[1] = 120;
  control.Gains[2] = 260;
  control.Gains[3] = 400;
  const auto rising = [&](int excess) {
    return silk_onset_retry(state, control, samples.data(), rising_pulses, excess, 384);
  };
  constexpr silk_retry_gains uniform{384, 384, 384, 384};
  if (rising(22) != uniform)
    return false;
  state.nb_subfr = 4;
  if (rising(22) != silk_retry_gains{384, 300, 384, 256} || rising(23) != uniform)
    return false;
  const int supported[] = {30, 32, 44, 44};
  if (silk_onset_retry(state, control, samples.data(), supported, 22, 384) != uniform)
    return false;
  control.Gains[3] = 399;
  if (rising(22) != uniform)
    return false;
  control.Gains[3] = 400;
  control.Gains[2] = 120;
  return rising(22) == uniform;
}

static bool transient_shaping_matches() {
  silk_encoder_state state{};
  state.input_quality_bands_Q15 = {16384, 16384, 16384, 16384};
  if (silk_tonal_floor(state, 256) != 0 || silk_tonal_floor(state, 300) != 2.625f)
    return false;
  state.input_quality_bands_Q15[0] = 8192;
  if (silk_tonal_floor(state, 300) != 0)
    return false;
  state.nb_subfr = 2;
  state.subfr_length = 80;
  state.indices.signalType = 2;
  state.prevSignalType = 2;
  std::array<float, 160> samples{};
  for (int i = 0; i < 160; ++i)
    samples[i] = 1000.f + (i % 2 ? 1.f : -1.f) * (i < 80 ? 2.f : 32.f);
  const auto detail = silk_measure_detail(samples.data(), 80);
  if (detail.slope != 78 * 16 || detail.curvature != 78 * 64)
    return false;
  silk_encoder_control_FLP control{};
  control.Gains[0] = 400;
  control.Gains[1] = 600;
  control.ResNrg[0] = 80 * 64 * 64;
  control.ResNrg[1] = 9 * control.ResNrg[0];
  if (silk_limit_pre_attack_gain(state, control, samples.data()))
    return false;
  control.ResNrg[1] *= 2;
  if (!silk_limit_pre_attack_gain(state, control, samples.data()) || control.Gains[0] != 128 || control.Gains[1] != 600)
    return false;
  control.Gains[0] = 400;
  state.prevSignalType = 1;
  if (silk_limit_pre_attack_gain(state, control, samples.data()))
    return false;
  state.prevSignalType = 2;
  std::copy_n(samples.begin(), 80, samples.begin() + 80);
  return !silk_limit_pre_attack_gain(state, control, samples.data()) && control.Gains[0] == 400;
}

int main() {
  if (!transient_shaping_matches()) {
    std::fprintf(stderr, "transient shaping mismatch\n");
    return 1;
  }
  if (!onset_retry_matches()) {
    std::fprintf(stderr, "onset retry mismatch\n");
    return 1;
  }
  if (!onset_shaping_matches(16, 12, 8, 1) || !onset_shaping_matches(20, 4, 8, 1) ||
      !onset_shaping_matches(20, 12, 8, .5f) || !onset_shaping_matches(20, 16, 4, std::sqrt(.75f)) ||
      !onset_shaping_matches(20, 32, 16, 0)) {
    std::fprintf(stderr, "onset shaping mismatch\n");
    return 1;
  }
  std::uint32_t random_state = 123456789u;
  const auto random = [&]() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return std::bit_cast<opus_int32>(random_state);
  };
  int checks = 0;
  int failures = 0;
  for (int order = 2; order <= 24; order += 2) {
    for (bool warped : {false, true}) {
      const int warping_q16 = warped ? 24326 : 0;
      std::array<opus_int16, 24> coefficients;
      for (auto& coefficient : coefficients)
        coefficient = static_cast<opus_int16>(random());
      for (int trial = 0; trial < 200; ++trial) {
        opus_int32 actual[26], expected[26];
        for (int tap = 0; tap < 26; ++tap)
          actual[tap] = expected[tap] = trial % 7 == 0 && tap == 0 ? INT32_MAX : random();
        const opus_int32 diff = trial % 5 == 0 ? INT32_MIN : random();
        const auto result = silk_nsq_noise_shape_feedback<1>(&diff, actual, coefficients.data(), order, warping_q16);
        const auto reference = reference_feedback(diff, expected, coefficients.data(), order, warping_q16);
        bool matches = result == reference;
        for (int tap = 0; tap < 26; ++tap)
          matches = matches && actual[tap] == expected[tap];
        ++checks;
        if (!matches && ++failures <= 5)
          std::fprintf(stderr, "feedback mismatch: order=%d warped=%d trial=%d\n", order, warped, trial);
      }
    }
  }
  for (int order = 2; order <= 24; order += 2) {
    for (int warp : {-32768, -1, 0, 1, 7864, 11796, 15728, 24326, 32767}) {
      std::array<opus_int16, 24> zero{};
      std::array<opus_int32, 4 * 26> actual;
      for (auto& sample : actual)
        sample = random();
      auto expected = actual;
      for (int trial = 0; trial < 200; ++trial) {
        opus_int32 diff[4]{random(), random(), random(), random()};
        if (trial == 0) {
          diff[0] = INT32_MIN;
          diff[1] = INT32_MAX;
          diff[2] = 65535;
          diff[3] = -65536;
        }
        silk_nsq_noise_shape_feedback<4>(diff, actual.data() + 4, nullptr, order, warp);
        for (int lane = 0; lane < 4; ++lane) {
          opus_int32 history[24];
          for (int i = 0; i < order; ++i)
            history[i] = expected[4 + 4 * i + lane];
          reference_feedback(diff[lane], history, zero.data(), order, warp);
          for (int i = 0; i < order; ++i)
            expected[4 + 4 * i + lane] = history[i];
        }
        ++checks;
        if (actual != expected && ++failures <= 5)
          std::fprintf(stderr, "four-state feedback mismatch: order=%d warp=%d trial=%d\n", order, warp, trial);
      }
    }
  }
  std::printf("nsq_shaping_feedback checks=%d failures=%d\n", checks, failures);
  return failures ? 1 : 0;
}
