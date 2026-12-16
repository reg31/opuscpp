#include "opus_codec.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace reference {
#include "official_opus_abi.h"
extern "C" void opus_pcm_soft_clip(float*, int, int, float*);
}

namespace {
struct Totals {
  int packets{}, clipped{}, continued{}, resets{}, concealed{}, fec{}, multi{}, switched{};
  long long samples{}, mismatches{};
  int worst{};
};

int run(int rate, int channels, int stream_channels, int app, int ticks, Totals& totals, bool switch_rates = false) {
  const int count = rate * ticks / 400;
  const int n = channels * count;
  int error = 0;
  std::unique_ptr<reference::OpusEncoder, decltype(&reference::opus_encoder_destroy)> encoder(
      reference::opus_encoder_create(rate, stream_channels, app, &error), reference::opus_encoder_destroy);
  auto integer = make_opus_decoder(rate, channels, &error);
  auto floating = make_opus_decoder(rate, channels, &error);
  if (!encoder || !integer || !floating)
    return 1;
  const bool allow_fec = app == OPUS_APPLICATION_VOIP && ticks >= 4;
  if (reference::opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE((allow_fec ? 24000 : 64000) * stream_channels)) ||
      reference::opus_encoder_ctl(encoder.get(), OPUS_SET_INBAND_FEC(allow_fec)) ||
      reference::opus_encoder_ctl(encoder.get(), OPUS_SET_PACKET_LOSS_PERC(allow_fec ? 20 : 0)))
    return 2;
  std::array<unsigned char, 4096> buffer{};
  std::array<float, 2> memory{};
  std::vector<opus_int16> pcm(count * stream_channels);
  std::vector<opus_int16> output(n + 1);
  std::vector<float> raw(n), same(n);
  for (int f = 0; f < 20; ++f) {
    for (int i = 0; i < count; ++i) {
      for (int c = 0; c < stream_channels; ++c) {
        const double phase = (i + count * f) * (6.283185307179586 * (307 + c * 106) / rate);
        const double amplitude = f == 8 ? 0.0 : f % 5 == 0 ? 0.18
                                                           : 1.7;
        const double wave = amplitude * (std::sin(phase) + 0.26 * std::sin(3.1 * phase));
        pcm[i * stream_channels + c] = static_cast<opus_int16>(std::clamp(32768.0 * wave, -32768.0, 32767.0));
      }
    }
    if (switch_rates && f % 5 == 0) {
      const int bitrate = (f % 10 == 0 ? 13000 : 98000) * stream_channels;
      if (reference::opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(bitrate)))
        return 9;
    }
    const int bytes = reference::opus_encode(encoder.get(), pcm.data(), count, buffer.data(), static_cast<int>(buffer.size()));
    if (bytes <= 0 || opus_packet_get_nb_samples(buffer.data(), bytes, rate) != count)
      return 3;
    if (f == 12) {
      if (opus_decoder_ctl(integer.get(), OPUS_RESET_STATE) || opus_decoder_ctl(floating.get(), OPUS_RESET_STATE))
        return 4;
      memory = {};
      ++totals.resets;
    }
    const bool loss = f == 7;
    const int fec = f == 14;
    const auto* packet = loss ? nullptr : buffer.data();
    const int length = loss ? 0 : bytes;
    if (opus_decode_float(floating.get(), packet, length, raw.data(), count, fec) != count)
      return 5;
    if (f == 9) {
      if (opus_decode_float(integer.get(), packet, length, same.data(), count, 0) != count || same != raw)
        return 6;
      memory = {};
      ++totals.switched;
      continue;
    }
    auto* input = packet;
    if (switch_rates && !loss && !fec && f % 5 == 3 && static_cast<unsigned>(length) <= n * sizeof(opus_int16)) {
      std::memcpy(output.data(), packet, length);
      input = reinterpret_cast<const unsigned char*>(output.data());
    }
    output[n] = 123;
    if (opus_decode(integer.get(), input, length, output.data(), count, fec) != count || output[n] != 123)
      return 7;
    opus_uint32 ir = 0, fr = 0;
    if (opus_decoder_ctl(integer.get(), OPUS_GET_FINAL_RANGE(&ir)) || opus_decoder_ctl(floating.get(), OPUS_GET_FINAL_RANGE(&fr)) || ir != fr)
      return 8;
    if (!loss && !fec) {
      totals.clipped += std::any_of(raw.begin(), raw.end(), [](float x) {
        return std::abs(x) > 1;
      });
      totals.continued += memory[0] != 0 || memory[1] != 0;
      reference::opus_pcm_soft_clip(raw.data(), count, channels, memory.data());
      totals.multi += (buffer[0] & 3) != 0;
    }
    totals.concealed += loss;
    totals.fec += fec;
    ++totals.packets;
    totals.samples += n;
    for (int i = 0; i < n; ++i) {
      const auto expected = std::lrintf(std::clamp(raw[i] * 32768.f, -32768.f, 32767.f));
      const auto diff = std::abs(static_cast<int>(expected) - output[i]);
      if (diff > 0) {
        if (++totals.mismatches <= 6)
          std::fprintf(stderr, "rate=%d channels=%d input=%d app=%d ticks=%d packet=%d toc=%d sample=%d expected=%ld decoded=%d\n",
                       rate, channels, stream_channels, app, ticks, f, buffer[0], i, expected, output[i]);
        totals.worst = std::max(totals.worst, diff);
      }
    }
  }
  return 0;
}
}

int main() {
  Totals totals;
  for (int rate : {8000, 12000, 16000, 24000, 48000})
    for (int ch : {1, 2})
      for (int input : {1, 2})
        for (int app : {OPUS_APPLICATION_VOIP, OPUS_APPLICATION_AUDIO, OPUS_APPLICATION_RESTRICTED_LOWDELAY})
          for (int ticks : {1, 2, 4, 8, 16, 24, 32, 40, 48}) {
            if (int err = run(rate, ch, input, app, ticks, totals)) {
              std::fprintf(stderr, "error=%d rate=%d channels=%d input=%d application=%d ticks=%d\n", err, rate, ch, input, app, ticks);
              return err;
            }
          }
  for (int rate : {8000, 12000, 16000, 24000, 48000})
    for (int input : {1, 2})
      for (int ticks : {4, 8, 16, 24})
        if (int err = run(rate, 1, input, OPUS_APPLICATION_VOIP, ticks, totals, true)) {
          std::fprintf(stderr, "rate transition error=%d rate=%d input=%d ticks=%d\n", err, rate, input, ticks);
          return err;
        }
  std::printf("packets=%d samples=%lld clipped=%d carried=%d multiframe=%d plc=%d fec=%d reset=%d float=%d mismatches=%lld worst=%d\n",
              totals.packets, totals.samples, totals.clipped, totals.continued, totals.multi, totals.concealed, totals.fec, totals.resets, totals.switched,
              totals.mismatches, totals.worst);
  return totals.mismatches != 0 || !totals.clipped || !totals.continued || !totals.multi;
}
