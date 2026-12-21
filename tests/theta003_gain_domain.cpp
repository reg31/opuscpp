#include <array>
#include <cfenv>
#include <iostream>
#include <set>
#include <stdexcept>
#include "../src/opus_codec.cpp"

int main() try {
  if (std::fesetround(FE_TONEAREST) != 0)
    throw std::runtime_error("round");
  for (const auto grid : celt_split_grids) {
    const unsigned half = (grid.encoded + 1U) / 2U;
    const unsigned total = (half + 1) * (half + 1);
    constexpr auto top = 1U << 31;
    for (unsigned pivot : {top / 256, top / 2, top}) {
      const auto base = pivot - pivot % total;
      for (unsigned range : {base - 1, base, std::min(top, base + 1), pivot}) {
        if (((std::uint64_t{range} * grid.multiplier) >> grid.shift) != range / total)
          throw std::runtime_error("split range mismatch");
      }
    }
  }
  const auto zero = celt_split_angles[0];
  if (zero.mid != 32767 || zero.side || zero.angle || zero.balance)
    throw std::runtime_error("default split mismatch");
  for (int n = 1; n <= celt_max_band_samples; ++n) {
    for (int stereo : {0, 1}) {
      const int divisor = 2 * n - 1 - (stereo && n == 2);
      for (int numerator = -1; numerator <= 64 * divisor + 1; ++numerator) {
        const int budget = numerator + 32 * divisor;
        const int q = std::clamp(numerator / divisor, 0, 64);
        const int expected = celt_qn_table[q] ? celt_qn_table[q] : celt_max_theta_intervals;
        if (compute_qn(n, budget, -32, 0, stereo).encoded + 1 != expected)
          throw std::runtime_error("split resolution mismatch");
      }
    }
  }
  for (int q = 2; q <= celt_max_theta_intervals; q += 2) {
    const auto quantize = [q](int value) {
      return (value * q + 8192) >> 14;
    };
    for (unsigned edge = 0; edge <= 512; ++edge) {
      const auto threshold = std::bit_cast<float>(((111U << 4) + edge) << 19);
      for (float ratio : {threshold, std::nextafter(threshold, 0.f), std::nextafter(threshold, 65537.f)}) {
        const celt_split_energy power{1.f, ratio};
        if (quantize(celt_partition_direction(power, q)) != quantize(celt_split_direction(power)))
          throw std::runtime_error("partition direction mismatch");
      }
    }
  }
  int symbols = 0, splits = 0;
  for (int q = 2; q <= celt_max_theta_intervals; q += 2) {
    const auto grid = std::ranges::find(celt_split_grids, q - 1, &celt_split_grid::encoded);
    int symbol = 0;
    const int half = q / 2;
    const int total = (half + 1) * (half + 1);
    for (int i = 0; i <= q; ++i) {
      ++splits;
      const auto split = grid == celt_split_grids.end() ? celt_split_value(i, q) : celt_split_lookup(i, *grid);
      const int angle = i * 16384 / q;
      const auto gains = celt_theta_gains(angle);
      const int balance = i == 0 || i == q ? 0 : bitexact_log2tan(gains[1], gains[0]);
      if (split.angle != angle || split.mid != gains[0] || split.side != gains[1] || split.balance != balance)
        throw std::runtime_error("split gain mismatch");
      if (i > 0) {
        const auto project = [](celt_split_angle g, float r) {
          const float a = static_cast<float>(g.mid) * g.mid, b = static_cast<float>(g.side) * g.side;
          return celt_gram_direction(a + b, r * r * (a + b), r * (a - b));
        };
        for (float ratio : {0.f, 1.e-6f, .01f, .3f, 1.f}) {
          const auto lo = project(celt_split_value(i - 1, q), ratio);
          const auto hi = project(split, ratio);
          const auto a = std::atan2(lo.side, lo.mid);
          const auto b = std::atan2(hi.side, hi.mid);
          const auto center = (a + b) * .5f;
          for (float theta : {a, b, center, std::nextafter(center, a), std::nextafter(center, b), .25f * a + .75f * b, .75f * a + .25f * b}) {
            const celt_split_energy target{std::cos(theta), std::sin(theta)};
            const float ref = std::atan2(target.side, target.mid);
            if (celt_closer_to_upper(target, lo, hi) != (std::abs(b - ref) < std::abs(a - ref)))
              throw std::runtime_error("stereo angle selection mismatch");
          }
        }
      }
      for (int k = 0; k <= std::min(i, q - i); ++k, ++symbol) {
        if (celt_triangle_index(symbol, half) != i)
          throw std::runtime_error("triangular symbol mismatch");
      }
    }
    symbols += symbol;
    if (symbol != total)
      throw std::runtime_error("triangular domain mismatch");
  }
  constexpr int N = 12, LM = 1, band = 15, initial_budget = 167;
  const int cap = logN400[band] + LM * 8;
  const int qn = compute_qn(N, initial_budget, (cap >> 1) - 4, cap, 1).encoded + 1;
  if (qn != 4)
    throw std::runtime_error("retained5ms-tail qn/domain mismatch");
  const std::array<std::array<float, 2>, 7> directions{{{1.f, 0.f}, {0.8f, 0.6f}, {0.6f, 0.8f}, {0.f, 1.f}, {-0.6f, 0.8f}, {-0.8f, 0.6f}, {-1.f, 0.f}}};
  std::set<int> angles;
  std::set<int> old_endpoint_mismatches;
  int checks = 0;
  for (const auto& direction : directions) {
    for (const bool rdo : {false, true}) {
      std::array<celt_norm, N> X{}, Y{};
      X[0] = 1.f;
      Y[0] = direction[0];
      Y[1] = direction[1];
      std::array<celt_ener, 2 * celt_default_nb_ebands> energies{};
      energies.fill(1.f);
      std::array<unsigned char, 4096> bytes{};
      ec_ctx ec{};
      ec_enc_init(&ec, bytes.data(), static_cast<opus_uint32>(bytes.size()));
      band_ctx ctx{};
      ctx.encode = 1;
      ctx.resynth = 1;
      ctx.i = band;
      ctx.intensity = celt_default_nb_ebands;
      ctx.ec = &ec;
      ctx.bandE = energies.data();
      ctx.remaining_bits = 631;
      ctx.rdo = rdo;
      ctx.rdo_left = ctx.rdo_right = 1.f;
      ctx.rdo_direction = celt_gram_direction(1.f, 1.f, direction[0]);
      int budget = initial_budget, fill = 3;
      const auto actual = compute_theta<true>(&ctx, X.data(), Y.data(), N, &budget, 1, 1, LM, &fill);
      const auto model = celt_theta_gains(actual.itheta);
      constexpr float scale = 1.f / 32768;
      const float actual_mid = actual.mid;
      const float actual_side = actual.side;
      if (scale * model[0] != actual_mid || scale * model[1] != actual_side)
        throw std::runtime_error("producer/consumer Q15 scaling mismatch");
      const double m = model[0], s = model[1];
      const double cm = actual_mid, cs = actual_side;
      if ((m * m - s * s) / (m * m + s * s) != (cm * cm - cs * cs) / (cm * cm + cs * cs))
        throw std::runtime_error("model/actual consumer scaling units mismatch");
      if (actual.itheta == 0 || actual.itheta == 16384) {
        const std::array<int, 2> old_raw{
            bitexact_cos(static_cast<opus_int16>(actual.itheta)),
            bitexact_cos(static_cast<opus_int16>(16384 - actual.itheta))};
        if (scale * old_raw[0] != actual_mid || scale * old_raw[1] != actual_side)
          old_endpoint_mismatches.insert(actual.itheta);
      }
      angles.insert(actual.itheta);
      ++checks;
    }
  }
  if (!angles.contains(0) || !angles.contains(16384) || angles.size() < 5 || old_endpoint_mismatches.size() != 2)
    throw std::runtime_error("required endpoint/interior coverage missing");
  std::cout << "{\"status\":\"PASS_ACTUAL_CONSUMER_GAIN_DOMAIN\",\"checks\":" << checks
            << ",\"splits\":" << splits << ",\"symbols\":" << symbols
            << ",\"N\":12,\"LM\":1,\"band\":15,\"budgetQ3\":167,\"qn\":4,"
               "\"old_raw_endpoint_mismatches\":2,\"new_Q15_and_actual_Q15_scaled_units_equal\":true,\"angles\":[";
  bool comma = false;
  for (const int a : angles) {
    if (comma)
      std::cout << ',';
    std::cout << a;
    comma = true;
  }
  std::cout << "]}\n";
  return 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
