#include "../src/opus_codec.cpp"
#include <cstdio>

int main() {
  std::uint32_t seed = 3331;
  int checks = 0;
  for (int topology = 0; topology < 5; ++topology) {
    silk_decoder_state state{};
    silk_resampler_init(&state.resampler_state, 16000, 48000, 0);
    auto baseline = state.resampler_state;
    if (baseline.Fs_in_kHz != 16 || baseline.Fs_out_kHz != 48 || baseline.inputDelay != 7)
      return 1;
    const int channel = topology == 4;
    const int channels = topology >= 2 ? 2 : 1;
    for (int frame = 0; frame < 1000; ++frame) {
      const int samples = frame & 1 ? 160 : 320;
      std::array<opus_int16, 1300> storage{}, reference{};
      auto* in = storage.data() + 961;
      for (int i = 0; i < samples; ++i) {
        seed = 1664525u * seed + 1013904223u;
        in[i] = static_cast<opus_int16>(seed >> 16);
      }
      reference = storage;
      auto* source = reference.data() + 961;
      silk_resampler_segments(baseline, source, samples, [&](const opus_int16* head, const opus_int16*) {
        copy_n_items(head, baseline.inputDelay, source - baseline.inputDelay);
        silk_resampler_private_IIR_FIR<silk_max_frame_length>(&baseline, reference.data(), source - baseline.inputDelay, samples, samples);
      });
      std::array<float, 1920> pcm{};
      silk_resample_and_store_channel(state, storage.data(), in, samples, pcm.data(), 3 * samples, channels, channel, topology == 2, topology == 0);
      if (reference != storage || std::memcmp(&baseline, &state.resampler_state, sizeof(baseline)))
        return 2;
      if (topology)
        for (int i = 0; i < 3 * samples; ++i)
          for (int j = 0; j < channels; ++j)
            if (pcm[channels * i + j] != (topology == 2 || channel == j ? reference[i] / 32768.f : 0.f))
              return 3;
      ++checks;
    }
  }
  std::printf("%d histories and samples matched\n", checks);
}
