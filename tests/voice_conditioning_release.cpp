

#ifndef OPUSCPP_VOICE_CONDITIONING_SRC
#define OPUSCPP_VOICE_CONDITIONING_SRC "../src/opus_codec.cpp"
#endif
#include OPUSCPP_VOICE_CONDITIONING_SRC

#include <cmath>
#include <cstdio>
#include <vector>

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond, msg)                                   \
  do {                                                     \
    ++g_checks;                                            \
    if (!(cond)) {                                         \
      ++g_failures;                                        \
      std::printf("FAIL %s (line %d)\n", (msg), __LINE__); \
    }                                                      \
  } while (0)

namespace {
constexpr int test_fs = 48000;
constexpr int test_frame = 960;
constexpr float test_pi = 3.14159265358979323846f;

void make_tone(std::vector<float>& pcm, float freq_hz, float amplitude, float& phase) {
  pcm.resize(static_cast<std::size_t>(test_frame));
  const float step = 2.f * test_pi * freq_hz / static_cast<float>(test_fs);
  for (int i = 0; i < test_frame; ++i) {
    pcm[static_cast<std::size_t>(i)] = amplitude * std::sin(phase);
    phase += step;
    if (phase > 2.f * test_pi)
      phase -= 2.f * test_pi;
  }
}

void make_dc_with_ac(std::vector<float>& pcm, float dc, float freq_hz, float amplitude, float& phase) {
  make_tone(pcm, freq_hz, amplitude, phase);
  for (auto& sample : pcm)
    sample += dc;
}

void start_state(voice_conditioning_channel& state, float score, int provisional) {
  state = voice_conditioning_channel{};
  std::vector<float> warmup;
  float phase = 0.f;
  make_tone(warmup, 1000.f, 0.2f, phase);
  update_voice_conditioning(state, warmup.data(), test_frame, 1, test_fs, voice_conditioning_coefficients{test_fs});
  state.cond_started = 1;
  state.cond_score = score;
  state.cond_mix = score;
  state.cue_dirty = 0;
  state.cue_released = 1;
  state.cue_provisional = provisional;
  state.cue_provisional_run = 0;
  state.cue_run = 0;
  state.cue_consec = 0;
  state.cue_rumble_consec = 0;
  state.cue_unknown_run = 0;
  state.cue_floor_hold = 0;
  state.cue_strict_run = 0;
  state.cue_adapt_run = 0;
  state.cue_adapt_count = 0;
  state.cue_adapt_sum = 0;
  state.cue_lf_ref = 0.f;
}

double run_clean_frames(voice_conditioning_channel& state, int frames, std::vector<double>* trace = nullptr) {
  std::vector<float> pcm;
  float phase = 0.f;
  for (int f = 0; f < frames; ++f) {
    make_tone(pcm, 1000.f, 0.2f, phase);
    update_voice_conditioning(state, pcm.data(), test_frame, 1, test_fs, voice_conditioning_coefficients{test_fs});
    if (trace)
      trace->push_back(static_cast<double>(state.cond_score));
  }
  return static_cast<double>(state.cond_score);
}
}

int main() {
  {
    classical_leak_state history{};
    history.count = 8;
    history.prev_tonality = .5f;
    history.out_info.valid = 1;
    CHECK(!sustained_low_tones(history, false), "no tonal evidence at silence");
    history.meanE[0] = 1.f;
    history.count = 7;
    CHECK(!sustained_low_tones(history, false), "wait for sustained tones");
    history.count = 8;
    CHECK(sustained_low_tones(history, false), "low tones enter music mode");
    history.meanE[4] = .1f;
    CHECK(!sustained_low_tones(history, false) && sustained_low_tones(history, true), "wider tonal range requires prior low tones");
    history.meanE[7] = 1e-4f;
    CHECK(sustained_low_tones(history, true) && !sustained_low_tones(history, false), "weak transient can only hold a prior decision");
    history.meanE[18] = .01f;
    CHECK(!sustained_low_tones(history, true), "returning high frequencies release the hold");

    int error = OPUS_OK;
    auto* encoder = opus_encoder_create(test_fs, 1, OPUS_APPLICATION_VOIP, &error);
    CHECK(encoder && error == OPUS_OK, "create tone encoder");
    if (encoder) {
      CHECK(opus_encoder_ctl(encoder, OPUS_SET_BITRATE(20000)) == OPUS_OK, "set tone bitrate");
      std::array<unsigned char, 1275> packet{};
      std::vector<float> signal;
      float phase = 0.f;
      auto encode = [&](float hz) {
        make_tone(signal, hz, .25f, phase);
        return opus_encode_float(encoder, signal.data(), test_frame, packet.data(), packet.size());
      };
      for (int i = 0; i < 30; ++i)
        CHECK(encode(440.f) > 0, "encode sustained tone");
      CHECK(encoder->low_tone_music && (packet[0] >> 3) == 19, "encode low tones with narrowband CELT");
      make_tone(signal, 440.f, .25f, phase);
      signal[test_frame / 2] += .05f;
      CHECK(opus_encode_float(encoder, signal.data(), test_frame, packet.data(), packet.size()) > 0 && encoder->low_tone_music &&
                (packet[0] >> 3) > 19,
            "keep the upper bands of an attack over low tones");
      CHECK(encode(7000.f) > 0 && !encoder->low_tone_music, "release on a high-frequency onset");
      encoder->low_tone_music = true;
      CHECK(opus_encoder_ctl(encoder, OPUS_RESET_STATE) == OPUS_OK && !encoder->low_tone_music, "reset tone classifier");
      CHECK(opus_encoder_ctl(encoder, OPUS_SET_INBAND_FEC(1)) == OPUS_OK, "enable FEC");
      for (int i = 0; i < 30; ++i)
        CHECK(encode(440.f) > 0 && !encoder->low_tone_music, "preserve FEC decision");
      using whistle = voice_background::whistle_evidence;
      encoder->hum.background.whistle = whistle::diffuse;
      CHECK(opus_encoder_ctl(encoder, OPUSCPP_SET_VOICE_DENOISE(1)) == OPUS_OK &&
                encoder->hum.background.whistle == whistle::none,
            "clear provisional detection when denoising takes over");
      opus_encoder_destroy(encoder);
    }
  }
  for (const float previous_mean : {0.f, .01f}) {
    int error = OPUS_OK;
    auto* encoder = opus_encoder_create(test_fs, 1, OPUS_APPLICATION_VOIP, &error);
    CHECK(encoder && error == OPUS_OK, "create whistle encoder");
    if (!encoder)
      return 1;
    std::array<unsigned char, 1275> packet{};
    std::array<float, test_frame> signal{};
    for (int i = 0; i < test_frame; ++i) {
      const float t = 2.f * test_pi * i / test_fs;
      signal[i] = .04f * (std::sin(150.f * t) + std::sin(400.f * t)) + .1f * std::sin(4000.f * t);
    }
    auto& background = encoder->hum.background;
    background = {.peak = 1.f, .low = .03f, .high = .03f, .blocks = 2};
    background.diffuse.active = 5;
    background.diffuse.previous_mean = previous_mean;
    CHECK(opus_encode_float(encoder, signal.data(), test_frame, packet.data(), packet.size()) > 0, "encode a hiss over speech");
    CHECK((background.whistle != voice_background::whistle_evidence::none) == (previous_mean > 0.f),
          "a provisional whistle needs an earlier diffuse background");
    opus_encoder_destroy(encoder);
  }
  for (const int rate : {16000, 24000, 48000}) {
    const int n = rate / 50;
    const int lag = rate / 8000;
    std::vector<float> signal(n);
    for (int i = 0; i < n; ++i)
      signal[i] = .1f * std::sin(2.f * test_pi * 4000.f * i / rate);
    auto out = signal;
    CHECK(attenuate_voice_whistle(signal.data(), out, rate), "recognize a narrow upper-band whistle");
    CHECK(out[0] == signal[0] && out[n - 1] == signal[n - 1], "preserve the frame edges");
    CHECK(std::abs(out[n / 2 + 1]) < 1e-4f, "attenuate the coherent component");
    out = signal;
    CHECK(attenuate_voice_whistle(signal.data(), out, rate, true), "recognize a provisional whistle");
    CHECK(out.front() == signal.front() && out.back() == signal.back(), "preserve provisional frame edges");
    CHECK(std::abs(out[n / 2 + 1]) < .001f, "suppress the provisional whistle");
    auto short_frame = std::span(out).first(2 * lag);
    CHECK(!attenuate_voice_whistle(signal.data(), short_frame, rate), "require samples on both sides");
    for (int i = 0; i < n; ++i)
      signal[i] = .1f * std::sin(2.f * test_pi * 250.f * i / rate);
    out = signal;
    CHECK(!attenuate_voice_whistle(signal.data(), out, rate) && out == signal, "leave a voice fundamental alone");
    CHECK(!attenuate_voice_whistle(signal.data(), out, rate, true) && out == signal, "preserve speech during provisional detection");
    std::fill(signal.begin(), signal.end(), 0.f);
    CHECK(!attenuate_voice_whistle(signal.data(), out, rate), "ignore silence");
  }

  {
    voice_background background{};
    std::array<float, 40> means{};
    const auto block = [&](int harmonic, float gain, int other = 0) {
      std::copy_n(means.begin() + 20, 20, means.begin());
      for (int i = 0; i < 20; ++i)
        means[i + 20] = gain * (std::sin(test_pi * .1f * harmonic * i) + std::sin(test_pi * .1f * other * i));
      update_voice_background(background, means, 0.f);
    };
    block(3, .3f);
    for (int i = 0; i < 30; ++i)
      block(3, .08f);
    CHECK(background.correlation > .99f, "preserve coherent quiet tones");
    block(3, .3f);
    for (int i = 0; i < 24; ++i)
      block(3 + i % 4, .08f);
    CHECK(background.blocks < 25, "preserve short foreground dips");
    block(3, .08f);
    CHECK(background.blocks == 25 && background.correlation < .01f, "recognize a sustained diffuse background");
    block(3, .3f);
    CHECK(!background.blocks, "reset on foreground return");
    block(4, .08f);
    block(5, 0.f);
    CHECK(!background.blocks, "reset on silence");
    background = {};
    for (int i = 0; i < 50; ++i)
      block(3 + i % 4, .1f);
    CHECK(background.diffuse.bed == 0.f, "pitch changes do not turn tones into diffuse noise");
    background = {};
    for (int i = 0; i < 49; ++i)
      block(1 + i % 4, .1f, 6 + i % 4);
    CHECK(background.diffuse.bed == 0.f, "require two complete diffuse windows");
    block(2, .1f, 7);
    CHECK(background.diffuse.bed > .95f * background.peak, "track a sustained diffuse floor");
    block(4, .001f);
    CHECK(background.diffuse.bed == 0.f, "release when the background drops");
    for (int i = 0; i < 50; ++i)
      block(3, .1f);
    CHECK(background.diffuse.bed == 0.f, "coherent speech does not qualify as a diffuse floor");
  }

  for (const int rate : {8000, 12000, 16000, 24000, 48000}) {
    CHECK(voice_smoothing_weight(rate / 2, rate) == 1.f, "retain noise smoothing at low rates");
    CHECK(voice_smoothing_weight(rate, rate) < voice_smoothing_weight(rate * 3 / 4, rate), "ease smoothing with increasing resolution");
    CHECK(voice_smoothing_weight(rate * 2, rate) < .02f, "preserve detail with ample bits per sample");
    const int step = rate / 1000;
    std::array<float, test_frame> signal{}, out{};
    voice_hum_filter filter{};
    filter.background.peak = 1.f;
    filter.used = 20;
    for (int i = 0; i < 20 * step; ++i) {
      const float mean = (i / step) % 2 ? .01f : -.01f;
      signal[i] = mean + (i % step < step / 2 ? .02f : -.02f);
    }
    const int split = step / 2 - 1;
    suppress_voice_hum(filter, signal.data(), out.data(), split, rate);
    suppress_voice_hum(filter, signal.data() + split, out.data() + split, 20 * step - split, rate);
    CHECK(filter.background.diffuse.active == 1, "retain detail cancelled by millisecond averaging");
    CHECK(filter.detail_power == 0.f, "reset detail at the block boundary");
    for (int i = 0; i < 20 * step; ++i)
      signal[i] = (i / step) % 2 ? .01f : -.01f;
    suppress_voice_hum(filter, signal.data(), out.data(), 20 * step, rate);
    CHECK(filter.background.diffuse.active == 0, "release at the same mean power without detail");
  }

  {
    std::array<float, test_frame> signal{};
    unsigned seed = 1;
    for (float correlation : {0.f, .75f}) {
      float previous = 0.f;
      for (auto& sample : signal) {
        seed = seed * 1664525u + 1013904223u;
        previous = correlation * previous + (static_cast<int>(seed >> 16) - 32768) * 1e-6f;
        sample = previous;
      }
      const auto detected = [&](bool white) {
        return steady_noise(signal.data(), test_frame, measure_frame_activity(signal.data(), test_frame, 1, 16), white);
      };
      CHECK(detected(false) == (correlation > 0), "recognize steady colored noise");
      CHECK(detected(true) == (correlation == 0), "recognize steady white noise");
      if (correlation == 0) {
        int err;
        auto* encoder = opus_encoder_create(test_fs, 1, OPUS_APPLICATION_VOIP, &err);
        CHECK(encoder && err == OPUS_OK, "create voice encoder");
        if (!encoder)
          return 1;
        std::array<unsigned char, 1500> packet;
        const auto encode = [&] {
          return opus_encode_float(encoder, signal.data(), test_frame, packet.data(), packet.size());
        };
        CHECK(encode() > 0 && encoder->white_hold <= 0, "one white burst does not activate smoothing");
        CHECK(encode() > 0 && encoder->white_hold > 0, "persistent noise enables tracking");
        CHECK(opus_encoder_ctl(encoder, OPUS_RESET_STATE) == OPUS_OK && encoder->white_hold == 0, "reset clears noise tracking");
        opus_encoder_destroy(encoder);
      }
      std::fill_n(signal.begin(), test_frame / 4, 0.f);
      CHECK(!detected(true) && !detected(false), "a noise onset is not stationary");
    }
  }

  for (int rate : {8000, 12000, 16000, 24000, 48000}) {
    for (int quarters : {1, 2, 4, 8, 16, 24}) {
      const int n = rate * quarters / 400;
      std::vector<float> input(n), output(n);
      for (int freq : {50, 60, 120}) {
        for (float harmonic : {0.f, .35f}) {
          voice_hum_filter filter{};
          const bool hum = freq < 100 && harmonic > 0.f;
          double before = 0, after = 0;
          int changed = 0;
          for (int frame = 0; frame * n < rate; ++frame) {
            for (int i = 0; i < n; ++i) {
              const float phase = (2.f * test_pi * freq / rate) * (frame * n + i);
              input[i] = .1f * (std::sin(phase) + harmonic * std::sin(2.f * phase));
            }
            output = input;
            suppress_voice_hum(filter, input.data(), output.data(), n, rate);
            changed += input != output;
            if (frame * n >= rate / 2) {
              for (int i = 0; i < n; ++i) {
                before += input[i] * input[i];
                after += output[i] * output[i];
              }
            }
          }
          CHECK(hum ? after < .04 * before : changed == 0, "suppress harmonic hum and preserve single tones and voice fundamentals");
          std::fill(input.begin(), input.end(), 0.f);
          for (int i = 0; i < rate; i += n) {
            output = input;
            suppress_voice_hum(filter, input.data(), output.data(), n, rate);
          }
          CHECK(!filter.held, "release the notches after hum ends");
        }
      }
    }
  }

  {
    voice_conditioning_channel normal, provisional;
    start_state(normal, 0.8f, 0);
    start_state(provisional, 0.8f, 1);
    std::vector<double> tn, tp;
    run_clean_frames(normal, 60, &tn);
    run_clean_frames(provisional, 60, &tp);

    CHECK(normal.cue_dirty == 0 && provisional.cue_dirty == 0, "clean input must not latch dirty");
    for (std::size_t i = 0; i < tn.size(); ++i) {
      CHECK(std::fabs(tn[i] - tp[i]) <= 0.02, "provisional and normal decline must match");
    }
    CHECK(tn[19] >= 0.30 && tn[19] <= 0.70, "normal release envelope after 20 frames");
    CHECK(tp[19] >= 0.30 && tp[19] <= 0.70, "provisional release envelope after 20 frames");
    CHECK(tn[59] < 0.25 && tp[59] < 0.25, "both states converge toward zero");
    for (std::size_t i = 1; i < tn.size(); ++i) {
      CHECK(tn[i] <= tn[i - 1] + 1e-6 && tp[i] <= tp[i - 1] + 1e-6, "clean decline is monotone");
    }
    std::printf("A: normal_f20=%.3f provisional_f20=%.3f\n", tn[19], tp[19]);
  }

  {
    voice_conditioning_channel state;
    start_state(state, 0.8f, 1);
    run_clean_frames(state, 30);
    CHECK(state.cue_provisional == 0, "provisional expires under clean evidence");
    CHECK(state.cond_score < 0.6, "provisional expiry does not hold the score");
  }

  {
    voice_conditioning_channel state;
    start_state(state, 0.2f, 0);
    std::vector<float> rumble;
    float phase = 0.f;
    const int attack_frames = 20;
    double rumble6 = 0.0;
    for (int f = 0; f < attack_frames; ++f) {
      make_tone(rumble, 50.f, 0.3f, phase);
      update_voice_conditioning(state, rumble.data(), test_frame, 1, test_fs, voice_conditioning_coefficients{test_fs});
      if (f == 5) {
        rumble6 = state.cond_score;

        CHECK(state.cond_score > 0.5, "rumble attacks within six frames");
      }
    }
    CHECK(state.cond_score > 0.85, "rumble reaches strong protection");
    CHECK(state.cue_dirty == 1, "rumble latches the dirty state");
    std::printf("rumble f6=%.3f f20=%.3f\n", rumble6, static_cast<double>(state.cond_score));
  }

  {
    voice_conditioning_channel state;
    start_state(state, 0.2f, 0);
    std::vector<float> mixed;
    float phase = 0.f;
    make_dc_with_ac(mixed, 0.15f, 40.f, 0.1f, phase);
    update_voice_conditioning(state, mixed.data(), test_frame, 1, test_fs, voice_conditioning_coefficients{test_fs});
    CHECK(state.cond_score > 0.6, "DC evidence attacks within one frame");
    std::printf("C2: dc_f1=%.3f\n", static_cast<double>(state.cond_score));
  }

  {
    voice_conditioning_channel state;
    start_state(state, 0.2f, 0);
    std::vector<float> rumble;
    float phase = 0.f;
    for (int f = 0; f < 20; ++f) {
      make_tone(rumble, 50.f, 0.3f, phase);
      update_voice_conditioning(state, rumble.data(), test_frame, 1, test_fs, voice_conditioning_coefficients{test_fs});
    }
    CHECK(state.cue_dirty == 1, "recovery scenario requires a latched dirty state");
    run_clean_frames(state, 240);
    CHECK(state.cue_dirty == 0 && state.cue_released == 1, "clean input releases the dirty state");
    CHECK(state.cond_score < 0.2, "score recovers toward the raw endpoint");
    CHECK(state.cue_provisional == 0, "no provisional residue after recovery");
    std::printf("D: score_f240=%.3f\n", static_cast<double>(state.cond_score));
  }

  std::printf("voice_conditioning_release checks=%d failures=%d\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
