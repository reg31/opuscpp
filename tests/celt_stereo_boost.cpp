#include "../src/opus_codec.cpp"

struct test_random {
  opus_uint32 state = 1;
  int operator()(int low, int high) {
    state = celt_lcg_rand(state);
    return low + static_cast<int>((state >> 8) % static_cast<unsigned>(high - low + 1));
  }
};

static bool shape_matches(test_random& random) {
  constexpr int N = celt_max_frame_samples;
  static std::array<celt_norm, 2 * N> X;
  const int band = random(0, celt_default_nb_ebands - 1), first = 8 * eband5ms[band], n = 8 * eband5ms[band + 1] - first;
  const bool joined = random(0, 2) == 0, direct = !joined && random(0, 1);
  for (float& v : X)
    v = static_cast<float>(random(-1000, 1000)) * .001f;
  std::array<double, 2 * celt_max_band_samples> z;
  std::array<celt_ener, 2 * celt_default_nb_ebands> bandE;
  for (float& e : bandE)
    e = static_cast<float>(random(1, 1000));
  double cross = 0;
  for (int k = 0; k < n; ++k)
    cross += static_cast<double>(X[first + k]) * X[N + first + k];
  const double a = bandE[band], b = bandE[celt_default_nb_ebands + band], whole = std::sqrt(a * a + b * b);
  double sum = 0, energy = 0;
  for (int k = 0; k < n; ++k) {
    const double l = X[first + k], r = X[N + first + k];
    z[k] = direct ? l : joined ? (a * l + (cross < 0 ? -b : b) * r) / whole
                               : std::sqrt(.5) * (l + r);
    z[n + k] = direct ? r : std::sqrt(.5) * (l - r);
  }
  const int count = joined ? n : 2 * n;
  for (int k = 0; k < count; ++k) {
    sum += std::abs(z[k]);
    energy += z[k] * z[k];
  }
  celt_shape_model model{};
  const auto loss_at = [&](int eighth_bits) {
    celt_band_row bits{}, fine{};
    std::array<float, 24> err;
    bits[band] = eighth_bits;
    fine[band] = 12;
    model.losses(X.data(), bandE.data(), band + 1, joined ? band : band + 1, direct, bits, fine, err);
    return err[band];
  };
  float previous = 2.f;
  for (int half_bits = 0; half_bits <= 16; ++half_bits) {
    const float loss = loss_at(4 * half_bits * count);
    if (loss > previous + 1e-5f || loss < 0.f)
      return false;
    previous = loss;
  }
  double lost = 0;
  const double step = sum / (.6375 * count);
  for (int k = 0; k < count; ++k)
    lost += std::min(z[k] * z[k], step * step / 12);
  return previous < .01f && std::abs(loss_at(16 * count) - (2 - 2 * std::sqrt(std::max(0., 1 - lost / energy)))) < 1e-4;
}

int main() {
  test_random random;
  for (int trial = 0; trial < 2000; ++trial)
    if (!shape_matches(random))
      return 1;
  return 0;
}
