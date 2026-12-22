#include "../src/opus_codec.cpp"

int main() {
  constexpr int leaf = 11, leaves = 4, n = leaf * leaves, pulses = 9, lags = celt_envelope::lags;
  constexpr std::array<std::array<int, leaves>, 2> orders{{{0, 1, 2, 3}, {3, 2, 0, 1}}};
  using spectrum = std::array<float, n>;
  const auto products = [](const spectrum& v) {
    std::array<double, lags> sum{};
    for (int m = 1; m <= lags; ++m)
      for (int j = 0; j + m < n; ++j)
        sum[m - 1] += static_cast<double>(v[j]) * v[j + m];
    return sum;
  };
  double plain = 0, kept = 0;
  opus_uint32 seed = 1;
  for (int trial = 0; trial < 64; ++trial) {
    spectrum source;
    for (float& v : source) {
      seed = celt_lcg_rand(seed);
      v = static_cast<float>(static_cast<opus_int32>(seed)) / 2147483648.f;
    }
    renormalise_vector(source.data(), n, 1.f);
    const auto target = products(source);
    for (const bool track : {false, true}) {
      auto band = source;
      band_ctx ctx{};
      auto& envelope = ctx.envelope.emplace(band.data());
      std::ranges::copy(source, envelope.current.begin() + lags);
      for (const int part : orders[trial & 1]) {
        float* const x = band.data() + part * leaf;
        const float gain = std::sqrt(celt_inner_prod_c(x, x, leaf));
        if (track)
          celt_lean_to_envelope(envelope, x, leaf);
        std::array<int, leaf> packed;
        op_pvq_search_c(x, pulses, leaf, 1, packed.data(), true, nullptr, hybrid_first_band);
        celt_track_envelope(ctx, x, packed, pulses, 1, gain);
      }
      spectrum decoded;
      std::copy_n(envelope.current.begin() + lags, n, decoded.begin());
      if (std::abs(celt_inner_prod_c(decoded.data(), decoded.data(), n) - 1.f) > 1e-5f)
        return 3;
      const auto result = products(decoded);
      for (int m = 0; m < lags; ++m) {
        const double error = result[m] - target[m];
        if (std::abs(error - envelope.error[m]) > 1e-5)
          return 1;
        (track ? kept : plain) += error * error;
      }
    }
  }
  return kept < .6 * plain ? 0 : 2;
}
