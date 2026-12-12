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
    return retry.first == first && retry.rest == rest;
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
  return check(2000, 5000, 10, 384, 384);
}

int main() {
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
  std::printf("nsq_shaping_feedback checks=%d failures=%d\n", checks, failures);
  return failures ? 1 : 0;
}
