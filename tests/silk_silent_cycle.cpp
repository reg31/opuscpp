#include "../src/opus_codec.cpp"

#include <cstdio>

#if defined(OPUSCPP_HAS_SIMD)
static bool test_history() {
  silk_nsq_history previous{};
  silk_nsq_state result{};
  silk_silent_cycle cycle{};
  for (int i = 0; i < silk_max_ltp_mem_length; ++i)
    previous.sLTP_shp_Q14[i] = i % 2 ? -32768 : 32767;
  previous.sLPC_Q14[15] = 127;
  previous.sAR2_Q14[4] = -23875;
  previous.sLF_AR_shp_Q14 = -51000;
  previous.sDiff_shp_Q14 = 84000;
  cycle.rotate(previous, result);
  if (!cycle.turn)
    return false;
  cycle.load(result);
  silk_nsq_history actual{};
  silk_nsq_transfer(actual, result);
  if (std::memcmp(&actual, &previous, sizeof(actual)) != 0 || !cycle.rotate(previous, result))
    return false;
  ++result.sAR2_Q14[3];
  if (cycle.rotate(previous, result))
    return false;
  previous.sLTP_shp_Q14[23] = -32769;
  cycle.rotate(previous, result);
  if (cycle.turn)
    return false;
  previous.sLTP_shp_Q14[23] = 0;
  previous.sLPC_Q14[15] = 32768;
  cycle.rotate(previous, result);
  return cycle.turn == 0;
}

static bool test_stream(int channels, int application, int rate) {
  auto trial = make_opus_encoder(48000, channels, application, nullptr);
  auto reference = make_opus_encoder(48000, channels, application, nullptr);
  if (!trial || !reference)
    return false;
  std::array<opus_int16, 5760> pcm{};
  std::array<unsigned char, 1500> bytes[2]{};
  int proved = 0, observed = 0;
  unsigned rng = 493765;
  for (int f = 0; f < 232; ++f) {
    const int length = f >= 148 && f < 154 ? 2880 : (f >= 154 && f < 163 ? 480 : 960);
    for (int i = 0; i < length; ++i) {
      rng = rng * 1664525u + 1013904223u;
      const int v = static_cast<int>(rng >> 18) - 8192;
      const bool quiet = f < 64 || (f >= 80 && f < 138) || (f >= 164 && f < 224);
      pcm[channels * i] = static_cast<opus_int16>(quiet && channels == 1 ? 0 : v);
      if (channels == 2)
        pcm[channels * i + 1] = static_cast<opus_int16>(quiet ? -v : (f < 72 ? 1 - v : v));
    }
    for (auto* enc : {trial.get(), reference.get()}) {
      if (f == 0 || f == 164) {
        if (opus_encoder_ctl(enc, OPUS_RESET_STATE) || opus_encoder_ctl(enc, OPUS_SET_BITRATE(rate)) ||
            opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(10)) || opus_encoder_ctl(enc, OPUS_SET_VBR(1)))
          return false;
      }
      if (f == 138 && (opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1)) || opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(12)) || opus_encoder_ctl(enc, OPUS_SET_BITRATE(24000))))
        return false;
      if (f == 161 && opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5)))
        return false;
    }
    auto* base = silk_encoder_channel_states(encoder_silk_state(reference.get()));
    for (int i = 0; i < channels; ++i) {
      base[i].cycle.turn = 0;
      base[i].warp.key.factor = 0.f;
      base[i].flat.survivors = 0;
    }
    opus_uint32 ranges[2]{};
    int sizes[2]{}, flags[2]{}, errors[2]{};
    for (int k = 0; k < 2; ++k) {
      auto* enc = k ? reference.get() : trial.get();
      std::feclearexcept(FE_ALL_EXCEPT);
      errno = E2BIG;
      sizes[k] = opus_encode(enc, pcm.data(), length, bytes[k].data(), static_cast<opus_int32>(bytes[k].size()));
      flags[k] = std::fetestexcept(FE_ALL_EXCEPT);
      errors[k] = errno;
      if (sizes[k] <= 0 || opus_encoder_ctl(enc, OPUS_GET_FINAL_RANGE(&ranges[k])))
        return false;
    }
    if (sizes[0] != sizes[1] || !std::equal(bytes[0].begin(), bytes[0].begin() + sizes[0], bytes[1].begin()) ||
        ranges[0] != ranges[1] || flags[0] != flags[1] || errors[0] != errors[1])
      return false;
    auto* actual = silk_encoder_channel_states(encoder_silk_state(trial.get()));
    for (int i = 0; i < channels; ++i) {
      if (std::memcmp(&actual[i].sCmn.sNSQ, &base[i].sCmn.sNSQ, sizeof(silk_nsq_history)))
        return false;
      const auto& cache = actual[i].cycle;
      if (cache.turn && cache.outcome[cache.turn & 1][actual[i].sCmn.frameCounter & 3])
        ++proved;
      if (actual[i].warp.key.factor > 0.f)
        ++observed;
    }
  }
  std::printf("channels=%d rate=%d learned=%d spectra=%d\n", channels, rate, proved, observed);
  return proved > 0 && observed > 0;
}
#endif

int main() {
#if defined(OPUSCPP_HAS_SIMD)
  if (!test_history())
    return 1;
  if (!test_stream(2, OPUS_APPLICATION_AUDIO, 16000))
    return 2;
  if (!test_stream(1, OPUS_APPLICATION_VOIP, 24000))
    return 3;
#endif
  return 0;
}
