#include "../src/opus_codec.cpp"

static opus_uint32 state = 1;

static float draw() {
  state = celt_lcg_rand(state);
  return static_cast<float>(static_cast<std::int32_t>(state) >> 8) * 0x1p-23f;
}

static bool activity_matches(int frame_size, int channels) {
  std::array<opus_res, 2 * 5760> pcm;
  float held = 0;
  for (float& v : pcm)
    v = held = .9f * held + .1f * draw();
  float energy = 0, peak = 0, xx = 0, xy = 0, yy = 0, left_change = 0, right_change = 0;
  float level = 0, change = 0;
  int crossings = 0;
  float left_before = 0, right_before = 0, mono_before = 0;
  for (int i = 0; i < frame_size; ++i) {
    const float left = pcm[channels * i], right = pcm[channels * i + channels - 1], mono = channels == 1 ? left : .5f * (left + right);
    const float both = channels == 1 ? left * left : left * left + right * right;
    energy += both;
    peak = std::max({peak, std::abs(left), std::abs(right)});
    level += mono * mono;
    xx += left * left;
    xy += left * right;
    yy += right * right;
    if (i) {
      const float left_delta = left - left_before, right_delta = right - right_before, delta = mono - mono_before;
      crossings += (mono >= 0) != (mono_before >= 0);
      change += delta * delta;
      left_change += left_delta * left_delta;
      right_change += right_delta * right_delta;
    }
    left_before = left;
    right_before = right;
    mono_before = mono;
  }
  StereoWidthState width{};
  float stereo_width = 0;
  const auto found = channels == 1 ? measure_frame_activity(pcm.data(), frame_size, 1, 16)
                                   : measure_frame_activity<true>(pcm.data(), frame_size, 2, 16, &width, &stereo_width, 48000);
  const float left_shape = left_change / (xx + 1e-20f), right_shape = right_change / (yy + 1e-20f);
  const bool match = 8.f * std::abs(left_shape - right_shape) <= left_shape + right_shape && left_shape + right_shape < .03f;
  return found.energy == energy / (frame_size * channels) && found.mono_diff_ratio == change / (level + 1e-12f) &&
         found.mono_zero_cross_rate == static_cast<float>(crossings) / (frame_size - 1) && found.silent_input == (peak == 0) &&
         (channels == 1 || (found.stereo_coherence == std::clamp(xy * xy / (xx * yy), 0.f, 1.f) && found.stereo_shape_match == match && found.side_dominant == (xy < 0)));
}

static bool tone_matches(int length, int delay) {
  std::array<float, celt_max_frame_samples + celt_default_overlap> x;
  for (float& v : x)
    v = draw();
  const auto found = tone_correlations(x.data(), length, delay);
  for (int k = 0; k < 2; ++k) {
    const int lag = delay << k;
    std::array<float, 3> sums{};
    for (int i = 0; i < length - 2 * lag; ++i)
      for (int c = 0; c < 3; ++c)
        sums[c] += x[i] * x[i + c * lag];
    if (found[k] != sums)
      return false;
  }
  return true;
}

static bool downsample_matches(int channels, int frame) {
  constexpr int history = celt_max_pitch_period;
  std::array<std::array<float, history + celt_max_frame_samples>, 2> x;
  for (auto& channel : x)
    for (float& v : channel)
      v = draw();
  const int length = (history + frame) / 2;
  std::array<float, (history + celt_max_frame_samples) / 2> found, expected{};
  for (int c = 0; c < channels; ++c)
    for (int i = 0; i < length; ++i) {
      const float before = i ? .25f * x[c][2 * i - 1] : 0.f, after = .25f * x[c][2 * i + 1];
      const float value = before + after + .5f * x[c][2 * i];
      expected[i] += value;
    }
  const std::array<celt_sig*, 2> head{x[0].data(), x[1].data()}, tail{x[0].data() + history, x[1].data() + history};
  pitch_downsample(head.data(), channels, found.data(), length, tail.data(), history / 2);
  pitch_whiten(expected.data(), length);
  return std::equal(found.begin(), found.begin() + length, expected.begin());
}

int main() {
  for (const int frame : {120, 240, 480, 960, 1920, 2880, 5760})
    for (const int channels : {1, 2})
      if (!activity_matches(frame, channels))
        return 1;
  for (const int frame : {120, 240, 480, 960}) {
    for (const int delay : {1, 4, 16})
      if (!tone_matches(frame + celt_default_overlap, delay))
        return 2;
    for (const int channels : {1, 2})
      if (!downsample_matches(channels, frame))
        return 3;
  }
  return 0;
}
