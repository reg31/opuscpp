#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <memory>
#include <vector>
#include "../src/opus_codec.cpp"

struct settings {
  int rate = 48000, channels = 2, frame_ms = 20, complexity = 9, application = OPUS_APPLICATION_AUDIO;
  int dtx = 0, fec = 0, loss = 0, constrained = 1, vbr = 1;
};

bool check(settings config, int pattern, bool should_activate) {
  int status = OPUS_OK;
  auto enc = std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)>{opus_encoder_create(config.rate, config.channels, config.application, &status), opus_encoder_destroy};
  auto dec = std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)>{opus_decoder_create(config.rate, config.channels, &status), opus_decoder_destroy};
  if (!enc || !dec || status != OPUS_OK)
    return false;
  if (opus_encoder_ctl(enc.get(), OPUS_SET_BITRATE(64000)) || opus_encoder_ctl(enc.get(), OPUS_SET_COMPLEXITY(config.complexity)) ||
      opus_encoder_ctl(enc.get(), OPUS_SET_DTX(config.dtx)) || opus_encoder_ctl(enc.get(), OPUS_SET_INBAND_FEC(config.fec)) ||
      opus_encoder_ctl(enc.get(), OPUS_SET_PACKET_LOSS_PERC(config.loss)) || opus_encoder_ctl(enc.get(), OPUS_SET_VBR_CONSTRAINT(config.constrained)) ||
      opus_encoder_ctl(enc.get(), OPUS_SET_VBR(config.vbr)))
    return false;
  const int framesize = config.rate * config.frame_ms / 1000;
  std::vector<opus_int16> input(framesize * config.channels), output(input.size());
  std::array<unsigned char, 1500> packet{};
  std::vector<unsigned char> first_packet;
  bool activated = false;
  unsigned random = 1;
  const auto tone = [](double t) {
    return .18 * std::sin(6.283185307179586 * 233.08 * t) + .10 * std::sin(6.283185307179586 * 698.46 * t);
  };
  for (int frame = 0; frame <= 150; ++frame) {
    if (frame == 150 && opus_encoder_ctl(enc.get(), OPUS_RESET_STATE) != OPUS_OK)
      return false;
    for (int i = 0; i < framesize; ++i) {
      const double t = ((frame == 150 ? 0 : frame) * framesize + i) / static_cast<double>(config.rate);
      double left = tone(t);
      double right = .18 * std::sin(6.283185307179586 * 311.13 * t) + .10 * std::sin(6.283185307179586 * 1046.5 * t);
      if (pattern == 1)
        right = left;
      if (pattern == 2)
        right = -left;
      if (pattern == 3)
        right = tone(t - 73. / config.rate);
      if (pattern == 4 && frame < 5) {
        random = random * 1664525u + 1013904223u;
        left = static_cast<int>(random >> 16) / 65535. - .5;
        random = random * 1664525u + 1013904223u;
        right = static_cast<int>(random >> 16) / 65535. - .5;
      }
      if (pattern == 5)
        left = right = 0;
      input[i * config.channels] = static_cast<opus_int16>(std::lrint(32767 * left));
      if (config.channels == 2)
        input[i * 2 + 1] = static_cast<opus_int16>(std::lrint(32767 * right));
    }
    const int bytes = opus_encode(enc.get(), input.data(), framesize, packet.data(), packet.size());
    if (bytes <= 0 || opus_decode(dec.get(), packet.data(), bytes, output.data(), framesize, 0) != framesize)
      return false;
    if (frame == 75) {
      const auto width = enc->width_mem;
      const auto remainder = enc->vbr_target_remainder;
      const auto bitrate = enc->bitrate_bps;
      const auto policy = encoder_celt_state(enc.get())->stereo_policy_celt;
      std::vector<float> invalid(input.size());
      std::transform(input.begin(), input.end(), invalid.begin(), [](opus_int16 value) {
        return value / 32768.f;
      });
      for (const float value : std::array{std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), 1e20f}) {
        invalid.front() = value;
        if (opus_encode_float(enc.get(), invalid.data(), framesize, packet.data(), 3) != OPUS_BAD_ARG || enc->rangeFinal != 0 ||
            enc->vbr_target_remainder != remainder || enc->bitrate_bps != bitrate || encoder_celt_state(enc.get())->stereo_policy_celt != policy ||
            enc->width_mem.XX != width.XX || enc->width_mem.XY != width.XY || enc->width_mem.YY != width.YY ||
            enc->width_mem.smoothed_width != width.smoothed_width || enc->width_mem.max_follower != width.max_follower) {
          std::cerr << "rejected float input changed encoder state\n";
          return false;
        }
      }
    }
    if (frame == 0)
      first_packet.assign(packet.begin(), packet.begin() + bytes);
    if (frame == 150) {
      if (encoder_celt_state(enc.get())->stereo_policy_celt || enc->stereo_recovery_frames != 0)
        return false;
      if (pattern != 4 && (bytes != static_cast<int>(first_packet.size()) || !std::equal(first_packet.begin(), first_packet.end(), packet.begin())))
        return false;
    } else {
      activated |= encoder_celt_state(enc.get())->stereo_policy_celt;
    }
  }
  if (activated != should_activate) {
    std::cerr << "activation mismatch rate=" << config.rate << " channels=" << config.channels << " frame_ms=" << config.frame_ms << " complexity=" << config.complexity << " application=" << config.application << " pattern=" << pattern << '\n';
    return false;
  }
  return true;
}

bool check_stereo_refinement(int direction) {
  silk_encoder_state_FLP mid{}, side{};
  mid.sCmn.fs_kHz = 16;
  mid.sCmn.subfr_length = 80;
  mid.sCmn.ltp_mem_length = mid.sCmn.frame_length = 320;
  for (int i = 0; i < 400; ++i) {
    const int v = i % 2 ? 4096 : -4096;
    mid.x_buf.samples[i] = v;
    side.x_buf.samples[i] = direction * v;
    if (i < 320)
      mid.sCmn.sNSQ.xq[i] = v;
  }
  silk_stereo_pred_indices indices{};
  indices[0][2] = direction > 0 ? 1 : 3;
  indices[1][2] = direction > 0 ? 4 : 0;
  indices[1][0] = direction > 0 ? 0 : 2;
  std::array<unsigned char, 64> a{}, b{};
  ec_enc trial{}, direct{};
  ec_enc_init(&trial, a.data(), a.size());
  ec_enc_init(&direct, b.data(), b.size());
  silk_stereo_code code{};
  opus_uint8 mid_only = 0;
  silk_stereo_process_side_info<true>(&trial, indices, true, mid_only, &code);
  auto target = indices;
  target[1][0] = 2 - indices[1][0];
  silk_stereo_process_side_info<true>(&direct, target, true, mid_only);
  if (silk_refine_stereo_high(trial, code, indices, {}, mid, side))
    return false;
  for (int i = 0; i < 48; ++i) {
    ec_enc_icdf(&trial, i % 3, silk_uniform3_iCDF.data(), 8);
    ec_enc_icdf(&direct, i % 3, silk_uniform3_iCDF.data(), 8);
  }
  if (!silk_refine_stereo_high(trial, code, indices, {}, mid, side))
    return false;
  ec_enc_done(&trial);
  ec_enc_done(&direct);
  return !trial.error && !direct.error && trial.rng == direct.rng && a == b;
}

int main() {
  if (!check_stereo_refinement(-1) || !check_stereo_refinement(1)) {
    std::cerr << "stereo refinement differs from direct encoding\n";
    return 1;
  }
  {
    const auto dominant = [](float right) {
      const float signal[] = {.5f, right, -.5f, -right};
      StereoWidthState width{};
      opus_val16 estimate{};
      return measure_frame_activity<true>(signal, 2, 2, 16, &width, &estimate).side_dominant;
    };
    if (!dominant(-.5f) || dominant(.5f) || dominant(0.f))
      return 1;
  }
  {
    stereo_enc_state stereo{};
    stereo.mid_side_amp_Q0 = {100, 201, 40, 20};
    stereo.smth_width_Q14 = 1 << 14;
    if (narrowing_side_dominates(stereo))
      return 1;
    --stereo.smth_width_Q14;
    if (!narrowing_side_dominates(stereo))
      return 1;
    stereo.mid_side_amp_Q0[1] = 200;
    if (narrowing_side_dominates(stereo))
      return 1;
    stereo.mid_side_amp_Q0 = {100, 201, 40, 40};
    if (narrowing_side_dominates(stereo))
      return 1;
  }
  if (!check({}, 0, true))
    return 1;
  for (int pattern = 1; pattern <= 5; ++pattern)
    if (!check({}, pattern, false))
      return 1;
  for (const auto config : std::array{settings{.complexity = 0}, settings{.complexity = 4}, settings{.complexity = 5}, settings{.complexity = 8}, settings{.rate = 24000}, settings{.frame_ms = 10},
                                      settings{.frame_ms = 40}, settings{.dtx = 1}, settings{.fec = 1, .loss = 10}, settings{.loss = 10}, settings{.constrained = 0},
                                      settings{.vbr = 0}, settings{.channels = 1}, settings{.application = OPUS_APPLICATION_VOIP}, settings{.application = OPUS_APPLICATION_RESTRICTED_LOWDELAY}}) {
    if (!check(config, 0, false))
      return 1;
  }

  {
    stereo_enc_state st{};
    st.smth_width_Q14 = 1 << 14;
    st.width_prev_Q14 = 0;
    std::vector<opus_int16> x1(200), x2(200);
    silk_stereo_pred_indices ix{};
    opus_uint8 mid_only = 0;
    opus_int32 rates[2] = {0, 0};
    for (int frame = 0; frame < 4; ++frame) {
      for (int n = 0; n < 160; ++n) {
        const int i = 160 * frame + n;
        const double t = static_cast<double>(i) / 16000.0;
        const double env = 1.0 + 0.8 * std::sin(2.0 * 3.141592653589793 * 2.7 * t);
        x1[n + 2] = static_cast<opus_int16>(env * 11000.0 * std::sin(2.0 * 3.141592653589793 * 440.0 * t));
        x2[n + 2] = static_cast<opus_int16>(env * 8000.0 * std::sin(2.0 * 3.141592653589793 * 660.0 * t + 0.7));
      }
      mid_only = 0;
      rates[0] = rates[1] = 0;
      silk_stereo_LR_to_MS(&st, x1.data() + 2, x2.data() + 2, ix, &mid_only, rates, 40000, 100, true, 0, 0, 16, 160);
    }
    if (mid_only != 0 || rates[1] <= 0) {
      std::cout << "stereo_width_regression=FAIL mid_only=" << static_cast<int>(mid_only) << " side_rate=" << rates[1] << std::endl;
      return 1;
    }
  }
  std::cout << "stereo_policy_guard=PASS (activation, copies, unstable startup, protected settings, rejected float input, reset, roundtrip)\n";
}
