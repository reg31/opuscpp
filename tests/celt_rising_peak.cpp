#include "../src/opus_codec.cpp"

int main() {
  constexpr int pulses = 11;
  constexpr std::array<int, 8> original{2, 3, 0, 2, 4, 1, 7, 7};
  constexpr std::array<int, 8> adjusted{2, 3, 0, 0, 4, 1, 7, 9};
  auto packed = original;
  const std::array<float, 8> target{5, 5, 0, 4, 13, 4, 18, 22};
  std::array<float, 4> energy{2, 12, 3, 0};
  mono_fold_plan plan{};
  band_ctx ctx{};
  ctx.mono_plan = &plan;
  ctx.bandE = energy.data();
  ctx.i = 1;
  const auto before = celt_rank_packed(original.data(), 8);
  const auto refine = [&] {
    return celt_refine_rising_shape(ctx, target.data(), packed.data(), 8, pulses, before);
  };
  const auto after = refine();
  if (after == before || after != celt_rank_packed(adjusted.data(), 8) || packed != original || plan.changed_mask)
    return 1;
  const auto encode = [](opus_uint32 index) {
    std::array<unsigned char, 16> bytes{};
    ec_enc coder{};
    ec_enc_init(&coder, bytes.data(), bytes.size());
    ec_enc_uint(&coder, index, celt_pvq_v_entry(8, pulses));
    return std::pair{coder.rng, ec_tell_frac(&coder)};
  };
  if (encode(before) != encode(after))
    return 2;
  auto flat = target;
  std::reverse(flat.begin(), flat.end());
  if (celt_refine_rising_shape(ctx, flat.data(), packed.data(), 8, pulses, before) != before)
    return 3;
  plan.folded_power = 25.f;
  if (refine() != after || plan.changed_mask != (1u << ctx.i) || packed != original)
    return 4;
}
