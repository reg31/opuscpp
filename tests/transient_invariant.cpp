#include "../src/opus_codec.cpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

namespace {

constexpr int kRate = 48000;
constexpr int kFrame = 960;
constexpr int kLen = kFrame + celt_default_overlap;
constexpr int kCapacity = 80;
constexpr int kBands = celt_default_nb_ebands;
constexpr float kPreLog = -10.0f;
constexpr float kPreLog2 = -20.0f;

std::vector<opus_val32> make_noise(unsigned seed, float quiet_level, float loud_level) {
  std::vector<opus_val32> pcm(static_cast<std::size_t>(kLen));
  unsigned r = seed;
  for (int i = 0; i < kLen; ++i) {
    r = r * 1664525u + 1013904223u;
    const auto noise = static_cast<float>(static_cast<int>(r >> 16) - 32768) / 32768.0f;
    pcm[static_cast<std::size_t>(i)] = (i < kLen / 2 ? quiet_level : loud_level) * noise;
  }
  return pcm;
}

std::vector<opus_int16> to_i16(const std::vector<opus_val32>& src) {
  std::vector<opus_int16> out(static_cast<std::size_t>(kFrame));
  for (int i = 0; i < kFrame; ++i)
    out[static_cast<std::size_t>(i)] =
        static_cast<opus_int16>(std::lrint(std::clamp(src[static_cast<std::size_t>(i)], -0.95f, 0.95f) * 32767.0f));
  return out;
}

bool all_equal(const celt_glog* a, float value, int start, int end) {
  for (int i = start; i < end; ++i)
    if (a[i] != value)
      return false;
  return true;
}

void run_case(const char* name, bool policy, bool saturated, float prime_level, float quiet_level, float loud_level,
              int* failures) {
  int error = OPUS_OK;
  std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> enc{
      opus_encoder_create(kRate, 1, OPUS_APPLICATION_AUDIO, &error), opus_encoder_destroy};
  std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> dec{
      opus_decoder_create(kRate, 1, &error), opus_decoder_destroy};
  if (!enc || !dec || error != OPUS_OK) {
    std::printf("%s ERROR create\n", name);
    ++*failures;
    return;
  }
  opus_encoder_ctl(enc.get(), OPUS_SET_BITRATE(64000));
  opus_encoder_ctl(enc.get(), OPUS_SET_COMPLEXITY(10));
  opus_encoder_ctl(enc.get(), OPUS_SET_VBR(1));
  opus_encoder_ctl(enc.get(), OPUS_SET_VBR_CONSTRAINT(1));
  auto* celt = encoder_celt_state(enc.get());

  std::array<unsigned char, 4000> scratch{};
  std::array<opus_int16, kFrame> prime_out{};
  for (int p = 0; p < 2; ++p) {
    const auto prime = to_i16(make_noise(11u + static_cast<unsigned>(p) * 977u, prime_level, prime_level));
    const int bytes = opus_encode(enc.get(), prime.data(), kFrame, scratch.data(), static_cast<opus_int32>(scratch.size()));
    if (bytes <= 0 || opus_decode(dec.get(), scratch.data(), bytes, prime_out.data(), kFrame, 0) != kFrame) {
      std::printf("%s ERROR prime\n", name);
      ++*failures;
      return;
    }
  }

  celt->stereo_policy_celt = policy ? 1 : 0;
  const auto pcm = make_noise(97u, quiet_level, loud_level);
  float tf_estimate = 0;
  int tf_chan = 0;
  bool weak = false;
  std::array<float, kLen / 2> envelope;
  const int detected = celt_transient_analysis(pcm.data(), envelope.data(), kLen, 1, &tf_estimate, &tf_chan, false, &weak, -1.0f, 0.0f);

  auto* celt_dec = decoder_celt_state(dec.get());
  const auto views = make_celt_decoder_views(celt_dec, kFrame);
  const int start = celt->start, end = celt->end;
  if (start != celt_dec->start || end != celt_dec->end || start >= end || end > kBands) {
    std::printf("%s ERROR decoder context\n", name);
    ++*failures;
    return;
  }
  for (int i = start; i < end; ++i) {
    views.oldLogE[i] = kPreLog;
    views.oldLogE2[i] = kPreLog2;
  }

  std::array<unsigned char, 4096> buf{};
  ec_enc coder;
  ec_enc_init(&coder, buf.data(), static_cast<int>(buf.size()));
  if (saturated)
    while (ec_tell(&coder) + 3 <= kCapacity * 8)
      ec_enc_bits(&coder, 0, 32);
  const bool flag_space = ec_tell(&coder) + 3 <= kCapacity * 8;
  const int ret = celt_encode_with_ec(celt, pcm.data(), kFrame, buf.data(), kCapacity, &coder, false);

  const bool overflow = ec_tell(&coder) > static_cast<int>(coder.storage) * 8;
  const bool rejected = ret == OPUS_INTERNAL_ERROR && coder.error != 0 && overflow;
  bool wire_transient = false, range_match = false;
  int decoded = OPUS_INVALID_PACKET;
  if (!saturated && ret > 0 && coder.error == 0) {
    ec_dec reader;
    ec_dec_init(&reader, buf.data(), ret);
    std::array<opus_res, kFrame> output{};
    decoded = celt_decode_with_ec(celt_dec, buf.data(), ret, output.data(), kFrame, &reader);
    range_match = reader.error == 0 && reader.rng == coder.rng;
    wire_transient = all_equal(views.oldLogE2, kPreLog2, start, end) &&
                     !all_equal(views.oldLogE2, kPreLog, start, end) &&
                     std::all_of(output.begin(), output.end(), [](float value) {
                       return std::isfinite(value);
                     });
  }
  const bool ok = (detected != 0) == (loud_level != quiet_level) && flag_space != saturated &&
                  (saturated ? rejected : ret > 0 && decoded == kFrame && range_match && wire_transient);
  if (!ok)
    ++*failures;
  std::printf("%s policy=%d saturated=%d detected=%d flag_space=%d overflow=%d rejected=%d ret=%d",
              name, policy ? 1 : 0, saturated ? 1 : 0, detected, flag_space ? 1 : 0, overflow ? 1 : 0,
              rejected ? 1 : 0, ret);
  if (!saturated)
    std::printf(" range_match=%d wire_transient=%d decoded=%d", range_match ? 1 : 0, wire_transient ? 1 : 0, decoded);
  std::printf(" %s\n", ok ? "PASS" : "FAIL");
  std::fflush(stdout);
}

}

static bool check_peak_allocation() {
  CeltEncoderInternal encoder{};
  encoder.channels = encoder.stream_channels = 1;
  encoder.end = kBands;
  encoder.vbr = true;
  encoder.lsb_depth = 16;
  std::array<float, kBands> levels{}, previous{}, energy{};
  std::array<int, kBands> offsets{};
  energy.fill(1.f);
  energy[0] = 100.f;
  energy[3] = energy[6] = 32.f;
  levels[3] = 5.f;
  const auto step = [&] {
    auto current = levels;
    int budget = 0;
    dynalloc_analysis(&encoder, levels.data(), current.data(), previous.data(), offsets.data(), 0, 3, 160, &budget, energy.data());
    int spent = 0;
    for (int i = 0; i < kBands; ++i) {
      const int width = (eband5ms[i + 1] - eband5ms[i]) * 8;
      spent += offsets[i] * std::max(48, width);
    }
    return spent == budget;
  };
  if (!step() || encoder.peak_hold || offsets[0])
    return false;
  levels[6] = 5.f;
  if (!step() || !encoder.peak_hold || offsets[0] != 5 || !offsets[3] || !offsets[6])
    return false;
  levels[6] = 0.f;
  for (int i = 0; i < 7; ++i)
    if (!step() || !encoder.peak_hold)
      return false;
  return step() && !encoder.peak_hold && !offsets[0];
}

static bool check_shoulder_allocation() {
  CeltEncoderInternal encoder{};
  encoder.channels = encoder.stream_channels = 1;
  encoder.end = kBands;
  encoder.vbr = encoder.constrained_vbr = true;
  encoder.lsb_depth = 16;
  std::array<float, kBands> levels{}, previous{};
  std::array<int, kBands> offsets{};
  const auto boost = [&](int band, bool attack) {
    auto current = levels;
    int budget = 0;
    dynalloc_analysis(&encoder, levels.data(), current.data(), previous.data(), offsets.data(), attack, 3, 160, &budget);
    return offsets[band];
  };
  for (int i = 0; i < kBands; ++i)
    levels[i] = -.25f * i;
  levels[kBands - 1] = -14.f;
  if (boost(kBands - 2, false) || boost(kBands - 2, true) < 8)
    return false;
  levels[kBands - 2] = 0.f;
  const int peak = boost(kBands - 2, false);
  return peak > 0 && boost(kBands - 2, true) > peak;
}

static bool check_late_attack() {
  CeltEncoderInternal encoder{};
  encoder.peak_hold = 8;
  encoder.lastCodedBands = kBands - 1;
  for (const int blocks : {4, 8}) {
    std::array<celt_norm, kFrame> spectrum{};
    const auto select = [&] {
      return celt_pair_late_attack(encoder, spectrum.data(), kBands, blocks);
    };
    const int end = eband5ms[kBands] * blocks;
    spectrum[end - 3] = 1.f;
    if (select())
      return false;
    spectrum[end - 3] = 0.f;
    spectrum[end - 2] = .6f;
    spectrum[end - 1 - blocks] = .8f;
    if (!select())
      return false;
    encoder.lastCodedBands = kBands - 2;
    if (select())
      return false;
    encoder.lastCodedBands = kBands - 1;
    encoder.peak_hold = 0;
    if (select())
      return false;
    encoder.peak_hold = 8;
  }
  return !celt_pair_late_attack(encoder, nullptr, kBands, 2);
}

static bool check_upper_stereo() {
  using profile = celt_upper_stereo;
  std::array<float, 2 * kBands> levels{}, history{};
  const auto classify = [&] {
    return celt_upper_profile(levels.data(), history.data());
  };
  levels.fill(2.f);
  if (classify() != profile::ordinary)
    return false;
  history = levels;
  if (classify() != profile::steady)
    return false;
  for (int c : {0, kBands}) {
    const int first = c + kBands - 4;
    for (int i = first; i < first + 4; ++i) {
      levels[i] = 0.f;
      if (classify() != profile::ordinary)
        return false;
      levels[i] = 3.f;
      if (classify() != (i == first + 1 || i == first + 2 ? profile::peaked : profile::steady))
        return false;
      levels[i] = 2.f;
    }
  }
  history.fill(1.5f);
  return classify() == profile::ordinary;
}

static bool check_indirect_stereo_fold() {
  std::array<celt_norm, 2 * kFrame> shape{};
  std::array<celt_ener, 2 * kBands> energy{};
  std::array<int, kBands> bits{};
  celt_intensity_split split{shape.data(), energy.data(), 0, nullptr};
  const auto boundary = [&](bool transient = true) {
    return celt_fold_intensity(split, 0, kBands, 3, 16, bits.data(), 12, transient);
  };
  bits[10] = bits[11] = 400;
  bits[14] = 800;
  shape[96] = shape[112] = 1.f;
  shape[kFrame + 96] = shape[kFrame + 112] = -1.f;
  energy[11] = 1.5f;
  energy[12] = 1.f;
  energy[kBands + 18] = 2.f;
  if (boundary() != 10 || boundary(false) != 12)
    return false;
  bits[12] = 128;
  if (boundary() != 12)
    return false;
  bits[12] = 0;
  energy[kBands + 18] = 1.25f;
  if (boundary() != 12)
    return false;
  energy[kBands + 18] = 2.f;
  shape[kFrame + 96] = 1.f;
  return boundary() == 12;
}

static bool check_fold_onset() {
  constexpr int blocks = 8;
  std::array<float, 2 * kFrame> spectrum{};
  std::array<float, 2 * kBands> gains{};
  std::array<int, kBands> pulses{};
  for (int strong : {0, 1}) {
    gains.fill(0.f);
    gains[strong * kBands] = 2.f;
    gains[(1 - strong) * kBands] = 1.f;
    gains[kBands - 1] = 16.f;
    for (int coded : {7, 8, 9}) {
      spectrum.fill(0.f);
      for (int c : {0, 1}) {
        spectrum[c * kFrame] = .6f;
        spectrum[c * kFrame + 2] = .8f;
      }
      const int top = eband5ms[kBands - 1] * blocks;
      for (int j : {2, 4, 6})
        spectrum[top + j] = std::sqrt(1.f / 3.f);
      celt_fold_attack plan{};
      celt_shape_fold_sources(spectrum.data(), kFrame, gains.data(), coded, pulses.data(), plan);
      if (plan.quiet != 1u)
        return false;
      for (int c : {0, 1}) {
        const float a = spectrum[c * kFrame], b = spectrum[c * kFrame + 2];
        if (std::fabs(a * a + b * b - 1.f) > 1e-6f)
          return false;
        if (coded < 8 && c == strong) {
          if (std::fabs(a / b - .375f) > 1e-6f)
            return false;
        } else if (a != .6f || b != .8f)
          return false;
      }
    }
  }
  return true;
}

static bool check_folded_attack_levels() {
  constexpr int first = kBands - 4;
  for (int lm : {2, 3}) {
    const int blocks = 1 << lm;
    const int offset = eband5ms[first] * blocks;
    std::array<float, 2 * kFrame> spectrum{};
    std::array<float, 2 * kBands> levels{};
    levels[first] = 1.f;
    levels[kBands + first] = 3.f;
    const auto original = levels;
    for (int start : {-1, 0, blocks - 2, 1}) {
      spectrum.fill(0.f);
      if (start >= 0) {
        for (int base : {offset, offset + blocks * celt_short_mdct_size}) {
          spectrum[base + start] = .6f;
          spectrum[base + start + 1] = .8f;
        }
      }
      levels = original;
      celt_limit_folded_attack(spectrum.data(), levels.data(), first, kBands, lm, true);
      if (start != 1) {
        if (levels != original)
          return false;
      } else if (levels[first] != 1.f || !(levels[kBands + first] >= 2.f && levels[kBands + first] < 3.f))
        return false;
    }
    levels = original;
    celt_limit_folded_attack(spectrum.data(), levels.data(), first, kBands, lm, false);
    if (levels[first - 1] != 0.f || !(levels[first] < 1.f) || std::abs(levels[kBands + first] - levels[first] - 2.f) > 1e-6f)
      return false;
  }
  return true;
}

bool check_short_block_coverage() {
  constexpr std::array<float, 16> input{3, 5, -6, 6, 7, 5, 5, 1, 17, 3, 3, 5, 10, 8, 12, 4};
  for (const bool protect : {false, true}) {
    auto x = input;
    mono_fold_plan plan{protect ? 1U : 0U};
    std::array<int, 16> pulses;
    const auto rank = op_pvq_search_c(x.data(), 4, 16, 4, pulses.data(), true, &plan, 0);
    std::array<opus_int16, 16> decoded;
    if (celt_pvq_unrank(16, 4, rank, decoded.data()) != 4)
      return false;
    if (decoded[2] != (protect ? 0 : -1) || decoded[8] != 1 || decoded[12] != 1 || decoded[13] != protect || decoded[14] != 1)
      return false;
  }
  return true;
}

int main() {
  if (!check_indirect_stereo_fold()) {
    std::fprintf(stderr, "indirect stereo fold invariant failed\n");
    return 1;
  }
  if (!check_short_block_coverage()) {
    std::fprintf(stderr, "short block coverage invariant failed\n");
    return 1;
  }
  if (!check_folded_attack_levels()) {
    std::fprintf(stderr, "folded attack level invariant failed\n");
    return 1;
  }
  if (!check_fold_onset()) {
    std::fprintf(stderr, "fold onset invariant failed\n");
    return 1;
  }
  if (!check_upper_stereo()) {
    std::fprintf(stderr, "upper stereo profile failed\n");
    return 1;
  }
  if (!check_late_attack()) {
    std::fprintf(stderr, "late attack pairing invariant failed\n");
    return 1;
  }
  if (!check_peak_allocation()) {
    std::fprintf(stderr, "peak allocation invariant failed\n");
    return 1;
  }
  if (!check_shoulder_allocation()) {
    std::fprintf(stderr, "shoulder allocation invariant failed\n");
    return 1;
  }
  int failures = 0;
  run_case("focused", false, true, 0.0001f, 0.0001f, 1.0f, &failures);
  run_case("normal_attack", false, false, 0.0001f, 0.0001f, 1.0f, &failures);
  run_case("saturated_steady", false, true, 0.5f, 0.5f, 0.5f, &failures);
  run_case("policy_true", true, true, 0.0001f, 0.0001f, 1.0f, &failures);
  std::printf("celt_unsignaled_transient_invariant checks=4 failures=%d\n", failures);
  return failures != 0;
}
