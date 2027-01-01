#include "../src/opus_codec.cpp"

static opus_uint32 state = 1;

static int draw(int limit) {
  state = celt_lcg_rand(state);
  return static_cast<int>((state >> 16) % static_cast<unsigned>(limit));
}

static opus_uint32 allocation_digest() {
  opus_uint32 digest = 2166136261u;
  const auto add = [&](int value) {
    digest = (digest ^ static_cast<opus_uint32>(value)) * 16777619u;
  };
  for (int trial = 0; trial < 40000; ++trial) {
    const int C = 1 + draw(2), LM = draw(4), start = draw(4) ? 0 : 17, end = start + 1 + draw(celt_default_nb_ebands - start);
    std::array<unsigned char, 1275> packet;
    for (auto& byte : packet)
      byte = static_cast<unsigned char>(draw(256));
    const int bytes = 2 + draw(draw(3) ? 160 : 1273);
    std::array<int, celt_default_nb_ebands> cap, offsets{}, bits{}, fine{}, priority{};
    std::copy_n(celt_caps_for(LM, C).data(), celt_default_nb_ebands, cap.data());
    for (int b = start; b < end; ++b)
      offsets[b] = draw(4) ? 0 : draw(cap[b] + 1);
    int intensity = start + draw(end - start + 1), dual = draw(2), reserve = 0;
    opus_int32 balance = 0;
    ec_ctx coder;
    ec_dec_init(&coder, packet.data(), static_cast<opus_uint32>(bytes));
    const int trim = draw(11), transient = draw(2), previous = draw(end + 1), bandwidth = start + draw(end - start);
    add(clt_compute_allocation<false>(start, end, offsets.data(), cap.data(), trim, &intensity, &dual, bytes, transient, &reserve, &balance, bits.data(), fine.data(), priority.data(), C, LM, &coder, previous, bandwidth));
    for (const int value : {intensity, dual, reserve, balance, static_cast<int>(ec_tell_frac(&coder))})
      add(value);
    for (int b = start; b < end; ++b)
      for (const int value : {bits[b], fine[b], priority[b]})
        add(value);
  }
  return digest;
}

static bool noise_counts_only_above_the_mask() {
  constexpr int bands = celt_default_nb_ebands;
  std::array<celt_ener, 2 * bands> energy;
  energy.fill(1e-3f);
  energy[8] = energy[bands + 8] = 1.f;
  const celt_tilt_model tilt{energy.data(), bands};
  std::array<float, 24> clean{};
  clean.fill(.01f);
  const auto rise = [&](int band) {
    auto noisy = clean;
    noisy[band] = 1.f;
    return tilt.cost(noisy, bands)[1] - tilt.cost(clean, bands)[1];
  };
  return rise(8) > rise(9) && rise(20) > rise(9) && rise(9) >= 0.f;
}

int main() {
  return allocation_digest() == 0x63edb0cc && noise_counts_only_above_the_mask() ? 0 : 1;
}
