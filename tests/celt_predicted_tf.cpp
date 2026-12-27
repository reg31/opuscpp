#include "../src/opus_codec.cpp"

static opus_uint32 state = 1;

static float noise() {
  state = celt_lcg_rand(state);
  return static_cast<float>(static_cast<opus_int32>(state) >> 16) / 32768.f;
}

static float greedy_fit(const celt_norm* x, int n, int pulses) {
  std::array<int, celt_max_band_samples> level{};
  float dot = 0, norm = 0;
  while (pulses-- > 0) {
    int at = 0;
    float best = -1;
    for (int i = 0; i < n; ++i) {
      const float next = dot + std::abs(x[i]), value = next * next / (norm + 2 * level[i] + 1);
      if (value > best) {
        best = value;
        at = i;
      }
    }
    dot += std::abs(x[at]);
    norm += 2.f * level[at]++ + 1;
  }
  return dot / std::sqrt(norm);
}

static bool fit_matches_search() {
  alignas(32) std::array<celt_norm, celt_max_band_samples> x{};
  for (int n = 8; n <= celt_max_band_samples; n += 8)
    for (const int pulses : {1, 2, 3, 5, 9, 16, 40, 128})
      for (int shape = 0; shape < 4; ++shape) {
        float energy = 0;
        for (int i = 0; i < n; ++i) {
          const float v = noise();
          x[i] = shape == 0 ? v : shape == 1 ? v * v * v
                              : shape == 2   ? std::copysign(1.f, v)
                                             : (i == n - 3) + 1e-3f * v;
          energy += x[i] * x[i];
        }
        const float fit = celt_pulse_fit(x.data(), n, pulses);
        if (!(fit > 0.92f * greedy_fit(x.data(), n, pulses) && fit < 1.0001f * std::sqrt(energy)))
          return false;
      }
  return true;
}

static bool flags_follow_the_signal(bool transient, bool opposed) {
  constexpr int bands = celt_default_nb_ebands;
  alignas(32) static std::array<celt_norm, 2 * celt_max_frame_samples> X;
  std::array<celt_ener, 2 * bands> bandE;
  bandE.fill(1.f);
  std::array<int, bands> pulses, flags;
  for (int band = 0; band < bands; ++band)
    pulses[band] = opposed ? logN400[band] + 59 : 80;
  for (const int wanted : {0, 1}) {
    for (int band = 0; band < bands; ++band) {
      const int n = (eband5ms[band + 1] - eband5ms[band]) << celt_max_lm;
      auto* x = X.data() + (eband5ms[band] << celt_max_lm);
      for (int i = 0; i < n; ++i)
        x[i] = .02f * noise();
      x[n / 2] = 1.f;
      if (!transient && wanted) {
        haar1(x, n / 2, 2);
        haar1(x, n, 1);
      }
      if (transient && !wanted)
        for (int k = 2; k >= 0; --k)
          haar1(x, n >> k, 1 << k);
      for (int i = 0; i < n; ++i)
        x[celt_max_frame_samples + i] = opposed ? -x[i] : x[i];
    }
    const int select = celt_predicted_tf(X.data(), bandE.data(), pulses.data(), bands, bands, false, transient, .5f, flags.data());
    for (int band = 0; band < bands; ++band) {
      const int tf = tf_select_table[celt_max_lm][4 * transient + 2 * select + flags[band]];
      if (transient ? (wanted ? tf > 0 : tf != 3) : tf != (wanted ? -2 : 0))
        return false;
    }
  }
  return true;
}

static bool stereo_follows_the_flags() {
  constexpr int bands = celt_default_nb_ebands;
  alignas(32) static std::array<celt_norm, 2 * celt_max_frame_samples> X;
  X.fill(0.f);
  for (int i = 0; i + 8 <= eband5ms[bands] << celt_max_lm; i += 8) {
    X[i] = 1.f;
    X[celt_max_frame_samples + i + 1] = 1.f;
  }
  std::array<int, bands> tf{};
  const auto choose = [&](int current) {
    return celt_stereo_for_tf(X.data(), celt_max_lm, celt_max_frame_samples, bands, 0, tf.data(), current);
  };
  if (choose(0) != 0 || choose(1) != 1 || stereo_analysis_tf(X.data(), celt_max_lm, celt_max_frame_samples, bands, 0, nullptr) != 1)
    return false;
  tf.fill(-2);
  return choose(1) == 0;
}

static bool packets_decode_in_step() {
  constexpr int frame = 960;
  for (const int rate : {16000, 24000, 32000}) {
    int error = 0;
    auto* encoder = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &error);
    auto* decoder = opus_decoder_create(48000, 2, &error);
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(rate));
    bool same = true;
    float ring = 0;
    for (int packet = 0; same && packet < 200; ++packet) {
      std::array<float, 2 * frame> input, output;
      for (int i = 0; i < frame; ++i) {
        const int at = packet * frame + i;
        ring = at % 3100 == 0 ? .7f : ring * .999f;
        const float tone = .2f * std::sin(.031f * at) + .1f * std::sin(.27f * at);
        const float burst = ring * noise();
        input[2 * i] = tone + (at / 3100 % 3 != 1 ? burst : 0.f);
        input[2 * i + 1] = .8f * tone + (at / 3100 % 3 != 0 ? burst : 0.f);
      }
      std::array<unsigned char, 1275> bytes;
      const int size = opus_encode_float(encoder, input.data(), frame, bytes.data(), bytes.size());
      opus_uint32 sent = 0, received = 1;
      opus_encoder_ctl(encoder, OPUS_GET_FINAL_RANGE(&sent));
      same = size > 0 && opus_decode_float(decoder, bytes.data(), size, output.data(), frame, 0) == frame;
      opus_decoder_ctl(decoder, OPUS_GET_FINAL_RANGE(&received));
      same = same && sent == received;
    }
    opus_encoder_destroy(encoder);
    opus_decoder_destroy(decoder);
    if (!same)
      return false;
  }
  return true;
}

int main() {
  return fit_matches_search() && flags_follow_the_signal(false, false) && flags_follow_the_signal(true, false) && flags_follow_the_signal(false, true) &&
                 flags_follow_the_signal(true, true) && stereo_follows_the_flags() && packets_decode_in_step()
             ? 0
             : 1;
}
