#include "../src/opus_codec.cpp"

int main() {
  std::array<float, 32> early{}, late{};
  early[0] = .5f;
  early[3] = .5f;
  early[7] = std::sqrt(.5f);
  late[3] = 1.f;
  if (!celt_delayed_intensity(early.data(), late.data(), 32, 8))
    return 1;
  if (celt_delayed_intensity(late.data(), early.data(), 32, 8))
    return 2;
  late[0] = .125f;
  if (celt_delayed_intensity(early.data(), late.data(), 32, 8))
    return 3;
  late[0] = 0.f;
  late[7] = .5f;
  if (celt_delayed_intensity(early.data(), late.data(), 32, 8))
    return 4;
  std::array<float, 16> half{};
  half[1] = -.4f;
  half[8] = .8f;
  const auto energy = [&] {
    return celt_inner_prod_c(half.data(), half.data(), 16);
  };
  const float initial = energy();
  celt_balance_shared_onset(half.data(), 16);
  if (std::abs(energy() - initial) > 1e-6f || half[1] / half[8] != -.25f)
    return 5;
  half.fill(0.f);
  half[2] = 1.f;
  celt_balance_shared_onset(half.data(), 16);
  if (half[2] != 1.f || energy() != 1.f)
    return 6;
}
