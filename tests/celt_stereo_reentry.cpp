#include "../src/opus_codec.cpp"

int main() {
  constexpr int bands = celt_default_nb_ebands, lm = 3;
  constexpr int n = celt_short_mdct_size << lm;
  std::array<float, 2 * n> x{};
  std::array<float, 2 * bands> energy{}, now{}, old{};
  energy.fill(1.f);
  energy[1] = energy[bands + 1] = 8.f;
  for (int i = 0; i < bands; ++i) {
    now[i] = now[bands + i] = std::log2(energy[i]);
    old[i] = now[i] - 4.f;
    old[bands + i] = now[bands + i] - 1.f;
  }
  const auto first = eband5ms[1] << lm;
  x[first] = x[n + first + 1] = 1.f;
  std::array<int, bands> requested{};
  requested[2] = 1;
  const auto moved = [&](int intensity) {
    auto actual = requested;
    celt_fund_stereo_rise(x.data(), energy.data(), now.data(), old.data(), actual.data(), 0, bands, intensity, lm);
    auto expected = requested;
    std::swap(expected[1], expected[2]);
    return actual == requested ? 0 : actual == expected ? 1
                                                        : -1;
  };
  if (moved(bands) != 1)
    return 1;
  x[n + first + 1] = 0.f;
  for (float polarity : {1.f, -1.f}) {
    x[n + first] = polarity;
    if (moved(bands) != 0)
      return 2;
  }
  x[n + first] = 0.f;
  x[n + first + 1] = 1.f;
  for (int i : {bands - 2, bands - 1}) {
    energy[i] = energy[bands + i] = 4.f;
    requested[i] = 1;
    const int pos = eband5ms[i] << lm;
    x[pos] = .8f;
    x[pos + 4] = .6f;
    x[n + pos + 4] = 1.f;
  }
  if (moved(bands - 2) != 0 || moved(bands) != 1)
    return 3;
  for (int i = 0; i < bands; ++i)
    old[i] = old[bands + i];
  return moved(bands) != 0;
}
