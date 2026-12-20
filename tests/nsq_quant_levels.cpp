#include "../src/opus_codec.cpp"
#include <cstdio>
#include <limits>

template <bool KnownZero>
static silk_nsq_candidate_pair ref_pair(opus_int32 residual_q10, int Lambda_Q10, int offset_Q10) {
  if constexpr (KnownZero)
    return {offset_Q10, offset_Q10, 0, 0, 0, 0};
  opus_int32 q1_Q10 = residual_q10 - offset_Q10;
  opus_int32 q1_Q0 = q1_Q10 >> 10;
  if (Lambda_Q10 > 2048) {
    const auto rdo_offset = Lambda_Q10 / 2 - 512;
    if (q1_Q10 > rdo_offset) {
      q1_Q0 = (q1_Q10 - rdo_offset) >> 10;
    } else if (q1_Q10 < -rdo_offset)
      q1_Q0 = (q1_Q10 + rdo_offset) >> 10;
    else
      q1_Q0 = q1_Q10 < 0 ? -1 : 0;
  }
  opus_int32 q2_Q10;
  if (q1_Q0 > 0) {
    q1_Q10 = q1_Q0 * 1024 - 80 + offset_Q10;
    q2_Q10 = q1_Q10 + 1024;
  } else if (q1_Q0 == 0) {
    q1_Q10 = offset_Q10;
    q2_Q10 = q1_Q10 + (1024 - 80);
  } else if (q1_Q0 == -1) {
    q2_Q10 = offset_Q10;
    q1_Q10 = q2_Q10 - (1024 - 80);
  } else {
    q1_Q10 = q1_Q0 * 1024 + 80 + offset_Q10;
    q2_Q10 = q1_Q10 + 1024;
  }
  const auto lambda_i16 = static_cast<opus_int32>(static_cast<opus_int16>(Lambda_Q10));
  const auto rd1_bias = static_cast<opus_int32>(static_cast<opus_int16>(q1_Q10 < 0 ? -q1_Q10 : q1_Q10)) * lambda_i16;
  const auto rd2_bias = static_cast<opus_int32>(static_cast<opus_int16>(q2_Q10 < 0 ? -q2_Q10 : q2_Q10)) * lambda_i16;
  return {q1_Q10, q2_Q10, silk_square_i16(residual_q10 - q1_Q10), silk_square_i16(residual_q10 - q2_Q10), rd1_bias, rd2_bias};
}

#if defined(OPUSCPP_HAS_SIMD)
static bool check_packed_candidates(int lambda, int offset) {
  constexpr int min_q10 = -(31 << 10), max_q10 = 30 << 10;
  for (int base = min_q10; base <= max_q10; base += 4) {
    std::array<opus_int32, 4> residual, prior, preferred, other, best_cost, other_cost;
    bool tied = false;
    for (int i = 0; i < 4; ++i) {
      residual[i] = std::min(max_q10, base + i);
      prior[i] = std::bit_cast<opus_int32>(static_cast<opus_uint32>(residual[i]) * 0x1a8583ebu);
      const auto p = ref_pair<false>(residual[i], lambda, offset);
      const auto first = wrap_add(p.rate1_Q20, p.dist1_Q20), second = wrap_add(p.rate2_Q20, p.dist2_Q20);
      tied |= first == second;
      const auto a = first >> 10, b = second >> 10;
      preferred[i] = a < b ? p.q1_Q10 : p.q2_Q10;
      other[i] = a < b ? p.q2_Q10 : p.q1_Q10;
      best_cost[i] = wrap_add(prior[i], std::min(a, b));
      other_cost[i] = wrap_add(prior[i], std::max(a, b));
    }
    for (const bool retry : {false, true}) {
      std::array<opus_int32, 4> levels{}, cost{};
      auto alternate = residual, previous = prior;
      const bool decided = opuscpp_simd::nsq::select_four(levels.data(), cost.data(), alternate.data(), previous.data(), lambda, offset, retry);
      if (retry && tied) {
        if (decided || alternate != residual || previous != prior)
          return false;
      } else if (!decided || levels != preferred || alternate != other || cost != best_cost || previous != other_cost) {
        return false;
      }
    }
  }
  return true;
}
#endif

static_assert(sizeof(silk_nsq_quant_level_pair) == 4 && sizeof(silk_nsq_quant_levels) == 248);
int main() {
  const int lambdas[] = {0, 1, 512, 1024, 2047, 2048, 2049, 3072, 4096, 8192, 16384, 32767, 32768, 65535, std::numeric_limits<int>::max()};
  long cases = 0, fixed_cases = 0, failures = 0, max_index = 0;
  for (int row = 0; row < 2; ++row)
    for (int col = 0; col < 2; ++col) {
      const int offset = silk_Quantization_Offsets_Q10[row][col];
#if defined(OPUSCPP_HAS_SIMD)
      for (const int lambda : lambdas) {
        if (!check_packed_candidates(lambda, offset)) {
          std::fprintf(stderr, "Packed cost mismatch at lambda %d and offset %d\n", lambda, offset);
          return 3;
        }
      }
#endif
      for (int pulse = -128; pulse <= 127; ++pulse) {
        const auto fixed = silk_quantize_candidate_pair(true, 0, 0, offset, pulse);
        const int expected = pulse * 1024 + (pulse < 0 ? 80 : pulse > 0 ? -80
                                                                        : 0) +
                             offset;
        ++fixed_cases;
        if (fixed.q1_Q10 != expected || fixed.q2_Q10 != expected || fixed.dist1_Q20 != 0 ||
            fixed.dist2_Q20 != 0 || fixed.rate1_Q20 != 0 || fixed.rate2_Q20 != 0)
          ++failures;
      }
      for (int Lambda : lambdas)
        for (int residual = -31744; residual <= 30720; ++residual)
          for (int kz = 0; kz < 2; ++kz) {
            if (!kz) {
              opus_int32 q1 = residual - offset;
              opus_int32 qb = q1 >> 10;
              if (Lambda > 2048) {
                const auto rdo = Lambda / 2 - 512;
                if (q1 > rdo)
                  qb = (q1 - rdo) >> 10;
                else if (q1 < -rdo)
                  qb = (q1 + rdo) >> 10;
                else
                  qb = q1 < 0 ? -1 : 0;
              }
              const long idx = qb + 32;
              if (idx < 0 || idx > 61) {
                std::printf("INDEX_FAIL %ld\n", idx);
                return 2;
              }
              max_index = std::max(max_index, idx);
            }
            const auto a = silk_quantize_candidate_pair(kz != 0, residual, Lambda, offset);
            const silk_nsq_candidate_pair b = kz ? ref_pair<true>(residual, Lambda, offset) : ref_pair<false>(residual, Lambda, offset);
            ++cases;
            if (a.q1_Q10 != b.q1_Q10 || a.q2_Q10 != b.q2_Q10 || a.dist1_Q20 != b.dist1_Q20 || a.dist2_Q20 != b.dist2_Q20 ||
                a.rate1_Q20 != b.rate1_Q20 || a.rate2_Q20 != b.rate2_Q20) {
              if (failures < 5)
                std::printf("FAIL row=%d col=%d lambda=%d residual=%d kz=%d\n", row, col, Lambda, residual, kz);
              ++failures;
            }
          }
    }
  std::printf("ORACLE cases=%ld fixed_cases=%ld failures=%ld max_index_seen=%ld table_bytes=%zu\n",
              cases, fixed_cases, failures, max_index, sizeof(silk_nsq_quant_levels));
  return failures == 0 ? 0 : 1;
}
