#include "../src/opus_codec.cpp"

int main() {
  const auto grid = std::find_if(celt_split_grids.begin(), celt_split_grids.end(), [](const auto& g) {
    return g.encoded == 7;
  });
  if (grid == celt_split_grids.end())
    return 1;
  if (!celt_even_split({.1125f, .025f}, 2, *grid, .5f))
    return 2;
  if (celt_even_split({.1125f, .05f}, 2, *grid, .5f) || celt_even_split({.1125f, .025f}, 1, *grid, .5f))
    return 3;

  constexpr int n = 16;
  std::array<float, n> x{};
  x[3] = x[10] = x[12] = 1.f;
  std::array<int, n> original{};
  original[2] = original[10] = original[14] = 2;
  original[12] = 1;
  const auto index = celt_rank_packed(original.data(), n);
  auto packed = original;
  const auto updated = celt_preserve_slope(x.data(), packed.data(), n, index);
  std::array<opus_int16, n> decoded{};
  if (updated == index || celt_pvq_unrank(n, 3, updated, decoded.data()) != 3)
    return 4;
  if (decoded[3] != 1 || decoded[10] != 1 || decoded[12] != -1)
    return 5;
  const auto budget = [](auto code) {
    std::array<unsigned char, 12> data{};
    ec_enc coder{};
    ec_enc_init(&coder, data.data(), data.size());
    ec_enc_uint(&coder, code, celt_pvq_v_entry(n, 3));
    return std::pair{coder.rng, ec_tell_frac(&coder)};
  };
  if (budget(index) != budget(updated))
    return 6;
  packed = original;
  x[3] = 2.f;
  if (celt_preserve_slope(x.data(), packed.data(), n, index) != index)
    return 7;
  x[3] = 1.f;
  packed[12] = 0;
  return celt_preserve_slope(x.data(), packed.data(), n, index) != index;
}
