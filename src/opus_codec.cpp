#include "opus_codec.h"

#include <functional>
#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cmath>
#include <cfloat>
#include <charconv>
#include <cfenv>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <numbers>
#include <numeric>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

#if !defined(OPUSCPP_NO_SIMD) && !defined(_M_ARM64EC)
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if !defined(__AVX2__) && (defined(__clang__) || defined(__GNUC__))
#define OPUSCPP_X86_TARGET_SCOPE
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2"))), apply_to = function)
#else
#pragma GCC push_options
#pragma GCC target("avx2")
#endif
#endif
#include "opus_simd.h"
#elif defined(__aarch64__) || defined(_M_ARM64)
#include "opus_simd.h"
#endif
#endif

using opus_int8 = std::int8_t;
using opus_uint8 = std::uint8_t;
using opus_uint16 = std::uint16_t;
using opus_int64 = std::int64_t;

constexpr auto opus_int32_min = std::numeric_limits<opus_int32>::min();
constexpr auto opus_int32_max = std::numeric_limits<opus_int32>::max();

constexpr auto ec_code_top = static_cast<opus_uint32>(1) << 31;
constexpr auto ec_code_bot = ec_code_top >> 8;
constexpr auto ec_code_mask = ec_code_top - 1;
constexpr auto ec_byte_mask = (1U << 8U) - 1U;

constexpr auto q7_shift = 7;
constexpr auto q7_scale = 1 << q7_shift;

constexpr opus_int32 silk_log_60_q7 = 756;
constexpr opus_int32 silk_log_100_q7 = 851;
constexpr opus_int32 silk_log_60_q15 = silk_log_60_q7 << 8;
constexpr opus_int32 silk_log_100_q15 = silk_log_100_q7 << 8;

constexpr int opus_mode_silk_only = 1000;
constexpr int opus_mode_hybrid = 1001;
constexpr int opus_mode_celt_only = 1002;

constexpr int opus_max_frame_samples_48k = 5760;
constexpr int opus_max_pcm_samples = opus_max_frame_samples_48k * 2;
constexpr int opus_max_multiframe_packet_bytes = 1276 * 6;

constexpr int celt_default_overlap = 120;
constexpr int celt_default_nb_ebands = 21;
constexpr int celt_stereo_analysis_bands = 13;
constexpr int celt_max_channels = 2;
constexpr int celt_sample_rate = 48000;
constexpr int celt_short_mdct_size = 120;
constexpr int celt_max_lm = 3;
constexpr int celt_allocation_vector_count = 11;
constexpr std::array<float, 4> celt_preemphasis{0.85000610f, 0.0f, 1.0f, 1.0f};
constexpr int celt_max_frame_samples = 960;
constexpr int celt_mdct_size = 2 * celt_max_frame_samples;
constexpr int celt_max_pitch_period = 1024;
constexpr int celt_min_pitch_period = 15;
constexpr int celt_max_band_samples = 22 * 8;
constexpr int celt_max_norm_samples = celt_max_channels * 78 * 8;
constexpr int encoder_short_stage_samples_per_channel = celt_max_frame_samples + celt_sample_rate / 100;
constexpr int encoder_max_stage_samples = (3 * celt_max_frame_samples + celt_sample_rate / 100) * celt_max_channels;

constexpr int silk_nlsf_cb1_vectors = 32;
constexpr int silk_nlsf_max_survivors = 16;
constexpr int silk_nlsf_max_order = 16;
constexpr int silk_vad_max_work_samples = 400;

[[nodiscard]] static inline bool hold_codec_environment(std::fenv_t& original) noexcept {
  if (std::fegetenv(&original) != 0)
    return false;
  std::fenv_t held;
  if (std::feholdexcept(&held) == 0)
    return true;
  std::fesetenv(&original);
  return false;
}

[[nodiscard]] constexpr auto is_supported_sample_rate(const opus_int32 Fs) noexcept -> bool {
  return Fs == 48000 || Fs == 24000 || Fs == 16000 || Fs == 12000 || Fs == 8000;
}

[[nodiscard]] constexpr auto is_supported_channel_count(const int channels) noexcept -> bool {
  return channels == 1 || channels == 2;
}

[[nodiscard]] constexpr auto has_required_storage(const void* data, int required_count) noexcept -> bool {
  return required_count <= 0 || data != nullptr;
}

[[nodiscard]] constexpr auto interleaved_frame_size(std::size_t samples, int channels) noexcept -> int {
  if (channels == 2) {
    if ((samples & 1U) != 0) {
      return -1;
    }
    samples >>= 1U;
  }
  return samples <= static_cast<std::size_t>(std::numeric_limits<int>::max()) ? static_cast<int>(samples) : -1;
}

[[nodiscard]] constexpr auto low_bits_mask(const unsigned bits) noexcept -> opus_uint32 {
  return (opus_uint32{1} << bits) - 1U;
}

[[nodiscard]] constexpr auto parabolic_q7_term(const opus_int32 frac_q7, const opus_int16 coefficient) noexcept -> opus_int32 {
  return frac_q7 + static_cast<opus_int32>((static_cast<opus_int64>(frac_q7 * (q7_scale - frac_q7)) * coefficient) >> 16);
}

[[nodiscard]] constexpr auto wrap_shift_left(opus_int32 value, unsigned shift) noexcept -> opus_int32 {
  return std::bit_cast<opus_int32>(std::bit_cast<opus_uint32>(value) << shift);
}

[[nodiscard]] constexpr auto wrap_add(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return std::bit_cast<opus_int32>(std::bit_cast<opus_uint32>(lhs) + std::bit_cast<opus_uint32>(rhs));
}

[[nodiscard]] constexpr auto wrap_subtract(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return std::bit_cast<opus_int32>(std::bit_cast<opus_uint32>(lhs) - std::bit_cast<opus_uint32>(rhs));
}

[[nodiscard]] constexpr auto silk_mul_wb(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return static_cast<opus_int32>((static_cast<opus_int64>(lhs) * static_cast<opus_int16>(rhs)) >> 16);
}

[[nodiscard]] constexpr auto silk_mla_wb(opus_int32 accumulator, opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return wrap_add(accumulator, silk_mul_wb(lhs, rhs));
}

[[nodiscard]] constexpr auto silk_mul_high(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return static_cast<opus_int32>((static_cast<opus_int64>(lhs) * rhs) >> 32);
}

[[nodiscard]] constexpr auto multiply_q16(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return static_cast<opus_int32>((static_cast<opus_int64>(lhs) * rhs) >> 16);
}

static void scale_q16_buffer(opus_int32* data, const int count, const opus_int32 gain_Q16) noexcept {
  for (int i = 0; i < count; ++i)
    data[i] = multiply_q16(gain_Q16, data[i]);
}

template <int Shift>
  requires(Shift >= 0)
[[nodiscard]] constexpr auto silk_mul_i16_shift(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return static_cast<opus_int32>(static_cast<opus_int16>(lhs)) * static_cast<opus_int16>(rhs) >> Shift;
}

template <int FractionBits, std::floating_point T> [[nodiscard]] consteval auto fixed_q(T value) noexcept -> opus_int32 {
  return static_cast<opus_int32>(value * static_cast<T>(opus_int64{1} << FractionBits) + static_cast<T>(0.5));
}

[[nodiscard]] constexpr auto bandwidth_to_endband(const int bandwidth) noexcept -> int {
  constexpr std::array end_bands{13, 17, 17, 19, 21};
  return bandwidth >= 1101 && bandwidth <= 1105 ? end_bands[static_cast<std::size_t>(bandwidth - 1101)] : 21;
}

template <std::signed_integral Integer> [[nodiscard]] static constexpr auto rounded_rshift(Integer value, int shift) noexcept -> Integer {
  return shift == 1 ? (value >> 1) + (value & 1) : ((value >> (shift - 1)) + 1) >> 1;
}

[[nodiscard]] static auto saturate_int16_from_int32(opus_int32 value) noexcept -> opus_int16 {
  return static_cast<opus_int16>(std::clamp(value, static_cast<opus_int32>(-32768), static_cast<opus_int32>(32767)));
}

[[nodiscard]] static constexpr auto saturate_int32(opus_int64 value) noexcept -> opus_int32 {
  return static_cast<opus_int32>(std::clamp(value, static_cast<opus_int64>(opus_int32_min), static_cast<opus_int64>(opus_int32_max)));
}

template <int Shift>
  requires(Shift > 0)
[[nodiscard]] static auto scale_and_saturate_q14(opus_int32 sample_q14, opus_int32 gain) noexcept -> opus_int16 {
  return saturate_int16_from_int32(rounded_rshift(multiply_q16(sample_q14, gain), Shift));
}

template <int Shift>
  requires(Shift > 0 && Shift < 32)
[[nodiscard]] static auto saturating_left_shift(opus_int32 value) noexcept -> opus_int32 {
  if (value > (opus_int32_max >> Shift)) {
    return opus_int32_max;
  }
  if (value < (opus_int32_min >> Shift)) {
    return opus_int32_min;
  }
  return wrap_shift_left(value, Shift);
}

[[nodiscard]] static auto saturating_left_shift(opus_int32 value, int shift) noexcept -> opus_int32 {
  return shift <= 0 ? value : saturate_int32(static_cast<opus_int64>(value) * (opus_int64{1} << shift));
}

[[nodiscard]] static auto saturating_add_int32(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  const auto lhs_bits = std::bit_cast<opus_uint32>(lhs), rhs_bits = std::bit_cast<opus_uint32>(rhs);
  const auto result = lhs_bits + rhs_bits;
  if (((lhs_bits ^ result) & (rhs_bits ^ result) & 0x80000000U) != 0)
    return std::bit_cast<opus_int32>(0x7fffffffU + (lhs_bits >> 31));
  return std::bit_cast<opus_int32>(result);
}

[[nodiscard]] static auto delayed_pulse_from_q10(opus_int32 value_q10) noexcept -> opus_int8 {
  return static_cast<opus_int8>(rounded_rshift(value_q10, 10));
}

[[nodiscard]] static auto silk_next_rand_seed(const opus_int32 seed) noexcept -> opus_int32 {
  return std::bit_cast<opus_int32>(opus_uint32{907633515} + static_cast<opus_uint32>(seed) * opus_uint32{196314165});
}

template <typename T> static void zero_n_items(T* destination, const std::size_t count) noexcept {
  std::memset(destination, 0, count * sizeof(T));
}

template <typename T> static void copy_n_items(const T* source, const std::size_t count, T* destination) noexcept {
  if (count == 0 || source == destination) {
    return;
  }
  std::memcpy(destination, source, count * sizeof(T));
}

template <typename T> static void move_n_items(const T* source, const std::size_t count, T* destination) noexcept {
  std::memmove(destination, source, count * sizeof(T));
}

template <typename T> static void zero_object(T& value) noexcept {
  std::memset(static_cast<void*>(&value), 0, sizeof(value));
}

template <typename T>
  requires std::is_trivially_copyable_v<T>
static void zero_object_tail(T& value, std::size_t offset, std::size_t end = sizeof(T)) noexcept {
  std::memset(reinterpret_cast<std::byte*>(&value) + offset, 0, end - offset);
}

template <typename T> [[nodiscard]] static auto offset_ptr(void* base, int offset) noexcept -> T* {
  return reinterpret_cast<T*>(reinterpret_cast<std::byte*>(base) + offset);
}

[[nodiscard]] static auto silk_lpc_prediction_loop(const opus_int32* history_end, const opus_int16* coefficients, const int order) noexcept -> opus_int32;

template <int Order>
  requires(Order == 10 || Order == 16)
[[nodiscard]] static auto silk_lpc_prediction_q10_fixed(const opus_int32* history_end, const opus_int16* coefficients) noexcept -> opus_int32 {
  auto tap = [&](const int index) noexcept {
    return silk_mul_wb(history_end[-index - 1], coefficients[index]);
  };
  if constexpr (Order == 16) {
    opus_int32 sum0 = tap(0) + tap(1) + tap(2) + tap(3);
    opus_int32 sum1 = tap(4) + tap(5) + tap(6) + tap(7);
    opus_int32 sum2 = tap(8) + tap(9) + tap(10) + tap(11);
    const opus_int32 sum3 = tap(12) + tap(13) + tap(14) + tap(15);
    return static_cast<opus_int32>(8 + (sum0 + sum1) + (sum2 + sum3));
  }
  return silk_lpc_prediction_loop(history_end, coefficients, Order);
}

static inline void silk_decode_lpc_subframe_q14(opus_int32* sLPC_Q14, opus_int16* pxq, const int length, const opus_int16* A_Q12, const opus_int32 gain_Q10, const bool order16) noexcept {
  const auto synthesize = [&]<int Order>() noexcept {
#if defined(OPUSCPP_HAS_SIMD)
    opuscpp_simd::DecoderLpcTaps taps;
    if constexpr (Order == 16)
      taps = opuscpp_simd::prepare_decoder_lpc(A_Q12);
    opus_int32 h1 = sLPC_Q14[15], h2 = sLPC_Q14[14], h3 = sLPC_Q14[13], h4 = sLPC_Q14[12];
#endif
    for (int i = 0; i < length; ++i) {
      const auto pred_Q10 = [&] {
#if defined(OPUSCPP_HAS_SIMD)
        if constexpr (Order == 16)
          return opuscpp_simd::decoder_lpc16(sLPC_Q14 + 16 + i, taps, h1, h2, h3, h4);
#endif
        return silk_lpc_prediction_q10_fixed<Order>(sLPC_Q14 + 16 + i, A_Q12);
      }();
      const opus_int32 value = saturating_add_int32(sLPC_Q14[16 + i], saturating_left_shift<4>(pred_Q10));
      sLPC_Q14[16 + i] = value;
#if defined(OPUSCPP_HAS_SIMD)
      if constexpr (Order == 16) {
        h4 = h3;
        h3 = h2;
        h2 = h1;
        h1 = value;
      }
#endif
      pxq[i] = scale_and_saturate_q14<8>(value, gain_Q10);
    }
  };
  if (order16) {
    synthesize.template operator()<16>();
  } else {
    synthesize.template operator()<10>();
  }
}

[[nodiscard]] static auto silk_lpc_prediction_q10(const opus_int32* history_end, const opus_int16* coefficients, const int order) noexcept -> opus_int32 {
  return order == 10 ? silk_lpc_prediction_q10_fixed<10>(history_end, coefficients)
                     : silk_lpc_prediction_q10_fixed<16>(history_end, coefficients);
}

[[nodiscard]] static auto silk_lpc_prediction_loop(const opus_int32* history_end, const opus_int16* coefficients, const int order) noexcept -> opus_int32 {
  auto prediction_q10 = static_cast<opus_int32>(order >> 1);
  for (int tap_index = 0; tap_index < order; ++tap_index) {
    prediction_q10 = silk_mla_wb(prediction_q10, history_end[-tap_index - 1], coefficients[tap_index]);
  }
  return prediction_q10;
}

template <bool Mix>
static void silk_lpc_synth_q14(opus_int32* s, opus_int32* history, const opus_int16* A_Q12, int order, opus_int16* frame, int n, opus_int32 gain_Q10,
                               opus_int32 gain_step_Q16 = 0) noexcept {
  std::memcpy(s - 16, history, static_cast<std::size_t>(16 * sizeof(opus_int32)));
  for (int i = 0; i < n; ++i) {
    s[i] = saturating_add_int32(s[i], saturating_left_shift<4>(silk_lpc_prediction_loop(s + i, A_Q12, order)));
    const opus_int16 sample = scale_and_saturate_q14<8>(s[i], Mix ? gain_Q10 : multiply_q16(gain_Q10, (1 << 16) - (i + 1) * gain_step_Q16));
    frame[i] = Mix ? saturate_int16_from_int32(frame[i] + sample) : sample;
  }
  std::memcpy(history, s + n - 16, static_cast<std::size_t>(16 * sizeof(opus_int32)));
}

[[nodiscard]] static auto silk_ltp_prediction_5tap(const opus_int32* pred_lag_ptr, const opus_int16* coefficients) noexcept -> opus_int32 {
  auto prediction = opus_int32{2};
  for (int tap = 0; tap < 5; ++tap) {
    prediction = silk_mla_wb(prediction, pred_lag_ptr[-tap], coefficients[static_cast<std::size_t>(tap)]);
  }
  return prediction;
}

using opus_val16 = float;
using opus_val32 = float;
using opus_val64 = float;
using celt_sig = float;
using celt_norm = float;
using celt_ener = float;
using celt_glog = float;
using opus_res = float;
using celt_coef = float;
using ec_window = opus_uint32;
struct ec_ctx {
  unsigned char* buf;
  opus_uint32 storage, end_offs, offs, rng, val, ext;
  ec_window end_window;
  int nend_bits, nbits_total, rem, error;
};
using ec_enc = ec_ctx;
using ec_dec = ec_ctx;

[[nodiscard]] inline auto ec_tell(const ec_ctx* state) noexcept -> int {
  return state->nbits_total - std::bit_width(state->rng);
}
static opus_uint32 ec_tell_frac(const ec_ctx* _this) {
  constexpr std::array<opus_uint16, 8> corrections{35733, 38967, 42495, 46340, 50535, 55109, 60097, 65535};
  const opus_uint32 nbits = _this->nbits_total << 3;
  int l = std::bit_width(_this->rng);
  const opus_uint32 r = _this->rng >> (l - 16);
  unsigned b = (r >> 12) - 8;
  b += r > corrections[b];
  l = (l << 3) + b;
  return nbits - l;
}

[[nodiscard]] constexpr auto celt_udiv(opus_uint32 numerator, opus_uint32 denominator) noexcept -> opus_uint32 {
  return numerator / denominator;
}

template <bool AtEnd = false> static int ec_read_byte(ec_dec* _this) {
  auto& pos = AtEnd ? _this->end_offs : _this->offs;
  return pos < _this->storage ? _this->buf[AtEnd ? _this->storage - ++pos : pos++] : 0;
}

static void ec_dec_normalize_if_needed(ec_dec* _this) {
  while (_this->rng <= ec_code_bot) {
    _this->nbits_total += (8);
    _this->rng <<= (8);
    int sym = _this->rem;
    _this->rem = ec_read_byte(_this);
    sym = (sym << (8) | _this->rem) >> ((8) - (((32) - 2) % (8) + 1));
    _this->val = ((_this->val << (8)) + (ec_byte_mask & ~sym)) & ec_code_mask;
  }
}

static void ec_dec_init(ec_dec* _this, unsigned char* _buf, opus_uint32 _storage) {
  *_this = {.buf = _buf, .storage = _storage, .rng = 1U << (((32) - 2) % (8) + 1), .nbits_total = (32) + 1 - (((32) - (((32) - 2) % (8) + 1)) / (8)) * (8)};
  _this->rem = ec_read_byte(_this);
  _this->val = _this->rng - 1 - (_this->rem >> ((8) - (((32) - 2) % (8) + 1)));
  ec_dec_normalize_if_needed(_this);
}

template <unsigned Shift = 0> static unsigned ec_decode(ec_dec* _this, unsigned _ft) {
  _this->ext = Shift > 0 ? _this->rng >> Shift : celt_udiv(_this->rng, _ft);
  const unsigned s = static_cast<unsigned>(_this->val / _this->ext) + 1U;
  return _ft - (s + ((_ft - s) & -(_ft < s)));
}

static inline void ec_dec_update(ec_dec* _this, unsigned _fl, unsigned _fh, unsigned _ft) {
  opus_uint32 s = ((_this->ext) * (_ft - _fh));
  _this->val -= s;
  _this->rng = _fl > 0 ? ((_this->ext) * (_fh - _fl)) : _this->rng - s;
  ec_dec_normalize_if_needed(_this);
}

static opus_uint32 ec_dec_bits(ec_dec* _this, unsigned _bits) {
  ec_window window = _this->end_window;
  int available = _this->nend_bits;
  if (static_cast<unsigned>(available) < _bits) {
    for (; available <= (static_cast<int>(sizeof(ec_window)) * 8) - (8); available += (8))
      window |= static_cast<ec_window>(ec_read_byte<true>(_this)) << available;
  }
  const opus_uint32 ret = static_cast<opus_uint32>(window) & low_bits_mask(_bits);
  window >>= _bits;
  available -= _bits;
  _this->end_window = window;
  _this->nend_bits = available;
  _this->nbits_total += _bits;
  return ret;
}

static int ec_dec_bit_logp(ec_dec* coder, unsigned logp) {
  const auto split = coder->rng >> logp;
  const bool bit = coder->val < split;
  if (!bit) {
    coder->val -= split;
  }
  coder->rng = bit ? split : coder->rng - split;
  ec_dec_normalize_if_needed(coder);
  return bit;
}

static int ec_dec_binary_icdf8(ec_dec* coder, opus_uint8 cutoff) {
  const auto split = (coder->rng >> 8) * cutoff;
  const bool bit = coder->val < split;
  const auto zero_mask = opus_uint32{0} - static_cast<opus_uint32>(!bit);
  const auto zero_range = coder->rng - split;
  coder->val -= split & zero_mask;
  coder->rng = split ^ ((split ^ zero_range) & zero_mask);
  ec_dec_normalize_if_needed(coder);
  return bit;
}

static int ec_dec_icdf(ec_dec* _this, const unsigned char* _icdf, unsigned _ftb) {
  opus_uint32 s, t;
  int ret;
  s = _this->rng;
  const opus_uint32 d = _this->val;
  const opus_uint32 r = s >> _ftb;
  for (ret = 0, t = s, s = ((r) * (_icdf[0])); d < s; t = s, s = ((r) * (_icdf[++ret]))) {}
  _this->val = d - s;
  _this->rng = t - s;
  ec_dec_normalize_if_needed(_this);
  return ret;
}

static opus_uint32 ec_dec_uint(ec_dec* _this, opus_uint32 _ft) {
  _ft--;
  const int ftb = std::max(static_cast<int>(std::bit_width(_ft)) - 8, 0);
  const unsigned ft = static_cast<unsigned>(_ft >> ftb) + 1;
  const unsigned s = ec_decode(_this, ft);
  ec_dec_update(_this, s, s + 1, ft);
  if (ftb == 0) {
    return s;
  }
  const opus_uint32 t = static_cast<opus_uint32>(s) << ftb | ec_dec_bits(_this, ftb);
  if (t <= _ft) {
    return t;
  }
  _this->error = 1;
  return _ft;
}

template <bool AtEnd> static int ec_write_byte(ec_enc* _this, unsigned _value) {
  if (_this->offs + _this->end_offs >= _this->storage) {
    return -1;
  }
  _this->buf[AtEnd ? _this->storage - ++(_this->end_offs) : _this->offs++] = static_cast<unsigned char>(_value);
  return 0;
}

static void ec_enc_flush_end(ec_enc* _this, ec_window& window, int& used) {
  for (; used >= 8; used -= 8, window >>= 8)
    _this->error |= ec_write_byte<true>(_this, static_cast<unsigned>(window) & ec_byte_mask);
}

static void ec_enc_carry_out(ec_enc* _this, int _c) {
  if (_c != ec_byte_mask) {
    int carry = _c >> (8);
    if (_this->rem >= 0) {
      _this->error |= ec_write_byte<false>(_this, _this->rem + carry);
    }
    for (const auto sym = (ec_byte_mask + carry) & ec_byte_mask; _this->ext > 0; --(_this->ext)) {
      _this->error |= ec_write_byte<false>(_this, sym);
    }
    _this->rem = _c & ec_byte_mask;
  } else
    _this->ext++;
}

static void ec_enc_normalize(ec_enc* _this) {
  for (; _this->rng <= ec_code_bot;) {
    ec_enc_carry_out(_this, static_cast<int>(_this->val >> ((32) - (8) - 1)));
    _this->val = (_this->val << (8)) & ec_code_mask;
    _this->rng <<= (8);
    _this->nbits_total += (8);
  }
}

static void ec_enc_init(ec_enc* _this, unsigned char* _buf, opus_uint32 _size) {
  *_this = {.buf = _buf, .storage = _size, .rng = ec_code_top, .nbits_total = (32) + 1, .rem = -1};
}

static inline void ec_enc_scaled(ec_enc* _this, opus_uint32 r, bool has_low, opus_uint32 fl_tail, opus_uint32 fh_tail) {
  if (has_low) {
    _this->val += _this->rng - r * fl_tail;
    _this->rng = r * (fl_tail - fh_tail);
  } else
    _this->rng -= r * fh_tail;
  ec_enc_normalize(_this);
}

static void ec_encode(ec_enc* _this, unsigned _fl, unsigned _fh, unsigned _ft) {
  ec_enc_scaled(_this, celt_udiv(_this->rng, _ft), _fl > 0, _ft - _fl, _ft - _fh);
}

static void ec_enc_bit_logp(ec_enc* _this, int _val, unsigned _logp) {
  ec_enc_scaled(_this, _this->rng >> _logp, _val != 0, 1, _val == 0);
}

static void ec_enc_icdf(ec_enc* _this, int _s, const unsigned char* _icdf, unsigned _ftb) {
  ec_enc_scaled(_this, _this->rng >> _ftb, _s > 0, _s > 0 ? _icdf[_s - 1] : 0U, _icdf[_s]);
}

static void ec_enc_binary_icdf8(ec_enc* coder, int bit, opus_uint8 cutoff) {
  const auto range = coder->rng;
  const auto split = (range >> 8) * cutoff;
  const auto zero_range = range - split;
  const opus_uint32 selector = opus_uint32{0} - static_cast<opus_uint32>(bit != 0);
  coder->val += zero_range & selector;
  coder->rng = zero_range ^ ((zero_range ^ split) & selector);
  ec_enc_normalize(coder);
}

static void ec_enc_bits(ec_enc* _this, opus_uint32 _fl, unsigned _bits) {
  ec_window window = _this->end_window;
  int used = _this->nend_bits;
  if (used + _bits > (static_cast<int>(sizeof(ec_window)) * 8))
    ec_enc_flush_end(_this, window, used);
  window |= static_cast<ec_window>(_fl) << used;
  used += _bits;
  _this->end_window = window;
  _this->nend_bits = used;
  _this->nbits_total += _bits;
}

static void ec_enc_uint(ec_enc* _this, opus_uint32 _fl, opus_uint32 _ft) {
  _ft--;
  const int ftb = std::max(static_cast<int>(std::bit_width(_ft)) - 8, 0);
  const unsigned ft = (_ft >> ftb) + 1;
  const unsigned fl = static_cast<unsigned>(_fl >> ftb);
  if (ft == 256U)
    ec_encode(_this, fl, fl + 1, 256U);
  else
    ec_encode(_this, fl, fl + 1, ft);
  if (ftb > 0)
    ec_enc_bits(_this, _fl & low_bits_mask(ftb), ftb);
}

template <auto Enc, auto Dec, class T, class... Args> static inline T ec_code(ec_ctx* coder, bool encode, T value, Args... args) {
  if (!encode)
    return static_cast<T>(Dec(coder, args...));
  Enc(coder, value, args...);
  return value;
}

static void ec_enc_patch_initial_bits(ec_enc* _this, unsigned _val, unsigned _nbits) {
  const int shift = (8) - _nbits;
  const unsigned mask = ((1 << _nbits) - 1) << shift;
  if (_this->offs > 0) {
    _this->buf[0] = static_cast<unsigned char>((_this->buf[0] & ~mask) | _val << shift);
  } else if (_this->rem >= 0) {
    _this->rem = (_this->rem & ~mask) | _val << shift;
  } else if (_this->rng <= (ec_code_top >> _nbits)) {
    _this->val = (_this->val & ~(static_cast<opus_uint32>(mask) << ((32) - (8) - 1))) | static_cast<opus_uint32>(_val)
                                                                                            << (((32) - (8) - 1) + shift);
  } else
    _this->error = -1;
}

static void ec_enc_shrink(ec_enc* _this, opus_uint32 _size) {
  move_n_items(_this->buf + _this->storage - _this->end_offs, static_cast<std::size_t>(_this->end_offs),
               _this->buf + _size - _this->end_offs);
  _this->storage = _size;
}

static void ec_enc_done(ec_enc* _this) {
  opus_uint32 msk, end;
  int l = (32) - std::bit_width(_this->rng);
  msk = ec_code_mask >> l;
  end = (_this->val + msk) & ~msk;
  if ((end | msk) >= _this->val + _this->rng) {
    l++;
    msk >>= 1;
    end = (_this->val + msk) & ~msk;
  }
  for (; l > 0; l -= (8)) {
    ec_enc_carry_out(_this, static_cast<int>(end >> ((32) - (8) - 1)));
    end = (end << (8)) & ec_code_mask;
  }
  if (_this->rem >= 0 || _this->ext > 0) {
    ec_enc_carry_out(_this, 0);
  }
  ec_window window = _this->end_window;
  int used = _this->nend_bits;
  ec_enc_flush_end(_this, window, used);
  if (!_this->error) {
    if (_this->buf) {
      zero_n_items(_this->buf + _this->offs, static_cast<std::size_t>(_this->storage - _this->offs - _this->end_offs));
    }
    if (used > 0) {
      if (_this->end_offs >= _this->storage) {
        _this->error = -1;
      } else {
        l = -l;
        if (_this->offs + _this->end_offs >= _this->storage && l < used) {
          window &= (1 << l) - 1;
          _this->error = -1;
        }
        _this->buf[_this->storage - _this->end_offs - 1] |= static_cast<unsigned char>(window);
      }
    }
  }
}
struct kiss_twiddle_cpx {
  float r;
  float i;
};

struct SILKInfo {
  int offset, bitrateBps, actualSilkBps, signalType;
};

constexpr celt_glog signal_bw_retained_margin = 0.7924812436103821f;
constexpr celt_glog signal_bw_retained_decay_20ms = 0.007249784655869007f;
constexpr celt_glog signal_bw_retained_inactive = -1e30f;
constexpr int signal_bw_retained_first_band = 14;
constexpr int signal_bw_retained_bands = 7;

struct SignalBwTemporal {
  static constexpr std::int32_t bootstrap_samples = 2880;
  static constexpr std::int32_t window_samples = 5760;

  std::uint16_t active_samples{};
  std::uint16_t last_frame_samples{};
  std::int32_t remaining[signal_bw_retained_bands]{};

  void observe(int band) noexcept {
    if (band >= signal_bw_retained_first_band && band < signal_bw_retained_first_band + signal_bw_retained_bands)
      remaining[band - signal_bw_retained_first_band] = window_samples + 1;
  }

  int advance(bool active, int source, std::int32_t n, int end_minus_1) noexcept {
    if (!active)
      return source;
    const bool bootstrap = active_samples < bootstrap_samples;
    const std::int32_t elapsed = last_frame_samples;
    for (auto& r : remaining)
      r = r > elapsed ? r - elapsed : 0;
    int expanded = source;
    if (bootstrap) {
      observe(end_minus_1);
      expanded = end_minus_1;
    } else {
      for (int b = signal_bw_retained_first_band; b < signal_bw_retained_first_band + signal_bw_retained_bands; ++b)
        if (remaining[b - signal_bw_retained_first_band] > 0 && b > expanded)
          expanded = b;
      if (source >= 0)
        observe(source);
    }
    if (active_samples >= bootstrap_samples)
      active_samples = bootstrap_samples;
    else
      active_samples = static_cast<std::uint16_t>(std::min(static_cast<std::int32_t>(active_samples) + n, bootstrap_samples));
    last_frame_samples = static_cast<std::uint16_t>(n);
    return expanded;
  }
};

struct classical_leak_record {
  float music_prob, activity_probability;
  opus_uint8 valid : 1;
  opus_uint8 bandwidth : 5;
};
static_assert(sizeof(classical_leak_record) == 12);
struct classical_leak_info {
  float music_prob, music_prob_min, music_prob_max, activity_probability;
  opus_uint8 valid : 1;
  opus_uint8 bandwidth : 5;
};
static_assert(sizeof(classical_leak_info) == 20);
static_assert([] {
  classical_leak_record record{};
  record.valid = 1;
  record.bandwidth = 20;
  return record.valid == 1 && record.bandwidth == 20;
}());

struct classical_leak_state {
  float angle[240];
  float d_angle[240];
  float d2_angle[240];
  float inmem[720];
  opus_uint16 mem_fill;
  opus_uint8 E_count;
  float prev_band_tonality[18];
  float prev_tonality;
  int plucked_evidence_Q7;
  int prev_bandwidth;
  float E[8][18];
  float logE[8][18];
  float E_root[8][18];
  float pair_distance[28];
  float lowE[18];
  float highE[18];
  float meanE[19];
  float bfcc_history[4][4];
  float cmean[4];
  float std[9];
  float Etracker;
  float lowECount;
  int count;
  opus_uint8 write_pos;
  opus_uint8 read_pos;
  opus_uint8 read_subframe;
  bool initialized;
  float hp_ener_accum;
  float rnn_state[24];
  opus_val32 downmix_state[3];
  bool pcm_bounded;
  bool nearest_history_valid;
  classical_leak_record info[100];
  classical_leak_info out_info;
  opus_int8 analysis_read_pos_bak;
  opus_uint8 analysis_read_subframe_bak;
};

static void classical_leak_reset(classical_leak_state* s);
static void classical_leak_ingest_pcm(classical_leak_state* s, const opus_res* pcm, int frame_size, int channels, int Fs, int lsb_depth);
static void classical_leak_get_info(classical_leak_state* s, classical_leak_info* info_out, int Fs, int len);
struct CeltEncoderInternal {
  opus_uint8 channels, stream_channels, complexity, upsample, start, end;
  bool prefilter_history_valid = false;
  opus_int32 bitrate, midrate_quality_boost_bps;
  bool vbr, constrained_vbr;
  opus_uint8 lsb_depth, loss_rate;
  bool prediction_disabled, stereo_policy_celt;
  opus_uint8 stereo_coherence_Q8;
  opus_uint32 rng;
  opus_uint16 prefilter_period;
  opus_uint8 high_z_tonal_Q7, consec_transient, lastCodedBands;
  bool lowrate_refinement, content_vbr;
  opus_uint8 coarse_rd_succ_lm = 0, coarse_rd_succ_end = 0, coarse_rd_succ_c = 0;
  opus_val32 delayedIntra, prefilter_gain;
  SILKInfo silk_info;
  opus_val32 preemph_memE[2];
  opus_int32 vbr_reservoir, vbr_drift, vbr_offset, vbr_count;
  float vbr_drift_resid;
  opus_val32 overlap_max;
  opus_val16 stereo_saving;
  int intensity, intensity_history;
  celt_glog spec_avg;
  celt_glog signal_bw_retained[signal_bw_retained_bands];
  SignalBwTemporal signal_bw_temporal;
};

struct alignas(8) CeltDecoderInternal {
  opus_int8 channels, stream_channels, downsample, start, end;
  opus_int16 last_pitch_index;
  int loss_duration;
  opus_int16 postfilter_period, postfilter_period_old;
  opus_uint8 last_frame_type, postfilter_tapset, postfilter_tapset_old;
  bool skip_plc;
  opus_uint32 rng;
  opus_val16 postfilter_gain, postfilter_gain_old;
  celt_sig preemph_memD[2];
};
static_assert(sizeof(CeltDecoderInternal) == 40);

[[nodiscard]] constexpr auto bitrate_to_bits(opus_int32 bitrate, opus_int32 sample_rate, opus_int32 frame_size) noexcept -> opus_int32 {
  return bitrate * 6 / (6 * sample_rate / frame_size);
}

[[nodiscard]] constexpr auto bits_to_bitrate_for_frame_rate(opus_int32 bits, int frame_rate) noexcept -> opus_int32 {
  return frame_rate == 16 ? bits * 100 / 6 : frame_rate == 12 ? bits * 100 / 8
                                         : frame_rate == 8    ? bits * 100 / 12
                                                              : bits * frame_rate;
}

[[nodiscard]] constexpr auto bitrate_to_bits_for_frame_rate(opus_int32 bitrate, int frame_rate) noexcept -> opus_int32 {
  return frame_rate == 16 ? bitrate * 6 / 100 : frame_rate == 12 ? bitrate * 8 / 100
                                            : frame_rate == 8    ? bitrate * 12 / 100
                                                                 : bitrate / frame_rate;
}

struct vbr_frame_budget final {
  opus_int32 allocator_bits;
  opus_int32 max_bytes;
};

[[nodiscard]] constexpr auto make_vbr_frame_budget(opus_int32 target_bits, opus_int32 credit_bits) noexcept -> vbr_frame_budget {
  constexpr opus_int32 max_credit_spend_num = 1;
  constexpr opus_int32 max_credit_spend_den = 5;
  const opus_int32 max_spend_bits = target_bits * max_credit_spend_num / max_credit_spend_den;
  const opus_int32 spend_credit_bits = std::clamp(credit_bits, opus_int32{0}, max_spend_bits);
  const opus_int32 max_bytes = std::max<opus_int32>(2, (target_bits + spend_credit_bits) / 8);
  constexpr opus_int32 packet_rounding_credit_bits = 4 * 8;
  const bool useful_credit = spend_credit_bits > packet_rounding_credit_bits && spend_credit_bits >= max_spend_bits / 4;
  const opus_int32 allocator_spend_bits = useful_credit ? spend_credit_bits : 0;
  return {std::min(target_bits + allocator_spend_bits, max_bytes * 8), max_bytes};
}

[[nodiscard]] constexpr auto update_vbr_credit(opus_int32 credit_bits, opus_int32 actual_bytes, opus_int32 target_bits) noexcept -> opus_int32 {
  credit_bits += target_bits - actual_bytes * 8;
  const opus_int32 max_credit_bits = std::max<opus_int32>(target_bits * 25, 1000);
  return std::clamp(credit_bits, -std::max<opus_int32>(target_bits, 8), max_credit_bits);
}

struct funded_lbrr_packet final {
  opus_int32 available_bits = 0;
  opus_int32 physical_bits = 0;
  opus_int32 celt_reserve_bits = 0;
  opus_int32 prefix_bits = 0;
  opus_int32 prefix_frac = 0;
  opus_int32 reserved_bytes = 0;
  opus_int32 silk_bytes = 0;
  bool generate = false;
  bool supplemental = false;
};

[[nodiscard]] constexpr auto update_hybrid_fec_credit(opus_int32 credit, opus_int32 bytes, opus_int32 target) noexcept -> opus_int32 {
  if (credit == opus_int32_min)
    return credit;
  const opus_int64 next = static_cast<opus_int64>(credit) + target - static_cast<opus_int64>(bytes) * 8;
  const opus_int64 ceiling = std::max<opus_int64>(static_cast<opus_int64>(target) * 25, 1000);
  return static_cast<opus_int32>(std::clamp<opus_int64>(next, opus_int32_min, ceiling));
}

static int hybrid_celt_funding_reserve(int LM, int channels, int end, int nominal_bits) noexcept;

static int celt_encode_with_ec(CeltEncoderInternal* st, const opus_res* pcm, int frame_size, unsigned char* compressed, int nbCompressedBytes, ec_enc* enc, bool protect_transients = false, int funded_bytes = 0, int funded_frac = 0, bool caller_limited = false);
static void celt_encoder_reset_state(CeltEncoderInternal* st);
static int celt_decode_with_ec(CeltDecoderInternal* st, const unsigned char* data, int len, opus_res* pcm, int frame_size, ec_dec* dec,
                               opus_int16* pcm16 = nullptr, bool accumulate = false);
static void celt_decoder_reset_state(CeltDecoderInternal* st);
template <typename T>
using numeric_blob_storage_t =
    std::conditional_t<sizeof(T) == 1, std::uint8_t,
                       std::conditional_t<sizeof(T) == 2, std::uint16_t, std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>>>;
template <typename T, std::size_t Characters> consteval auto numeric_blob_array(const char (&blob)[Characters]) {
  using storage_t = numeric_blob_storage_t<T>;
  static_assert(sizeof(storage_t) == sizeof(T));
  std::array<T, (Characters - 1) / (2 * sizeof(T))> values{};
  auto position = std::size_t{};
  for (auto& value : values) {
    auto bits = storage_t{};
    const auto* next = blob + position + sizeof(T) * 2;
    std::from_chars(blob + position, next, bits, 16);
    position += sizeof(T) * 2;
    value = std::bit_cast<T>(bits);
  }
  return values;
}

template <typename T, std::size_t Columns, std::size_t Characters> consteval auto numeric_blob_matrix(const char (&blob)[Characters]) {
  return std::bit_cast<std::array<std::array<T, Columns>, (Characters - 1) / (2 * sizeof(T) * Columns)>>(numeric_blob_array<T>(blob));
}

constexpr std::array<unsigned char, 11> trim_icdf = numeric_blob_array<unsigned char>(R"blob(7E7C776D57291309040200)blob");
constexpr std::array<unsigned char, 4> spread_icdf = numeric_blob_array<unsigned char>(R"blob(19170200)blob");
constexpr std::array<unsigned char, 3> shared_three_step_icdf = numeric_blob_array<unsigned char>(R"blob(020100)blob");
struct hybrid_rate_entry {
  opus_uint16 threshold;
  opus_uint16 rate;
};

struct stereo_intensity_tables {
  std::array<opus_uint8, 21> thresholds;
  std::array<opus_uint8, 21> hysteresis;
};

constexpr std::array<unsigned char, 16> bit_interleave_table =
    numeric_blob_array<unsigned char>(R"blob(00010101020303030203030302030303)blob");
constexpr std::array<unsigned char, 16> bit_deinterleave_table =
    numeric_blob_array<unsigned char>(R"blob(00030C0F30333C3FC0C3CCCFF0F3FCFF)blob");
constexpr std::array<hybrid_rate_entry, 7> hybrid_rate_table{
    {{0, 0}, {12000, 10000}, {16000, 13500}, {20000, 16000}, {24000, 18000}, {32000, 22000}, {64000, 38000}}};
constexpr std::array<hybrid_rate_entry, 7> hybrid_fec_rate_table{
    {{0, 0}, {12000, 11000}, {16000, 15000}, {20000, 18000}, {24000, 21000}, {32000, 28000}, {64000, 50000}}};
constexpr std::array<opus_uint16, 10> fec_thresholds{12000, 1000, 14000, 1000, 16000, 1000, 20000, 1000, 22000, 1000};
constexpr opus_int32 low_rate_tonal_celt_max_bps = 32000;
constexpr opus_int32 low_rate_tonal_celt_boost_bps = 4000;
constexpr opus_val32 low_rate_tonal_celt_min_tone = .45f;
constexpr opus_int32 audio_midrate_celt_quality_boost_min_bps = 22000;
constexpr opus_int32 audio_midrate_celt_quality_boost_max_bps = 28000;
constexpr opus_int32 audio_midrate_celt_quality_boost_bps = 1750;
constexpr std::array<std::array<opus_val16, 3>, 3> comb_filter_tapset_gains =
    numeric_blob_matrix<opus_val16, 3>(R"blob(3E9D00003E5E40003E04C0003EED80003E894000000000003F4CC0003DCD000000000000)blob");
constexpr stereo_intensity_tables stereo_intensity_table{{1, 2, 3, 4, 5, 6, 7, 8, 16, 24, 36, 44, 50, 56, 62, 67, 72, 79, 88, 106, 134},
                                                         {1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 3, 3, 4, 5, 6, 8, 8}};
constexpr std::array<opus_val16, 16> celt_anti_collapse_thresh_by_depth = numeric_blob_array<opus_val16>(
    R"blob(3F0000003EEAC0C73ED744FD3EC5672A3EB504F33EA5FED73E9837F03E8B95C23E8000003E6AC0C73E5744FD3E45672A3E3504F33E25FED73E1837F03E0B95C2)blob");
constexpr std::array<opus_int16, 22> eband5ms =
    numeric_blob_array<opus_int16>(R"blob(000000010002000300040005000600070008000A000C000E001000140018001C002200280030003C004E0064)blob");
constexpr std::array<opus_int16, 21> logN400 =
    numeric_blob_array<opus_int16>(R"blob(000000000000000000000000000000000008000800080008001000100010001500150018001D00220024)blob");
constexpr std::array<opus_int16, 105> cache_index50 = numeric_blob_array<opus_int16>(
    R"blob(FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF000000000000000000290029002900520052007B00A400C800DE000000000000000000000000000000000029002900290029007B007B007B00A400A400F0010A011B012700290029002900290029002900290029007B007B007B007B00F000F000F0010A010A0131013E01480150007B007B007B007B007B007B007B007B00F000F000F000F0013101310131013E013E0157015F0166016C00F000F000F000F000F000F000F000F00131013101310131015701570157015F015F01720178017E0183)blob");
constexpr std::array<unsigned char, 392> cache_bits50 = numeric_blob_array<unsigned char>(
    R"blob(2807070707070707070707070707070707070707070707070707070707070707070707070707070707280F171C1F22242627292A2B2C2D2E2F2F3132333435363737393A3B3C3D3E3F3F4142434445464747281421293035393D40424547494B4C4E50525557595B5C5E60626567696B6C6E70727577797B7C7E80281727333C43494F53575B5E616466696B6F7376797C7E8183878B8E919496999B9FA3A6A9ACAEB1B3231C31414E59636B72787E84888D9195999FA5ABB0B4B9BDC0C7CDD3D8DCE1E5E8EFF5FB15213A4F61707D89949DA6AEB6BDC3C9CFD9E3EBF3FB11233F566A7B8B98A5B1BBC5CED6DEE6EDFA191F374B5B6975808A929AA1A8AEB4B9BEC8D0D7DEE5EBF0F5FF102441596E80909FADB9C4CFD9E2EAF2FA0B294A678097ACBFD1E1F1FF092B4F6E8AA3BACFE3F60C2747637B90A4B6C6D6E4F1FD092C51718EA8C0D6EBFF07315A7FA0BFDCF706335F86AACBEA072F577B9BB8D4ED06346189AED0F005396A97C0E7053B6F9ECAF305376793BBE0053C71A1CEF804417AAFE004437FB6EA)blob");
struct celt_generated_tables {
  std::array<kiss_twiddle_cpx, 480> fft_twiddles;
  std::array<celt_coef, 1800> mdct_trig;
  std::array<celt_coef, 120> window;
  std::array<std::array<celt_coef, 2>, 120> comb_fade;
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
  std::array<std::array<float, 120>, 2> pitch_twiddles;
#endif
};
static celt_generated_tables celt_tables;

static void clt_mdct_forward_c(float* in, float* out, int shift, int stride, float* scratch);
static void clt_mdct_forward_energy_prefix(float*, float*, float*, float*, int);
static void clt_mdct_backward_c(float* in, float* out, float* mirror, int shift, int stride, int live_bins);

[[nodiscard]] static constexpr int ref_opus_packet_get_bandwidth(const unsigned char* data);
[[nodiscard]] static auto celt_maxabs16(const opus_val16* x, int len) noexcept -> opus_val32 {
  if (len <= 0) {
    return 0;
  }
#if defined(OPUSCPP_SIMD_NEON) && FLT_EVAL_METHOD == 0
  if (len >= 16) {
    constexpr opus_uint32 signless = 0x7fffffff, infinity = 0x7f800000;
    constexpr opus_uint32 subnormal_limit = 0x007fffff;
    const auto mask = vdupq_n_u32(signless);
    const auto one = vdupq_n_u32(1);
    auto largest = vdupq_n_u32(0);
    auto smallest_nonzero_minus_one = vdupq_n_u32(0xffffffff);
    int i = 0;
    for (; i + 3 < len; i += 4) {
      const auto bits = vandq_u32(vreinterpretq_u32_f32(vld1q_f32(x + i)), mask);
      largest = vmaxq_u32(largest, bits);
      smallest_nonzero_minus_one = vminq_u32(smallest_nonzero_minus_one, vsubq_u32(bits, one));
    }
    auto maximum = vmaxvq_u32(largest);
    auto minimum_nonzero_minus_one = vminvq_u32(smallest_nonzero_minus_one);
    for (; i < len; ++i) {
      const auto bits = std::bit_cast<opus_uint32>(x[i]) & signless;
      maximum = std::max(maximum, bits);
      minimum_nonzero_minus_one = std::min(minimum_nonzero_minus_one, bits - 1);
    }
    if (maximum <= infinity && minimum_nonzero_minus_one >= subnormal_limit)
      return maximum == 0 ? -x[0] : std::bit_cast<float>(maximum);
  }
#endif

  auto mn = x[0];
  auto mx = x[0];
  for (int index = 1; index < len; ++index) {
    const auto sample = x[index];
    mn = std::min(mn, sample);
    mx = std::max(mx, sample);
  }
  return mx > -mn ? mx : -mn;
}

[[nodiscard]] static constexpr auto celt_atan_norm(float x) noexcept -> float {
  const float x_sq = x * x;
  return 0.636619772367581f * (x + x * x_sq *
                                       (-3.3331659436225891113281250000e-01f +
                                        x_sq * (1.99627041816711425781250000000e-01f +
                                                x_sq * (-1.3976582884788513183593750000e-01f +
                                                        x_sq * (9.79423448443412780761718750000e-02f +
                                                                x_sq * (-5.7773590087890625000000000000e-02f +
                                                                        x_sq * (2.30401363223791122436523437500e-02f +
                                                                                x_sq * (-4.3554059229791164398193359375e-03f))))))));
}

[[nodiscard]] constexpr auto align(int value) noexcept -> int {
  constexpr auto alignment = static_cast<int>(std::max({alignof(void*), alignof(opus_int64), alignof(opus_val32)}));
  return ((value + alignment - 1) / alignment) * alignment;
}

static opus_int32 write_packet_frames(const unsigned char* packet, std::span<const opus_int16> frame_lengths, unsigned char* data, opus_int32 maxlen, int pad) noexcept {
  const int count = static_cast<int>(frame_lengths.size());
  if (count < 1 || count > 48) {
    return OPUS_BAD_ARG;
  }
  const bool vbr = std::ranges::count(frame_lengths, frame_lengths.front()) != count;
  opus_int32 payload_size = frame_lengths.back();
  opus_int32 size_bytes = 0;
  for (const auto length : frame_lengths.first(frame_lengths.size() - 1)) {
    payload_size += length;
    size_bytes += vbr ? 1 + (length >= 252) : 0;
  }
  const int code = count > 2 || (pad && maxlen != payload_size + 1 + size_bytes) ? 3 : count - 1 + vbr;
  const opus_int32 total_size = payload_size + size_bytes + (code == 3 ? 2 : 1);
  if (total_size > maxlen) {
    return -2;
  }
  const int padding = pad ? maxlen - total_size : 0;
  auto* ptr = data + (total_size - payload_size) + (padding + 254) / 255;
  for (const auto* frame = packet; const auto length : frame_lengths) {
    move_n_items(frame + 1, static_cast<std::size_t>(length), ptr);
    ptr += length;
    frame += length + 1;
  }
  if (pad) {
    zero_n_items(ptr, static_cast<std::size_t>(data + maxlen - ptr));
  }
  ptr = data;
  *ptr++ = static_cast<unsigned char>((packet[0] & 0xFC) | code);
  if (code == 3) {
    *ptr++ = static_cast<unsigned char>(count | (vbr ? 0x80 : 0) | (padding > 0 ? 0x40 : 0));
    for (int remaining = padding; remaining > 255; remaining -= 255) {
      *ptr++ = 255;
    }
    if (padding > 0) {
      *ptr++ = static_cast<unsigned char>((padding - 1) % 255);
    }
  }
  for (const auto length : frame_lengths.first(vbr ? frame_lengths.size() - 1 : 0)) {
    const int low = length < 252 ? length : 252 + (length & 0x3);
    *ptr++ = static_cast<unsigned char>(low);
    if (length >= 252) {
      *ptr++ = static_cast<unsigned char>((length - low) >> 2);
    }
  }
  return pad ? maxlen : total_size;
}

static int ref_opus_packet_get_samples_per_frame(const unsigned char* data, opus_int32 Fs) {
  const int frame_shift = (data[0] >> 3) & 0x3;
  const int quarter_centiseconds = (data[0] & 0x80)           ? 1 << frame_shift
                                   : (data[0] & 0x60) == 0x60 ? 4 << (frame_shift & 1)
                                   : frame_shift == 3         ? 24
                                                              : 4 << frame_shift;
  return static_cast<int>(static_cast<opus_int64>(Fs) * quarter_centiseconds / 400);
}

[[nodiscard]] static int packet_frame_count(const unsigned char* data, opus_int32 len) noexcept {
  const int code = data[0] & 3;
  return code != 3 ? 1 + (code != 0) : len < 2 ? -4
                                               : data[1] & 0x3F;
}

static int ref_opus_packet_parse_impl(const unsigned char* data, opus_int32 len, std::span<opus_int16, 48> sizes, int& payload_offset) {
  const unsigned char* data0 = data;
  const int code = data[0] & 3;
  const int count = packet_frame_count(data, len);
  if (count <= 0 || (code == 3 && ref_opus_packet_get_samples_per_frame(data, 48000) * static_cast<opus_int32>(count) > 5760)) {
    return -4;
  }
  ++data;
  const bool vbr = code == 2 || (code == 3 && (*data & 0x80) != 0);
  len -= code == 3 ? 2 : 1;
  for (int p = code == 3 && (*data++ & 0x40) ? 255 : 0; p == 255;) {
    if (len <= 0) {
      return -4;
    }
    p = *data++;
    len -= 1 + (p == 255 ? 254 : p);
  }
  opus_int32 last_size = len;
  if (vbr) {
    for (int i = 0; i < count - 1; ++i) {
      const int bytes = 1 + (last_size > 0 && data[0] >= 252);
      if (bytes > last_size) {
        return -4;
      }
      sizes[i] = static_cast<opus_int16>(data[0] + (bytes == 2 ? 4 * data[1] : 0));
      data += bytes;
      last_size -= bytes + sizes[i];
    }
  } else {
    last_size = len / count;
    if (last_size * count != len) {
      return -4;
    }
    std::fill_n(sizes.data(), static_cast<std::size_t>(count - 1), static_cast<opus_int16>(last_size));
  }
  if (last_size < 0 || last_size > 1275) {
    return -4;
  }
  sizes[count - 1] = static_cast<opus_int16>(last_size);
  payload_offset = static_cast<int>(data - data0);
  return count;
}

struct silk_EncControlStruct {
  opus_int32 nChannelsAPI, nChannelsInternal, API_sampleRate, maxInternalSampleRate, minInternalSampleRate, desiredInternalSampleRate,
      bitRate, internalSampleRate;
  int payloadSize_ms, packetLossPercentage, complexity, useInBandFEC, LBRR_coded, useCBR, maxBits, toMono, opusCanSwitch,
      allowBandwidthSwitch, inWBmodeWithoutVariableLP, stereoWidth_Q14, switchReady, signalType, offset, preserveStereo, packet_cbr;
};

struct silk_DecControlStruct {
  opus_int32 nChannelsInternal, nChannelsAPI, internalSampleRate, API_sampleRate;
  int payloadSize_ms;
};

struct silk_encoder;
struct silk_decoder;
[[nodiscard]] constexpr auto silk_encoder_get_size(int channels) noexcept -> int;
[[nodiscard]] constexpr auto silk_decoder_get_size() noexcept -> int;
static void silk_ResetDecoder(silk_decoder* decoder);
static int silk_Decode(silk_decoder* psDec, silk_DecControlStruct* decControl, int lostFlag, int newPacketFlag, ec_dec* psRangeDec, opus_res* samplesOut, opus_int32* nSamplesOut);
static void silk_Encode(silk_encoder* psEnc, silk_EncControlStruct* encControl, const opus_res* samplesIn, int nSamplesIn, ec_enc* psRangeEnc, opus_int32* nBytesOut, const int prefillFlag, funded_lbrr_packet* funding = nullptr);
[[nodiscard]] inline auto float2int(float x) noexcept -> opus_int32 {
  return static_cast<opus_int32>(std::lrint(x));
}

[[nodiscard]] static inline auto pcm_float2int(float x) noexcept -> opus_int32 {
  if constexpr (std::numeric_limits<float>::is_iec559 && sizeof(float) == sizeof(opus_int32)) {
    const float y = x + 12582912.0f;
    return std::bit_cast<opus_int32>(y) - 0x4B400000;
  }
  return float2int(x);
}

[[nodiscard]] static inline auto zero_tiny_float_mem(float value) noexcept -> float {
  return std::fabs(value) < 1e-15f ? 0.0f : value;
}

[[nodiscard]] static inline auto signal_to_float_pcm(float value) noexcept -> float {
  constexpr auto tiny_output_as_signal = 32768.0f * 1e-20f;
  return std::fabs(value) < tiny_output_as_signal ? 0.0f : (1.0f / 32768.0f) * value;
}

[[nodiscard]] static inline auto
normalized_pcm16(float x) noexcept -> opus_int16 {
  return static_cast<opus_int16>(pcm_float2int(std::clamp(x * 32768.f, -32768.f, 32767.f)));
}

static void celt_float2int16_c(const float* in, opus_int16* out, std::size_t count) {
  for (std::size_t i = 0; i < count; ++i) {
    out[i] = normalized_pcm16(in[i]);
  }
}

struct silk_resampler_state_struct {
  opus_int32 sIIR[6];
  opus_int32 invRatio_Q16;
  union {
    opus_int32 i32[36];
    opus_int16 i16[36];
  } sFIR;
  opus_int16 delayBuf[48];
  opus_int16 resampler_function, FIR_Order, Fs_in_kHz, Fs_out_kHz, inputDelay;
  const opus_int16* Coefs;
};

[[nodiscard]] static auto silk_CLZ32(opus_int32 value) noexcept -> opus_int32 {
  return std::countl_zero(std::bit_cast<opus_uint32>(value));
}

static void silk_resampler_init(silk_resampler_state_struct* S, opus_int32 Fs_Hz_in, opus_int32 Fs_Hz_out, int forEnc);
static void silk_resampler(silk_resampler_state_struct* S, opus_int16 out[], const opus_int16 in[], opus_int32 inLen);
static int silk_sigm_Q15(int in_Q5);
static void silk_decode_pitch(opus_int16 lagIndex, opus_uint8 contourIndex, int pitch_lags[], const int Fs_kHz, const int nb_subfr);
static void silk_LPC_fit(opus_int32* a_QIN, int d);
template <std::totally_ordered T, bool Increasing> static inline void silk_insertion_sort_top_k(T* a, int* idx, const int L, const int K);
static void silk_NLSF_VQ_weights_laroia(opus_int16* pNLSFW_Q_OUT, const opus_int16* pNLSF_Q15, const int D);
static auto silk_CLZ_FRAC(opus_int32 value, opus_int32* lz, opus_int32* frac_Q7) noexcept -> void {
  const opus_int32 leading_zeros = silk_CLZ32(value);
  *lz = leading_zeros;
  const auto normalized = std::bit_cast<opus_uint32>(value) << (leading_zeros & 31);
  *frac_Q7 = static_cast<opus_int32>((normalized >> 24) & 0x7fU);
}

[[nodiscard]] static inline auto silk_varq_shift(opus_int32 value, int lshift) noexcept -> opus_int32 {
  return lshift <= 0 ? saturating_left_shift(value, -lshift) : lshift < 32 ? value >> lshift
                                                                           : 0;
}

[[nodiscard]] static auto silk_SQRT_APPROX(opus_int32 x) noexcept -> opus_int32 {
  if (x <= 0) {
    return 0;
  }
  opus_int32 lz = 0, frac_Q7 = 0;
  silk_CLZ_FRAC(x, &lz, &frac_Q7);
  opus_int32 y = (lz & 1) ? 32768 : 46214;
  y >>= (lz >> 1);
  return silk_mla_wb(y, y, silk_mul_i16_shift<0>(213, frac_Q7));
}

[[nodiscard]] static auto silk_DIV32_varQ(const opus_int32 a32, const opus_int32 b32, const int Qres) noexcept -> opus_int32 {
  const auto a_headroom = silk_CLZ32(a32 > 0 ? a32 : wrap_subtract(0, a32)) - 1;
  const auto b_headroom = silk_CLZ32(b32 > 0 ? b32 : wrap_subtract(0, b32)) - 1;
  auto normalized_a = wrap_shift_left(a32, a_headroom);
  const auto normalized_b = wrap_shift_left(b32, b_headroom);
  const auto inverse_b = (0x7FFFFFFF >> 2) / (normalized_b >> 16);
  auto result = silk_mul_wb(normalized_a, inverse_b);
  normalized_a = wrap_subtract(normalized_a, wrap_shift_left(silk_mul_high(normalized_b, result), 3));
  result = silk_mla_wb(result, normalized_a, inverse_b);
  return silk_varq_shift(result, 29 + a_headroom - b_headroom - Qres);
}

[[nodiscard]] static auto silk_INVERSE32_varQ(const opus_int32 b32, const int Qres) noexcept -> opus_int32 {
  const auto b_headroom = silk_CLZ32(b32 > 0 ? b32 : wrap_subtract(0, b32)) - 1;
  const auto normalized_b = wrap_shift_left(b32, b_headroom);
  const auto inverse_b = (0x7FFFFFFF >> 2) / (normalized_b >> 16);
  auto result = wrap_shift_left(inverse_b, 16);
  const auto error_Q32 = wrap_shift_left(wrap_subtract(1 << 29, silk_mul_wb(normalized_b, inverse_b)), 3);
  result = wrap_add(result, static_cast<opus_int32>((static_cast<opus_int64>(error_Q32) * inverse_b) >> 16));
  return silk_varq_shift(result, 61 - b_headroom - Qres);
}

template <int History, int Lpc>
struct silk_nsq_storage {
  opus_int16 xq[History];
  opus_int32 sLTP_shp_Q14[History], sLPC_Q14[Lpc], sAR2_Q14[24], sLF_AR_shp_Q14, sDiff_shp_Q14;
  int lagPrev;
  opus_int32 prev_gain_Q16;
};
using silk_nsq_state_storage = silk_nsq_storage<640, 96>;
struct silk_nsq_state : silk_nsq_state_storage {
  int sLTP_buf_idx, sLTP_shp_buf_idx;
  opus_int32 rand_seed;
};
using silk_nsq_history = silk_nsq_storage<320, 16>;
static_assert(sizeof(silk_nsq_history) == 2096);
static_assert(sizeof(silk_nsq_history) - offsetof(silk_nsq_history, sAR2_Q14) == sizeof(silk_nsq_state_storage) - offsetof(silk_nsq_state_storage, sAR2_Q14));

template <int TH, int TL, int SH, int SL, class Target = silk_nsq_storage<TH, TL>, class Source = silk_nsq_storage<SH, SL>>
static void silk_nsq_transfer(silk_nsq_storage<TH, TL>& target, const silk_nsq_storage<SH, SL>& source, bool keep_ar = true) noexcept {
  const std::size_t skip = keep_ar ? 0 : sizeof(target.sAR2_Q14);
  copy_n_items(source.xq, 320, target.xq);
  copy_n_items(source.sLTP_shp_Q14, 320, target.sLTP_shp_Q14);
  copy_n_items(source.sLPC_Q14, 16, target.sLPC_Q14);
  std::memcpy(reinterpret_cast<std::byte*>(&target) + offsetof(Target, sAR2_Q14) + skip,
              reinterpret_cast<const std::byte*>(&source) + offsetof(Source, sAR2_Q14) + skip,
              sizeof(Target) - offsetof(Target, sAR2_Q14) - skip);
}

struct silk_VAD_state {
  std::array<opus_int32, 2> AnaState, AnaState1, AnaState2;
  std::array<opus_int32, 4> XnrgSubfr, NrgRatioSmth_Q8;
  opus_int16 HPstate;
  std::array<opus_int32, 4> NL, inv_NL;
  opus_int32 counter;
};

struct silk_LP_state {
  std::array<opus_int32, 2> In_LP_State;
  opus_int32 transition_frame_no;
  int mode;
  opus_int32 saved_fs_kHz;
};

struct silk_NLSF_CB_struct {
  const opus_int16 order, quantStepSize_Q16, invQuantStepSize_Q6;
  const opus_uint8* CB1_NLSF_Q8;
  const opus_int16* CB1_Wght_Q9;
  const opus_uint8 *CB1_iCDF, *pred_Q8, *ec_sel, *ec_iCDF, *ec_Rates_Q5;
  const opus_int16* deltaMin_Q15;
};
using silk_stereo_pred_indices = std::array<std::array<opus_int8, 3>, 2>;

struct stereo_enc_state {
  std::array<opus_int16, 2> pred_prev_Q13, sMid, sSide;
  std::array<opus_int32, 4> mid_side_amp_Q0;
  opus_int16 smth_width_Q14, width_prev_Q14, silent_side_len;
  std::array<silk_stereo_pred_indices, 3> predIx;
  std::array<opus_uint8, 3> mid_only_flags;
};

struct stereo_dec_state {
  std::array<opus_int16, 2> pred_prev_Q13, sMid, sSide;
};

struct SideInfoIndices {
  opus_int16 lagIndex;
  opus_int8 GainsIndices[4];
  opus_uint8 LTPIndex[4];
  opus_int8 NLSFIndices[16 + 1];
  opus_uint8 contourIndex, signalType, quantOffsetType, NLSFInterpCoef_Q2, PERIndex, LTP_scaleIndex, Seed;
};

struct silk_sealed_packet {
  opus_uint8 vad_code;
  std::array<SideInfoIndices, 3> indices;
  std::array<std::array<opus_int8, (5 * 4) * 16>, 3> pulses;
  opus_uint32 range;
  int bits;
};

static_assert(sizeof(silk_sealed_packet) <= sizeof(silk_nsq_history));

struct silk_lbrr_channel_state {
  std::array<SideInfoIndices, 3> indices;
  std::array<std::array<opus_int8, (5 * 4) * 16>, 3> pulses;
  opus_uint8 flags;
  opus_int8 previous_gain_index;
  union {
    silk_nsq_history nsq;
    silk_sealed_packet sealed;
  };
  int enabled, gain_increase;
};

struct silk_lbrr_state {
  std::array<silk_lbrr_channel_state, celt_max_channels> channels;
  opus_int32 average_bits;
  int frames_per_packet, channels_in_packet;
};

struct silk_encoder_state {
  opus_int32 variable_HP_smth1_Q15;
  silk_LP_state sLP;
  silk_VAD_state sVAD;
  silk_nsq_history sNSQ;
  std::array<opus_int16, 16> prev_NLSFq_Q15;
  int speech_activity_Q8;
  opus_int8 prevSignalType;
  int prevLag;
  opus_int32 API_fs_Hz;
  int fs_kHz, nb_subfr, frame_length, subfr_length, ltp_mem_length, la_shape, shapeWinLength;
  opus_int32 TargetRate_bps;
  opus_uint32 frameCounter;
  int Complexity, nStatesDelayedDecision, shapingLPCOrder, predictLPCOrder, pitchEstimationComplexity, pitchEstimationLPCOrder;
  opus_int32 pitchEstimationThreshold_Q16, sum_log_gain_Q7;
  int NLSF_MSVQ_Survivors, warping_Q16;
  const silk_NLSF_CB_struct* psNLSF_CB;
  std::array<int, 4> input_quality_bands_Q15;
  int input_tilt_Q15, SNR_dB_Q7;
  std::array<opus_int8, 3> VAD_flags;
  SideInfoIndices indices;
  int nFramesPerPacket, nFramesEncoded;
  opus_int8 first_frame_after_reset, useCBR, prefillFlag, nChannelsInternal, ec_prevSignalType, dtx_omitted;
  opus_int16 ec_prevLagIndex;
  silk_resampler_state_struct resampler_state;
};

struct silk_PLC_struct {
  opus_int32 pitchL_Q8, rand_seed, conc_energy, prevGain_Q16[2];
  std::array<opus_uint16, 4> pitch_history;
  opus_int16 LTPCoef_Q14, prevLPC_Q12[16];
  opus_int16 randScale_Q14, prevLTP_scale_Q14;
  opus_uint8 pitch_history_index, last_frame_lost, nb_subfr, subfr_length;
  int conc_energy_shift;
};

struct silk_CNG_struct {
  opus_uint16 CNG_exc_low[256];
  opus_int8 CNG_exc_high[256];
  opus_int32 CNG_synth_state[16], CNG_smth_Gain_Q16, rand_seed;
  opus_int16 CNG_smth_NLSF_Q15[16];
};

struct silk_symbol_state {
  const silk_NLSF_CB_struct* psNLSF_CB;
  SideInfoIndices indices;
  opus_int16 ec_prevLagIndex;
  opus_uint16 frame_length;
  opus_uint8 fs_kHz, nb_subfr, ec_prevSignalType;
  opus_int8 VAD_flags[3];
};

struct silk_decoder_state : silk_symbol_state {
  opus_int32 prev_gain_Q16;
  opus_uint16 exc_low[((5 * 4) * 16)];
  opus_int8 exc_high[((5 * 4) * 16)];
  opus_int32 sLPC_Q14_buf[16];
  opus_int16 outBuf[((5 * 4) * 16)], prevNLSF_Q15[16];
  int nFramesDecoded, nFramesPerPacket, lossCnt;
  opus_uint16 lagPrev, ltp_mem_length;
  opus_uint8 subfr_length, LPC_order, first_frame_after_reset, prevSignalType, LBRR_flags;
  opus_int8 LastGainIndex;
  silk_PLC_struct sPLC;
  silk_CNG_struct* sCNG;
  silk_resampler_state_struct resampler_state;
};

struct silk_decoder {
  silk_decoder_state* channel_state;
  silk_decoder_state* side_channel_state;
  stereo_dec_state sStereo;
  int nChannelsInternal, prev_decode_only_middle;
};

[[nodiscard]] static inline auto silk_read_excitation(opus_uint16 low, opus_int8 high) noexcept -> opus_int32 {
  return (high * 65536 + low) * 64;
}

static void silk_CNG_Reset(silk_decoder_state* psDec) {
  if (psDec->sCNG == nullptr) {
    return;
  }
  auto* psCNG = psDec->sCNG;
  const int NLSF_step_Q15 = 0x7FFF / (psDec->LPC_order + 1);
  int NLSF_acc_Q15 = 0;
  for (int i = 0; i < psDec->LPC_order; i++) {
    NLSF_acc_Q15 += NLSF_step_Q15;
    psCNG->CNG_smth_NLSF_Q15[i] = NLSF_acc_Q15;
  }
  psCNG->CNG_smth_Gain_Q16 = 0;
  psCNG->rand_seed = 3176576;
}

struct silk_decoder_control {
  int pitchL[4];
  int LTP_scale_Q14;
  opus_int32 Gains_Q16[4];
  opus_int16 PredCoef_Q12[2][16], LTPCoef_Q14[5 * 4];
};

struct OpusDecoder {
  opus_int32 Fs;
  opus_uint8 channels, stream_channels, prev_redundancy;
  opus_int16 mode, prev_mode, bandwidth;
  int frame_size, last_packet_duration;
  opus_uint32 rangeFinal;
};
static_assert(std::is_standard_layout_v<OpusDecoder>);
static_assert(sizeof(OpusDecoder) <= 80);
[[nodiscard]] static inline auto decoder_silk_state(OpusDecoder* st) noexcept -> silk_decoder* {
  return offset_ptr<silk_decoder>(st, align(sizeof(OpusDecoder)));
}

[[nodiscard]] static inline auto decoder_celt_state(OpusDecoder* st) noexcept -> CeltDecoderInternal* {
  return offset_ptr<CeltDecoderInternal>(st, align(sizeof(OpusDecoder)) + align(silk_decoder_get_size()));
}

static void smooth_fade(const opus_res* in1, const opus_res* in2, opus_res* out, int overlap, int channels, opus_int32 Fs) {
  const int inc = 48000 / Fs;
  for (int i = 0; i < overlap; ++i) {
    opus_val16 w = celt_tables.window[i * inc];
    w *= w;
    for (int c = 0; c < channels; ++c) {
      const int sample = i * channels + c;
      out[sample] = (1.0f - w) * in1[sample] + w * in2[sample];
    }
  }
}

static int opus_decode_frame_slice(OpusDecoder* st, const unsigned char* data, opus_int32 len, opus_res* pcm, int frame_size, int decode_fec) {
  ec_dec dec;
  int celt_ret = 0;
  int redundancy = 0, redundancy_bytes = 0, celt_to_silk = 0;
  opus_uint32 redundant_rng = 0;
  auto* silk_dec = decoder_silk_state(st);
  auto* celt_dec = decoder_celt_state(st);
  const int F20 = st->Fs / 50;
  const int F10 = F20 >> 1;
  const int F5 = F10 >> 1;
  const int F2_5 = F5 >> 1;
  if (frame_size < F2_5) {
    return -2;
  }
  const int mode = data != nullptr ? st->mode : st->prev_redundancy ? opus_mode_celt_only
                                                                    : st->prev_mode;
  if (data != nullptr) {
    frame_size = st->frame_size;
    ec_dec_init(&dec, const_cast<unsigned char*>(data), len);
  } else if (frame_size < F20) {
    if (frame_size > F10) {
      frame_size = F10;
    } else if (mode != opus_mode_silk_only && frame_size > F5 && frame_size < F10)
      frame_size = F5;
  }
  std::array<opus_res, celt_max_frame_samples> auxiliary_storage;
  if (mode != opus_mode_celt_only) {
    const bool pcm_too_small = frame_size < F10;
    auto* pcm_ptr = pcm_too_small ? auxiliary_storage.data() : pcm;
    if (st->prev_mode == opus_mode_celt_only) {
      silk_ResetDecoder(silk_dec);
    }
    const auto* const prior_silk_channel = silk_dec->channel_state;
    const bool use_prior_silk_geometry = data == nullptr && prior_silk_channel != nullptr &&
                                         (silk_dec->nChannelsInternal == 1 || silk_dec->nChannelsInternal == 2) &&
                                         (prior_silk_channel->fs_kHz == 8 || prior_silk_channel->fs_kHz == 12 || prior_silk_channel->fs_kHz == 16);
    const int internal_channels = use_prior_silk_geometry ? silk_dec->nChannelsInternal : st->stream_channels;
    const int internal_sample_rate = use_prior_silk_geometry
                                         ? 1000 * prior_silk_channel->fs_kHz
                                     : mode == opus_mode_silk_only ? st->bandwidth == 1101   ? 8000
                                                                     : st->bandwidth == 1102 ? 12000
                                                                                             : 16000
                                                                   : 16000;
    silk_DecControlStruct dec_control{internal_channels, st->channels, internal_sample_rate,
                                      st->Fs, std::max(10, 1000 * frame_size / st->Fs)};
    const int lost_flag = data == nullptr ? 1 : 2 * !!decode_fec;
    for (opus_int32 decoded_samples = 0, silk_frame_size = 0; decoded_samples < frame_size; decoded_samples += silk_frame_size) {
      if (silk_Decode(silk_dec, &dec_control, lost_flag, decoded_samples == 0, &dec, pcm_ptr, &silk_frame_size) != 0) {
        if (!lost_flag) {
          return -3;
        }
        silk_frame_size = frame_size - decoded_samples;
        zero_n_items(pcm_ptr, static_cast<std::size_t>(silk_frame_size * st->channels));
      }
      pcm_ptr += silk_frame_size * st->channels;
    }
    if (pcm_too_small) {
      copy_n_items(auxiliary_storage.data(), static_cast<std::size_t>(frame_size * st->channels), pcm);
    }
  }
  if (!decode_fec && mode != opus_mode_celt_only && data != nullptr && ec_tell(&dec) + 17 + 20 * (mode == opus_mode_hybrid) <= 8 * len) {
    if (mode == opus_mode_hybrid) {
      redundancy = ec_dec_bit_logp(&dec, 12);
    } else
      redundancy = 1;
    if (redundancy) {
      celt_to_silk = ec_dec_bit_logp(&dec, 1);
      redundancy_bytes = mode == opus_mode_hybrid ? static_cast<opus_int32>(ec_dec_uint(&dec, 256)) + 2 : len - ((ec_tell(&dec) + 7) >> 3);
      len -= redundancy_bytes;
      if (len * 8 < ec_tell(&dec)) {
        len = 0;
        redundancy_bytes = 0;
        redundancy = 0;
      }
      dec.storage -= redundancy_bytes;
    }
  }
  const int start_band = mode != opus_mode_celt_only ? 17 : 0;
  const bool decode_transition = data != nullptr && !redundancy && st->prev_mode > 0 &&
                                 (mode == opus_mode_celt_only ? st->prev_mode != opus_mode_celt_only && !st->prev_redundancy
                                                              : st->prev_mode == opus_mode_celt_only);
  if (decode_transition) {
    opus_decode_frame_slice(st, nullptr, 0, auxiliary_storage.data(), std::min(F5, frame_size), 0);
  }
  if (data != nullptr) {
    celt_dec->end = bandwidth_to_endband(st->bandwidth);
  }
  celt_dec->stream_channels = st->stream_channels;
  auto* redundant_audio = auxiliary_storage.data();
  if (redundancy && celt_to_silk) {
    celt_dec->start = 0;
    celt_decode_with_ec(celt_dec, data + len, redundancy_bytes, redundant_audio, F5, nullptr);
    redundant_rng = celt_dec->rng;
  }
  celt_dec->start = start_band;
  if (mode != opus_mode_silk_only) {
    int celt_frame_size = std::min(F20, frame_size);
    if (mode != st->prev_mode && st->prev_mode > 0 && !st->prev_redundancy) {
      celt_decoder_reset_state(celt_dec);
    }
    celt_ret = celt_decode_with_ec(celt_dec, decode_fec ? nullptr : data, len, pcm, celt_frame_size, &dec, nullptr, mode != opus_mode_celt_only);
    st->rangeFinal = celt_dec->rng;
  } else {
    constexpr unsigned char silence[2] = {0xFF, 0xFF};
    if (st->prev_mode == opus_mode_hybrid && !(redundancy && celt_to_silk && st->prev_redundancy)) {
      celt_dec->start = 0;
      celt_decode_with_ec(celt_dec, silence, 2, pcm, F2_5, nullptr, nullptr, true);
    }
    st->rangeFinal = data != nullptr ? dec.rng : 0;
  }
  if (redundancy && !celt_to_silk) {
    celt_decoder_reset_state(celt_dec);
    celt_dec->start = 0;
    celt_decode_with_ec(celt_dec, data + len, redundancy_bytes, redundant_audio, F5, nullptr);
    redundant_rng = celt_dec->rng;
    smooth_fade(pcm + st->channels * (frame_size - F2_5), redundant_audio + st->channels * F2_5, pcm + st->channels * (frame_size - F2_5),
                F2_5, st->channels, st->Fs);
  }
  if ((redundancy && celt_to_silk && (st->prev_mode != opus_mode_silk_only || st->prev_redundancy)) ||
      (decode_transition && frame_size >= F5)) {
    copy_n_items(auxiliary_storage.data(), static_cast<std::size_t>(st->channels * F2_5), pcm);
    smooth_fade(auxiliary_storage.data() + st->channels * F2_5, pcm + st->channels * F2_5, pcm + st->channels * F2_5, F2_5, st->channels, st->Fs);
  } else if (decode_transition) {
    smooth_fade(auxiliary_storage.data(), pcm, pcm, F2_5, st->channels, st->Fs);
  }
  if (len <= 1) {
    st->rangeFinal = 0;
  } else {
    st->rangeFinal ^= redundant_rng;
  }
  st->prev_mode = mode;
  st->prev_redundancy = redundancy && !celt_to_silk;
  return celt_ret < 0 ? celt_ret : frame_size;
}

static int opus_conceal_frames(OpusDecoder* st, opus_res* pcm, int frame_size) {
  if (!st->prev_redundancy && st->prev_mode == 0) {
    zero_n_items(pcm, static_cast<std::size_t>(frame_size * st->channels));
    return frame_size;
  }
  const int F20 = st->Fs / 50;
  for (int decoded = 0; decoded < frame_size;) {
    const int ret = opus_decode_frame_slice(st, nullptr, 0, pcm + decoded * st->channels, std::min({frame_size - decoded, st->frame_size, F20}), 0);
    if (ret < 0) {
      return ret;
    }
    decoded += ret;
  }
  return frame_size;
}

constexpr int opus_decode_fast_unavailable = -1000000;
static int decode_native(OpusDecoder* st, const unsigned char* data, opus_int32 len, opus_res* pcm, int frame_size, int decode_fec, opus_int16* pcm16 = nullptr) {
  if ((decode_fec || len <= 0 || data == nullptr) && (frame_size % (st->Fs / 400) != 0 || frame_size > opus_max_frame_samples_48k)) {
    return -1;
  }
  const unsigned char toc = data != nullptr && len > 0 ? data[0] : 0;
  const bool packet_celt = (toc & 0x80) != 0;
  bool direct = !decode_fec && len > 1 && packet_celt && st->Fs == 48000 &&
                !(st->prev_mode > 0 && st->prev_mode != opus_mode_celt_only && !st->prev_redundancy);
  if (pcm16 != nullptr && !direct) {
    return opus_decode_fast_unavailable;
  }
  const auto conceal_packet = [&](int samples) {
    const int ret = opus_conceal_frames(st, pcm, samples);
    if (ret >= 0) {
      st->last_packet_duration = ret;
    }
    return ret;
  };
  if (len == 0 || data == nullptr) {
    return conceal_packet(frame_size);
  } else if (len < 0) {
    return -1;
  }
  const int packet_mode = packet_celt ? opus_mode_celt_only : (toc & 0x60) == 0x60 ? opus_mode_hybrid
                                                                                   : opus_mode_silk_only;
  const int packet_bandwidth = ref_opus_packet_get_bandwidth(&toc);
  const int packet_frame_size = ref_opus_packet_get_samples_per_frame(&toc, st->Fs);
  const int packet_stream_channels = (toc & 0x4) != 0 ? 2 : 1;
  std::array<opus_int16, 48> frame_lengths;
  int payload_offset;
  const int frame_count = ref_opus_packet_parse_impl(data, len, frame_lengths, payload_offset);
  if (frame_count < 0) {
    return frame_count;
  }
  data += payload_offset;
  if (decode_fec) {
    if (frame_size < packet_frame_size || packet_mode == opus_mode_celt_only || st->mode == opus_mode_celt_only) {
      return conceal_packet(frame_size);
    }
    if (frame_size - packet_frame_size != 0) {
      const int ret = conceal_packet(frame_size - packet_frame_size);
      if (ret < 0) {
        return ret;
      }
    }
  } else {
    if (frame_count * packet_frame_size > frame_size) {
      return -2;
    }
    direct = direct && std::all_of(frame_lengths.begin(), frame_lengths.begin() + frame_count, [](opus_int16 length) {
               return length > 1;
             });
    if (pcm16 != nullptr && !direct) {
      return opus_decode_fast_unavailable;
    }
  }
  st->mode = packet_mode;
  st->bandwidth = packet_bandwidth;
  st->frame_size = packet_frame_size;
  st->stream_channels = packet_stream_channels;
  auto* celt_dec = decoder_celt_state(st);
  if (direct) {
    celt_dec->end = bandwidth_to_endband(packet_bandwidth);
    celt_dec->stream_channels = packet_stream_channels;
    celt_dec->start = 0;
  }
  int nb_samples = decode_fec ? frame_size - packet_frame_size : 0;
  for (int i = 0; i < (decode_fec ? 1 : frame_count); i++) {
    const int sample_offset = nb_samples * st->channels;
    const int ret = direct                  ? celt_decode_with_ec(celt_dec, data, frame_lengths[i], pcm != nullptr ? pcm + sample_offset : nullptr, packet_frame_size,
                                                                  nullptr, pcm16 != nullptr ? pcm16 + sample_offset : nullptr)
                    : frame_lengths[i] <= 1 ? opus_conceal_frames(st, pcm + sample_offset, packet_frame_size)
                                            : opus_decode_frame_slice(st, data, frame_lengths[i], pcm + sample_offset, frame_size - nb_samples, decode_fec);
    if (ret < 0) {
      return ret;
    }
    if (direct) {
      st->rangeFinal = celt_dec->rng;
    }
    data += frame_lengths[i];
    nb_samples += ret;
  }
  if (direct) {
    st->prev_mode = opus_mode_celt_only;
    st->prev_redundancy = 0;
  }
  st->last_packet_duration = nb_samples;
  return nb_samples;
}

template <std::size_t Capacity>
static int decode_pcm16_fallback(OpusDecoder* st, const unsigned char* data, opus_int32 len, opus_int16* pcm, int frame_size, int decode_fec,
                                 bool could_use_grid) {
  std::array<opus_res, Capacity> output;
  const int ret = decode_native(st, data, len, output.data(), frame_size, decode_fec);
  if (ret > 0) {
    const auto count = static_cast<std::size_t>(ret * st->channels);
    if (could_use_grid && !st->prev_redundancy) {
      for (std::size_t i = 0; i < count; ++i)
        pcm[i] = static_cast<opus_int16>(output[i] * 32768.f);
    } else {
      celt_float2int16_c(output.data(), pcm, count);
    }
  }
  return ret;
}

template <typename Sample>
static int decode_to_output(OpusDecoder* st, const unsigned char* data, opus_int32 len, Sample* pcm, int frame_size, int decode_fec) {
  if (st == nullptr || !has_required_storage(pcm, frame_size))
    return OPUS_BAD_ARG;
  if (frame_size <= 0 || decode_fec < 0 || decode_fec > 1) {
    return -1;
  }
  if constexpr (std::same_as<Sample, float>) {
    return decode_native(st, data, len, pcm, frame_size, decode_fec);
  } else {
    const int fast_ret = decode_native(st, data, len, nullptr, frame_size, decode_fec, pcm);
    if (fast_ret != opus_decode_fast_unavailable) {
      return fast_ret;
    }
    const int packet_samples = frame_size > celt_max_frame_samples && data != nullptr && len > 1 && decode_fec == 0
                                   ? opus_packet_get_nb_samples(data, len, st->Fs)
                                   : 0;
    const int output_bound = packet_samples > 0 ? std::min(frame_size, packet_samples) : frame_size;
    const bool steady_silk = std::numeric_limits<float>::is_iec559 && sizeof(float) == sizeof(opus_int32) &&
                             !decode_fec && len > 2 && data != nullptr && data[0] < 96 && (data[0] & 3) == 0 &&
                             st->prev_mode == opus_mode_silk_only && !st->prev_redundancy;
    const int pcm16_capacity_scale = st->channels == 1 ? celt_max_channels : 1;
    if (output_bound <= OPUS_FRAME_SIZE_5MS * pcm16_capacity_scale) {
      return decode_pcm16_fallback<OPUS_FRAME_SIZE_5MS * celt_max_channels>(st, data, len, pcm, frame_size, decode_fec, steady_silk);
    }
    if (output_bound <= celt_max_frame_samples * pcm16_capacity_scale) {
      return decode_pcm16_fallback<celt_max_frame_samples * celt_max_channels>(st, data, len, pcm, frame_size, decode_fec, steady_silk);
    }
    return decode_pcm16_fallback<opus_max_pcm_samples>(st, data, len, pcm, frame_size, decode_fec, steady_silk);
  }
}

int opus_decode(OpusDecoder* st, const unsigned char* data, int len, opus_int16* pcm, int frame_size, int decode_fec) noexcept {
  return decode_to_output(st, data, len, pcm, frame_size, decode_fec);
}

int opus_decode(OpusDecoder* st, std::span<const unsigned char> packet, std::span<opus_int16> pcm, int decode_fec) noexcept {
  if (st == nullptr || packet.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return OPUS_BAD_ARG;
  }
  const int frame_size = interleaved_frame_size(pcm.size(), st->channels);
  const int packet_size = static_cast<int>(packet.size());
  return decode_to_output(st, packet.data(), packet_size, pcm.data(), frame_size, decode_fec);
}

int opus_decode_float(OpusDecoder* st, const unsigned char* data, int len, float* pcm, int frame_size, int decode_fec) noexcept {
  return decode_to_output(st, data, len, pcm, frame_size, decode_fec);
}

[[nodiscard]] constexpr auto encoder_uses_silk(int application) noexcept -> bool {
  return application != OPUS_APPLICATION_RESTRICTED_LOWDELAY;
}

static constexpr int ref_opus_packet_get_bandwidth(const unsigned char* data) {
  if (data[0] & 0x80) {
    const int bw = 1102 + ((data[0] >> 5) & 0x3);
    return bw == 1102 ? 1101 : bw;
  }
  return (data[0] & 0x60) == 0x60 ? (data[0] & 0x10) != 0 ? 1105 : 1104 : 1101 + ((data[0] >> 5) & 0x3);
}

int opus_packet_get_nb_samples(const unsigned char* packet, int len, int Fs) noexcept {
  if (!has_required_storage(packet, len)) {
    return OPUS_BAD_ARG;
  }
  if (len < 1) {
    return -1;
  }
  const int count = packet_frame_count(packet, len);
  const auto samples = static_cast<opus_int64>(count) * ref_opus_packet_get_samples_per_frame(packet, Fs);
  return count < 0 || samples < opus_int32_min || samples > opus_int32_max || samples * 25 > static_cast<opus_int64>(Fs) * 3
             ? -4
             : static_cast<int>(samples);
}

struct pitch_window_power {
  std::array<opus_val32, celt_max_pitch_period / 2 + 1> lookup;
  opus_val32 terminal;
  bool active = false;
};

struct pitch_fine_correlations {
  std::array<std::pair<int, int>, 2> intervals{};
  std::array<opus_val32, 10> raw;
  bool active = false;
};

static bool pitch_fine_correlation_lookup(const pitch_fine_correlations* fine, int period, opus_val32& value) {
  if (fine == nullptr || !fine->active)
    return false;
  const int index = celt_max_pitch_period / 2 - period;
  int offset = 0;
  for (const auto [begin, end] : fine->intervals) {
    if (index >= begin && index < end) {
      value = fine->raw[offset + index - begin];
      return true;
    }
    offset += end - begin;
  }
  return false;
}

static opus_val16 refine_pitch(const opus_val16*, int, int*, int, opus_val16, pitch_window_power&, const pitch_fine_correlations&);
static void pitch_downsample(celt_sig* const* x, int channels, opus_val16* x_lp, int len, celt_sig* const* tail, int split);
static void xcorr_kernel_c(const opus_val16* x, const opus_val16* y, std::span<opus_val32, 4> sum, int len) {
  if (len <= 0)
    return;
  if constexpr (FLT_EVAL_METHOD == 0) {
    std::array<opus_val32, 4> accum{sum[0], sum[1], sum[2], sum[3]};
    for (int i = 0; i < len; ++i) {
      const auto sample = x[i];
      for (int lane = 0; lane < 4; ++lane)
        accum[lane] += sample * y[i + lane];
    }
    std::ranges::copy(accum, sum.begin());
  } else {
    opus_val32 y0 = y[0], y1 = y[1], y2 = y[2];
    for (int index = 0; index < len; ++index) {
      const opus_val32 y3 = y[index + 3];
      const opus_val32 sample = x[index];
      sum[0] += sample * y0;
      sum[1] += sample * y1;
      sum[2] += sample * y2;
      sum[3] += sample * y3;
      y0 = y1;
      y1 = y2;
      y2 = y3;
    }
  }
}

static void dual_inner_prod_c(const opus_val16* x, const opus_val16* y01, const opus_val16* y02, int N, opus_val32& xy1, opus_val32& xy2) {
  auto sum_1 = opus_val32{0};
  auto sum_2 = opus_val32{0};
  for (int index = 0; index < N; ++index) {
    const auto sample = static_cast<opus_val32>(x[index]);
    sum_1 += sample * static_cast<opus_val32>(y01[index]);
    sum_2 += sample * static_cast<opus_val32>(y02[index]);
  }
  xy1 = sum_1;
  xy2 = sum_2;
}

[[nodiscard]] static auto celt_inner_prod_c(const opus_val16* x, const opus_val16* y, int N) -> opus_val32 {
  opus_val32 sum = 0;
  for (int i = 0; i < N; i++) {
    sum += x[i] * y[i];
  }
  return sum;
}

struct silk_ltp_codebook_view {
  std::span<const opus_uint8> gain_icdf, gain_bits_q5;
  std::span<const opus_int8> vq_q7;
  std::span<const opus_uint8> vq_gain_q7;
};

namespace {
constexpr std::array<std::array<opus_uint8, 64 / 8>, 3> silk_gain_iCDF =
    numeric_blob_matrix<opus_uint8, 8>(R"blob(E0702C0F03020100FEEDC08446170400FFFCE29B3D0B0200)blob");
constexpr std::array<opus_uint8, 36 - -4 + 1> silk_delta_gain_iCDF =
    numeric_blob_array<opus_uint8>(R"blob(FAF5EACB47322A2623211F1D1C1B1A191817161514131211100F0E0D0C0B0A09080706050403020100)blob");
constexpr std::array<opus_uint8, 3> silk_LTP_per_index_iCDF = numeric_blob_array<opus_uint8>(R"blob(B36300)blob");
constexpr std::array<opus_uint8, 8> silk_LTP_gain_iCDF_0 = numeric_blob_array<opus_uint8>(R"blob(47382B1E150C0600)blob");
constexpr std::array<opus_uint8, 16> silk_LTP_gain_iCDF_1 = numeric_blob_array<opus_uint8>(R"blob(C7A5907C6D6054473D332A20170F0800)blob");
constexpr std::array<opus_uint8, 32> silk_LTP_gain_iCDF_2 =
    numeric_blob_array<opus_uint8>(R"blob(F1E1D3C7BBAFA4998E847B7269605850484039322C26211D1814100C09050200)blob");
constexpr std::array<opus_uint8, 8> silk_LTP_gain_BITS_Q5_0 = numeric_blob_array<opus_uint8>(R"blob(0F838A8A9B9BADAD)blob");
constexpr std::array<opus_uint8, 16> silk_LTP_gain_BITS_Q5_1 =
    numeric_blob_array<opus_uint8>(R"blob(455D7376838A8D8A96969B969BA0A6A0)blob");
constexpr std::array<opus_uint8, 32> silk_LTP_gain_BITS_Q5_2 =
    numeric_blob_array<opus_uint8>(R"blob(8380868D8D8D919191969B9B9B9BA0A0A0A0A6A6ADADB6C0B6C0C0C0CDC0CDE0)blob");
constexpr std::array<opus_int8, 8 * 5> silk_LTP_gain_vq_0 =
    numeric_blob_array<opus_int8>(R"blob(040618070500000200000C1C290DFCF70F2A190E01FE3E29F7F62541FC03FA044207F8100E26FD21)blob");
constexpr std::array<opus_int8, 16 * 5> silk_LTP_gain_vq_1 = numeric_blob_array<opus_int8>(
    R"blob(0D1627170CFF24401BFAF90A372B11010108010106F54A35F7F4374CF408FD035D1BFC1A273B03F802004D0B09F8162CFA0728091A0309F91465F90403F82A1A00F121440217FE372EFE0F03FF151029)blob");
constexpr std::array<opus_int8, 32 * 5> silk_LTP_gain_vq_2 = numeric_blob_array<opus_int8>(
    R"blob(FA1B3D2705F52A580401FE3C4106FCFFFB493801F7135E1DF7000C63060408ED662EF303020D030209EB5448EEF52E68EA081226301700F04653EB0B05F57516F8FA1775F40303F85F1C04F60F4D3CF1FF047C02FC03265418E7020D2A0D1F15FC382EFFFF234FF313F94158F7F214045131E314004B03EF05F72C5CF801FD16451FFA5F29F405274310FC0100FA7837DCF32C7A04E851050B03070200090A58)blob");
constexpr std::array<opus_uint8, 8> silk_LTP_gain_vq_0_gain = numeric_blob_array<opus_uint8>(R"blob(2E025A575D5B5262)blob");
constexpr std::array<opus_uint8, 16> silk_LTP_gain_vq_1_gain =
    numeric_blob_array<opus_uint8>(R"blob(6D78760C71737577633B576F3F6F7050)blob");
constexpr std::array<opus_uint8, 32> silk_LTP_gain_vq_2_gain =
    numeric_blob_array<opus_uint8>(R"blob(7E7C7D7C81797E17847F7F7F7E7F7A858286657677917E567C787B77AAAD6B6D)blob");
[[nodiscard]] constexpr auto silk_LTP_codebook(int index) noexcept -> silk_ltp_codebook_view {
  switch (index) {
  case 0:
    return {silk_LTP_gain_iCDF_0, silk_LTP_gain_BITS_Q5_0, silk_LTP_gain_vq_0, silk_LTP_gain_vq_0_gain};
  case 1:
    return {silk_LTP_gain_iCDF_1, silk_LTP_gain_BITS_Q5_1, silk_LTP_gain_vq_1, silk_LTP_gain_vq_1_gain};
  default:
    return {silk_LTP_gain_iCDF_2, silk_LTP_gain_BITS_Q5_2, silk_LTP_gain_vq_2, silk_LTP_gain_vq_2_gain};
  }
}

constexpr std::array<opus_uint8, 320> silk_NLSF_CB1_NB_MB_Q8 = numeric_blob_array<opus_uint8>(
    R"blob(0C233C536C849DB4CEE40F20374D657D97AFC9E1132A42597289A2B8D1E60C193248617893ACC8DF1A2C455A72879FB4CDE10D1635506A829CB4CDE40F192C405A738EA8C4DE13183E52647891A8BED6161F324F677897AACBE3151D2D416A7C96ABC4E01E314B61798EA5BAD1E5131934465D748FA6C0DB1A223E4B617691A7C2D9192138465B718FA5C4DF15223348617591ABC4DE141D32435A7590A8C5DD161F30425F7592A8C4DE1821334D74869EB4C8E0151C46576A7C95AAC2D91A213540537598ADCCE11B22415F6C819BAED2E1141A486371839AB0C8DB222B3D4E5D729BB1CDE5171D36617C8AA3B3D1E51E26385976819EB2C8E7151D313F556F8EA3C1DE1B304D67859EB3C4D7E81D2F4A637C97B0C6DCED212A3D4C5D799BAECFE11D355770889AAABCD0E3181E34548396A6BACBE52530405468769CB1C9E6)blob");
std::array<opus_int16, 320> silk_NLSF_CB1_Wght_Q9;
constexpr std::array<opus_uint8, 64> silk_NLSF_CB1_iCDF_NB_MB = numeric_blob_array<opus_uint8>(
    R"blob(D4B294816C6055524F4D3D3B39383331302D2A29282624221F1E150C0A030100FFF5F4ECE9E1D9CBBEB0AFA195887D72665B51473C342B231C1413120C0B0500)blob");
constexpr std::array<opus_uint8, 160> silk_NLSF_CB2_SELECT_NB_MB = numeric_blob_array<opus_uint8>(
    R"blob(10000000006342242422242222222253452434227466464444B0664444224155445424748D988BAA84BBB8D88984F9A8B98B6866644444B2DAB9B9AAF4D8BBBBAAF4BBBBDB8A679BB8B98974B79B988884D9B8B8AAA4D9AB9B8BF4A9B8B9AAA4D8DFDA8AD68FBCDAA8F48D889BAAA88ADCDB8BA4DBCAD889A8BAF6B98B74B9DBB98A64648664662244446444A8CBDDDAA8A79A886846A4F6AB898B899BDADB8B)blob");
constexpr std::array<opus_uint8, 72> silk_NLSF_CB2_iCDF_NB_MB = numeric_blob_array<opus_uint8>(
    R"blob(FFFEFDEE0E03020100FFFEFCDA2303020100FFFEFAD03B04020100FFFEF6C2470A020100FFFCECB75208020100FFFCEBB45A11020100FFF8E0AB611E040100FFFEECAD5F25070100)blob");
constexpr std::array<opus_uint8, 72> silk_NLSF_CB2_BITS_NB_MB_Q5 = numeric_blob_array<opus_uint8>(
    R"blob(FFFFFF830691FFFFFFFFFFEC5D0F60FFFFFFFFFFC2531947DDFFFFFFFFA2492242A2FFFFFFD27E492B39ADFFFFFFC97D47303A82FFFFFFA66E49393E68D2FFFFFB7B41374464ABFF)blob");
constexpr std::array<opus_uint8, 18> silk_NLSF_PRED_NB_MB_Q8 =
    numeric_blob_array<opus_uint8>(R"blob(B38A8C9497959997A37443523B5C4864595C)blob");
constexpr std::array<opus_int16, 11> silk_NLSF_DELTA_MIN_NB_MB_Q15 =
    numeric_blob_array<opus_int16>(R"blob(00FA00030006000300030003000400030003000301CD)blob");
template <std::size_t Count> static void silk_fill_nlsf_weights(std::array<opus_int16, Count>& weights, const auto& cb1_q8, const int order) {
  for (std::size_t vector = 0; vector < Count / static_cast<std::size_t>(order); ++vector) {
    std::array<opus_int16, 16> nlsf;
    for (int i = 0; i < order; ++i) {
      nlsf[static_cast<std::size_t>(i)] = static_cast<opus_int16>(cb1_q8[vector * static_cast<std::size_t>(order) + static_cast<std::size_t>(i)] << 7);
    }
    auto* const out = weights.data() + vector * static_cast<std::size_t>(order);
    silk_NLSF_VQ_weights_laroia(out, nlsf.data(), order);
    for (int i = 0; i < order; ++i) {
      out[i] = static_cast<opus_int16>(silk_SQRT_APPROX(static_cast<opus_int32>(out[i]) << 16));
    }
  }
}
constinit const silk_NLSF_CB_struct silk_NLSF_CB_NB_MB{
    10, fixed_q<16>(0.18), fixed_q<6>(1.0 / 0.18), silk_NLSF_CB1_NB_MB_Q8.data(), silk_NLSF_CB1_Wght_Q9.data(),
    silk_NLSF_CB1_iCDF_NB_MB.data(), silk_NLSF_PRED_NB_MB_Q8.data(), silk_NLSF_CB2_SELECT_NB_MB.data(), silk_NLSF_CB2_iCDF_NB_MB.data(),
    silk_NLSF_CB2_BITS_NB_MB_Q5.data(), silk_NLSF_DELTA_MIN_NB_MB_Q15.data()};
constexpr std::array<opus_uint8, 512> silk_NLSF_CB1_WB_Q8 = numeric_blob_array<opus_uint8>(
    R"blob(07172636455564748393A2B2C1D0DFEF0D192937455362707F8E9DABBBCBDCEC0F1522333D4E5C6A7E8898A7B9CDE1F00A1524323F4F5F6E7E8D9DADBDCDDDED111425333B4E596B7B8696A4B8CDE0F00A0F203343516070818E9EADBDCCDCEC08152533414F62717E8A9BA8B3C0D1DA0C0F22373F4E576C768394A7B9CBDBEC10132024384F5B6C76889AABBACCDCED0B1C2B3A4A5969788796A5B4C4D3E2F10610212E3C4B5C6B7B899CA9B9C7D6E10B131E2C394A5969798798A9BACADAEA0C131D2E39475864788494A5B6C7D8E91117232E384D5C6A7B8698A7B9CCDEED0E112D353F4B596B738497ABBCCEDDF009101D283847586777899AABBDCDDEED10132430394C5769768496A7B9CADAEC0C111D3647515E687E8895A4B6C9DDED0F1C2F3E4F6173818E9BA8B4C2D0DFEE080E1E2D3E4E5E6F7F8F9FAFC0CFDFEF111E313E4F5C6B778491A0AEBECCDCEB0E13242D3D4C5B6C798A9AACBDCDDEEE0C121F2D3C4C5B6B7B8A9AABBBCCDDEC0D111F2B35465367728395A7B9CBDCED1116232A3A4E5D6E7D8B9BAABCCEE0F0080F2232435363738392A2B2C1D1E0EF0D10294249565F6F808996A3B7CEE1F1111925343F4B5C66778490A0AFBFD4E7131F31415364758593A1AEBBC8D5E3F2121F34445867757E8A95A3B1C0CFDFEF101D2F3D4C5A6A778593A1B0C1D1E0F00F1523323D4956616E77818DAFC6DAED)blob");
std::array<opus_int16, 512> silk_NLSF_CB1_WB_Wght_Q9;
constexpr std::array<opus_uint8, 64> silk_NLSF_CB1_iCDF_WB = numeric_blob_array<opus_uint8>(
    R"blob(E1CCC9B8B7AF9E9A99877773716E6D63625F4F443432302D2B201F1B120A0300FFFBEBE6D4C9C4B6A7A6A3978A7C6E685A4E4C4645392D2218150B0605040300)blob");
constexpr std::array<opus_uint8, 256> silk_NLSF_CB2_SELECT_WB = numeric_blob_array<opus_uint8>(
    R"blob(00000000000000016466664444242260A46B9EB9B4B98B664042242222000120D08B8DBF98B99B6860AB68A6666666840100000000101000506D4E6BB98B6765D0D48D8BAD997B672400000000000001300000000000002044877B7777674562446778767666476286889DB8B6998B86D0A8F84BBD8F796B2031222222001102D2EB8B7BB9896986628768B664B7AB86644644464242228340A666442402010086A6664422224284D4F69E8B6B6B576664DB7D7A8976678472878969AB6A3222A4D68D8FB9977967C022000000000001D06D4ABB86F99F89666E9A7657657765000200242442442360A4666424000221A78AAE6664540202646B787724C51800)blob");
constexpr std::array<opus_uint8, 72> silk_NLSF_CB2_iCDF_WB = numeric_blob_array<opus_uint8>(
    R"blob(FFFEFDF40C03020100FFFEFCE02603020100FFFEFBD13904020100FFFEF4C34504020100FFFBE8B85407020100FFFEF0BA560E020100FFFEEFB25B1E050100FFF8E3B16413020100)blob");
constexpr std::array<opus_uint8, 72> silk_NLSF_CB2_BITS_WB_Q5 = numeric_blob_array<opus_uint8>(
    R"blob(FFFFFF9C049AFFFFFFFFFFE3660F5CFFFFFFFFFFD5531848ECFFFFFFFF964C213FD6FFFFFFBE794D2B37B9FFFFFFF589472B3B8BFFFFFFFF834232426BC2FFFFA6744C37357DFFFF)blob");
constexpr std::array<opus_uint8, 30> silk_NLSF_PRED_WB_Q8 =
    numeric_blob_array<opus_uint8>(R"blob(AF94A0B0B2ADAEA4B1AEC4B6C6C0B6443E423C4875555A7688978EA08E9B)blob");
constexpr std::array<opus_int16, 17> silk_NLSF_DELTA_MIN_WB_Q15 =
    numeric_blob_array<opus_int16>(R"blob(0064000300280003000300030005000E000E000A000B00030008000900070003015B)blob");
constinit const silk_NLSF_CB_struct silk_NLSF_CB_WB{
    16, fixed_q<16>(0.15), fixed_q<6>(1.0 / 0.15), silk_NLSF_CB1_WB_Q8.data(), silk_NLSF_CB1_WB_Wght_Q9.data(), silk_NLSF_CB1_iCDF_WB.data(),
    silk_NLSF_PRED_WB_Q8.data(), silk_NLSF_CB2_SELECT_WB.data(), silk_NLSF_CB2_iCDF_WB.data(), silk_NLSF_CB2_BITS_WB_Q5.data(), silk_NLSF_DELTA_MIN_WB_Q15.data()};
static_assert(silk_NLSF_CB1_NB_MB_Q8.size() == std::size_t{10} * silk_nlsf_cb1_vectors && silk_NLSF_CB1_WB_Q8.size() == std::size_t{16} * silk_nlsf_cb1_vectors &&
              silk_NLSF_CB1_iCDF_NB_MB.size() == std::size_t{2} * silk_nlsf_cb1_vectors && silk_NLSF_CB1_iCDF_WB.size() == std::size_t{2} * silk_nlsf_cb1_vectors);
constexpr std::array<opus_int16, 16> silk_stereo_pred_quant_Q13 =
    numeric_blob_array<opus_int16>(R"blob(CA5CD8BEDFB6E29AE69CEC78F47AFCCC03340B86138819641D66204A274235A4)blob");
constexpr std::array<opus_uint8, 25> silk_stereo_pred_joint_iCDF =
    numeric_blob_array<opus_uint8>(R"blob(F9F7F6F5F4EAD2CAC9C8C5AE523B3837362E160C0B0A090700)blob");
constexpr std::array<opus_uint8, 2> silk_stereo_only_code_mid_iCDF = numeric_blob_array<opus_uint8>(R"blob(4000)blob");
constexpr std::array<opus_uint8, 3> silk_LBRR_flags_2_iCDF = numeric_blob_array<opus_uint8>(R"blob(CB9600)blob");
constexpr std::array<opus_uint8, 7> silk_LBRR_flags_3_iCDF = numeric_blob_array<opus_uint8>(R"blob(D7C3A67D6E5200)blob");
constexpr std::array<opus_uint8, 2> silk_lsb_iCDF = numeric_blob_array<opus_uint8>(R"blob(7800)blob");
constexpr std::array<opus_uint8, 3> silk_LTPscale_iCDF = numeric_blob_array<opus_uint8>(R"blob(804000)blob");
constexpr std::array<opus_uint8, 4> silk_type_offset_VAD_iCDF = numeric_blob_array<opus_uint8>(R"blob(E89E0A00)blob");
constexpr std::array<opus_uint8, 2> silk_type_offset_no_VAD_iCDF = numeric_blob_array<opus_uint8>(R"blob(E600)blob");
constexpr std::array<opus_uint8, 5> silk_NLSF_interpolation_factor_iCDF = numeric_blob_array<opus_uint8>(R"blob(F3DDC0B500)blob");
constexpr std::array<std::array<opus_uint8, 2>, 2> silk_Quantization_Offsets_Q10{{{100, 240}, {32, 100}}};
constexpr std::array<opus_int16, 3> silk_LTPScales_table_Q14{15565, 12288, 8192};
constexpr std::array<opus_uint8, 3> silk_uniform3_iCDF{171, 85, 0};
constexpr std::array<opus_uint8, 4> silk_uniform4_iCDF{192, 128, 64, 0};
constexpr std::array<opus_uint8, 5> silk_uniform5_iCDF{205, 154, 102, 51, 0};
constexpr std::array<opus_uint8, 6> silk_uniform6_iCDF{213, 171, 128, 85, 43, 0};
constexpr std::array<opus_uint8, 8> silk_uniform8_iCDF{224, 192, 160, 128, 96, 64, 32, 0};
constexpr std::array<opus_uint8, 7> silk_NLSF_EXT_iCDF = numeric_blob_array<opus_uint8>(R"blob(64281007030100)blob");
constexpr std::array<std::array<opus_int32, 3>, 5> silk_Transition_LP_B_Q28 = numeric_blob_matrix<opus_int32, 3>(
    R"blob(0EF2670A1DE4CD560EF2670A0C82527519049A590C8252750A311146146203ED0A31114607D702DA0FADC6F907D702DA0552B6220AA4FADA0552B622)blob");
constexpr std::array<std::array<opus_int32, 2>, 5> silk_Transition_LP_A_Q28 =
    numeric_blob_matrix<opus_int32, 2>(R"blob(1E2EF3460E4BE32B1880661F0A1D2C1C124861DA06F49CED0B1330EC04A590E3021DA4ED036BDF0A)blob");
constexpr std::array<opus_uint8, 2 * (18 - 2)> silk_pitch_lag_iCDF =
    numeric_blob_array<opus_uint8>(R"blob(FDFAF4E9D4B69683786E6255483C31282019130F0D0B09080706050403020100)blob");
constexpr std::array<opus_uint8, 21> silk_pitch_delta_iCDF =
    numeric_blob_array<opus_uint8>(R"blob(D2D0CECBC7C1B7A88E684A34251B140E0A06040200)blob");
constexpr std::array<opus_uint8, 34> silk_pitch_contour_iCDF =
    numeric_blob_array<opus_uint8>(R"blob(DFC9B7A7988A7C6F62584F463E38322C27231F1B181512100E0C0A08060403020100)blob");
constexpr std::array<opus_uint8, 11> silk_pitch_contour_NB_iCDF = numeric_blob_array<opus_uint8>(R"blob(BCB09B8A7761432B1A0A00)blob");
constexpr std::array<opus_uint8, 12> silk_pitch_contour_10_ms_iCDF = numeric_blob_array<opus_uint8>(R"blob(A577503D2F231B140E090400)blob");
constexpr std::array<opus_uint8, 3> silk_pitch_contour_10_ms_NB_iCDF = numeric_blob_array<opus_uint8>(R"blob(713F00)blob");
constexpr std::array<opus_uint8, 4> silk_max_pulses_table{8, 10, 12, 16};
constexpr std::array<std::array<opus_uint8, 18>, 10> silk_pulses_per_block_iCDF = numeric_blob_matrix<opus_uint8, 18>(
    R"blob(7D331A120F0C0B0A09080706050403020100C6692D160F0C0B0A09080706050403020100D5A274533B2B2018120F0C09070605030200EFBB743B1C100B0A09080706050403020100FAE5BC8756331E130D0A0806050403020100F9EBD5B99C80675342352A211A15110D0A00FEF9EBCEA4764D2E1B100A07050403020100FFFDF9EFDCBF9C77553925170F0A06040200FFFDFBF6EDDFCBB3987C624B37281D150F00FFFEFDF7DCA26A432A1C120C090604030200)blob");
constexpr std::array<std::array<opus_uint8, 18>, 9> silk_pulses_per_block_BITS_Q5 = numeric_blob_matrix<opus_uint8, 18>(
    R"blob(1F396BA0CDCDFFFFFFFFFFFFFFFFFFFFFFFF452F436FA6CDFFFFFFFFFFFFFFFFFFFFFFFF524A4F5F6D8091A0ADCDCDCDE0FFFFE0FFE07D4A3B45618DB6FFFFFFFFFFFFFFFFFFFFFFAD7355494C5C7391ADCDE0E0FFFFFFFFFFFFA686716665666B767D8A919BA6B6C0C0CD96E0B68665534F55617891ADCDE0FFFFFFFFFFFFE0C09678655C595D667686A0B6C0E0E0E0FFE0E0B69B86766D68666A6F768391A0AD83)blob");
constexpr std::array<std::array<opus_uint8, 9>, 2> silk_rate_levels_iCDF =
    numeric_blob_matrix<opus_uint8, 9>(R"blob(F1BEB284574A290E00DFC19D8C6A39271200)blob");
constexpr std::array<std::array<opus_uint8, 9>, 2> silk_rate_levels_BITS_Q5 =
    numeric_blob_matrix<opus_uint8, 9>(R"blob(834A8D4F508A5F68865F635B7D5D4C7B737B)blob");
constexpr std::array<opus_uint8, 152> silk_shell_code_table0 = numeric_blob_array<opus_uint8>(
    R"blob(8000D62A00EB801500F4B8480B00F8D6802A0700F8E1AA50190500FBECC67E36120300FAEED39F52230F0500FAE7CBA8805835190600FCEED8B9946C4728120400FDF3E1C7A6805A391F0D0300FEF6E9D4B7936D492C170A0200FFFAF0DFC6A6805A3A2110060100FFFBF4E7D2B5926E4B2E190C050100FFFDF8EEDDC4A4805C3C231208030100FFFDF9F2E5D0B4926E4C301B0E07030100)blob");
constexpr std::array<opus_uint8, 152> silk_shell_code_table1 = numeric_blob_array<opus_uint8>(
    R"blob(8100CF3200EC811400F5B9480A00F9D5812A0600FAE2A9571B0400FBE9C2823E140400FAECCFA0632F110300FFF0D9B68351290B0100FFFEE9C99F6B3D14020100FFF9E9CEAA80563217070100FFFAEED9BA946C462712060100FFFCF3E2C8A6805A381E0D040100FFFCF5E7D1B4926E4C2F190B040100FFFDF8EDDBC2A3805D3E251308030100FFFEFAF1E2CDB1916F4F331E0F06020100)blob");
constexpr std::array<opus_uint8, 152> silk_shell_code_table2 = numeric_blob_array<opus_uint8>(
    R"blob(8100CB3600EA811700F5B8490A00FAD781290500FCE8AD56180300FDF0C881380F0200FDF4D9A45E260A0100FDF5E2BD84471B070100FDF6E7CB9F693817060100FFF8EBD5B385552F13050100FFFEF3DDC29F7546250C020100FFFEF8EAD0AB8055301608020100FFFEFAF0DCBD956B43241006020100FFFEFBF3E3C9A6805A371D0D05020100FFFEFCF6EAD5B7936D492B160A04020100)blob");
constinit const std::array<opus_uint8, 152> silk_shell_code_table3 = numeric_blob_array<opus_uint8>(
    R"blob(8200C83A00E7821A00F4B84C0C00F9D6822B0600FCE8AD57180300FDF1CB83380E0200FEF6DDA75E23080100FEF9E8C1824117050100FFFBEFD3A2632D0F040100FFFBF3DFBA834A210B030100FFFCF5E6CA9E69391808020100FFFDF7EBD6B384542C1307020100FFFEFAF0DFC49F7045240F06020100FFFEFDF5E7D1B0885D371B0B03020100FFFEFDFCEFDDC29E754C2A120403020100)blob");
constinit const std::array<opus_uint8, 17> silk_shell_code_table_offsets =
    numeric_blob_array<opus_uint8>(R"blob(00000205090E141B232C36414D5A687787)blob");
constinit const std::array<opus_uint8, 42> silk_sign_iCDF =
    numeric_blob_array<opus_uint8>(R"blob(FE31434D525D63C60B12181F242DFF2E424E575E68D00E15202A3342FF5E686D707376F8354550585F66)blob");
constinit const std::array<opus_int16, 128 + 1> silk_LSFCosTab_FIX_Q12 = numeric_blob_array<opus_int16>(
    R"blob(20001FFE1FF61FEA1FD81FC21FA81F881F621F3A1F0A1ED81EA01E621E221DDC1D901D421CEE1C961C3A1BD81B721B0A1A9C1A2A19B4193A18BC183C17B6172E16A01610157E14E8144E13B01310126E11C8111E10740FC60F160E640DAE0CF80C400B840AC80A0A094A088A07C60702063E057804B203EA0322025A019200CA0000FF36FE6EFDA6FCDEFC16FB4EFA88F9C2F8FEF83AF776F6B6F5F6F538F47CF3C0F308F252F19CF0EAF03AEF8CEEE2EE38ED92ECF0EC50EBB2EB18EA82E9F0E960E8D2E84AE7C4E744E6C6E64CE5D6E564E4F6E48EE428E3C6E36AE312E2BEE270E224E1DEE19EE160E128E0F6E0C6E09EE078E058E03EE028E016E00AE002E000)blob");
}

template <int Shift>
  requires(Shift > 0)
[[nodiscard]] static constexpr auto rounded_rshift_to_int16(opus_int32 value) noexcept -> opus_int16 {
  return saturate_int16_from_int32(rounded_rshift(value, Shift));
}

template <int Shift>
  requires(Shift > 0)
[[nodiscard]] static constexpr auto rounded_i16_product_shift(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return static_cast<opus_int32>(
      rounded_rshift(static_cast<opus_int64>(static_cast<opus_int16>(lhs)) * static_cast<opus_int64>(static_cast<opus_int16>(rhs)), Shift));
}

[[nodiscard]] static auto saturating_subtract_int32(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  const auto lhs_bits = std::bit_cast<opus_uint32>(lhs), rhs_bits = std::bit_cast<opus_uint32>(rhs);
  const auto result = lhs_bits - rhs_bits;
  if (((lhs_bits ^ rhs_bits) & (lhs_bits ^ result) & 0x80000000U) != 0)
    return std::bit_cast<opus_int32>(0x7fffffffU + (lhs_bits >> 31));
  return std::bit_cast<opus_int32>(result);
}

[[nodiscard]] static auto inverse_prediction_step(opus_int32 lhs, opus_int32 rhs, opus_int32 rc_q31, opus_int32 rc_mult2, int mult2_q) noexcept -> opus_int64 {
  const auto reflected = saturating_subtract_int32(lhs, static_cast<opus_int32>(rounded_rshift(static_cast<opus_int64>(rhs) * rc_q31, 31)));
  return rounded_rshift(static_cast<opus_int64>(reflected) * rc_mult2, mult2_q);
}

template <typename T> static void silk_bwexpander(T* ar, std::size_t count, opus_int32 chirp_Q16) {
  const opus_int32 chirp_minus_one_Q16 = chirp_Q16 - 65536;
  for (auto index = std::size_t{}; index < count; ++index) {
    const auto scaled = static_cast<opus_int64>(chirp_Q16) * ar[index];
    if constexpr (std::same_as<T, opus_int16>) {
      ar[index] = static_cast<opus_int16>(rounded_rshift(scaled, 16));
    } else {
      ar[index] = static_cast<opus_int32>(scaled >> 16);
    }
    chirp_Q16 += static_cast<opus_int32>(rounded_rshift(static_cast<opus_int64>(chirp_Q16) * chirp_minus_one_Q16, 16));
  }
}

template <int Lanes, int Order>
static opus_int32 silk_LPC_analysis_filter_blocks(opus_int16* out, const opus_int16* in, const opus_int16* B, opus_int32 ix, const opus_int32 d) {
  const opus_int32 order = Order != 0 ? Order : d;
  [&]<int... Lane>(std::integer_sequence<int, Lane...>) {
    for (; ix - order >= Lanes; ix -= Lanes) {
      opus_uint32 sum[Lanes]{};
      for (int tap = 0; tap < order; ++tap) {
        const auto coefficient = static_cast<opus_int32>(B[tap]);
        ((sum[Lane] += static_cast<opus_uint32>(static_cast<opus_int32>(in[ix - tap - Lane - 2]) * coefficient)), ...);
      }
      ((out[ix - Lane - 1] = saturate_int16_from_int32(rounded_rshift(wrap_subtract(wrap_shift_left(in[ix - Lane - 1], 12), std::bit_cast<opus_int32>(sum[Lane])), 12))), ...);
    }
  }(std::make_integer_sequence<int, Lanes>{});
  return ix;
}

static void silk_LPC_analysis_filter(opus_int16* out, const opus_int16* in, const opus_int16* B, const opus_int32 len, const opus_int32 d) {
  opus_int32 ix = len;
  const auto before = std::less<const opus_int16*>{};
  if (len > d && (out == in || !(before(out, in + len) && before(in, out + len))) && !(before(out, B + d) && before(B, out + len))) {
    ix = d == 10 ? silk_LPC_analysis_filter_blocks<4, 10>(out, in, B, ix, d) : silk_LPC_analysis_filter_blocks<4, 16>(out, in, B, ix, d);
  }
  silk_LPC_analysis_filter_blocks<1, 0>(out, in, B, ix, d);
  zero_n_items(out, static_cast<std::size_t>(d));
}

static void silk_rewhiten_ltp_history(opus_int32* history_end, opus_int16* filtered_end, const opus_int16* input_end, const opus_int16* A_Q12, const int lag, const int order, const opus_int32 inv_gain) {
  const int length = lag + order + 5 / 2;
  silk_LPC_analysis_filter(filtered_end - length, input_end - length, A_Q12, length, order);
  for (int i = 1; i <= lag + 5 / 2; ++i)
    history_end[-i] = silk_mul_wb(inv_gain, filtered_end[-i]);
}

static inline opus_int32 LPC_inverse_pred_gain_QA_c(std::span<opus_int32> A_QA) {
  int k, n, mult2Q;
  opus_int32 invGain_Q30, rc_Q31, rc_mult1_Q30, rc_mult2, tmp1, tmp2;
  constexpr auto rc_limit_Q24 = fixed_q<24>(0.99975);
  invGain_Q30 = 1 << 30;
  for (k = static_cast<int>(A_QA.size()) - 1; k >= 0; k--) {
    if (A_QA[k] > rc_limit_Q24 || A_QA[k] < -rc_limit_Q24) {
      return 0;
    }
    rc_Q31 = -wrap_shift_left(A_QA[k], 31 - 24);
    rc_mult1_Q30 = (1 << 30) - static_cast<opus_int32>((static_cast<opus_int64>(rc_Q31) * rc_Q31) >> 32);
    invGain_Q30 = wrap_shift_left(silk_mul_high(invGain_Q30, rc_mult1_Q30), 2);
    if (invGain_Q30 < fixed_q<30>(1.0f / 1e4f)) {
      return 0;
    }
    if (k == 0) {
      break;
    }
    mult2Q = 32 - silk_CLZ32((((rc_mult1_Q30) > 0) ? (rc_mult1_Q30) : -(rc_mult1_Q30)));
    rc_mult2 = silk_INVERSE32_varQ(rc_mult1_Q30, mult2Q + 30);
    for (n = 0; n < (k + 1) >> 1; n++) {
      tmp1 = A_QA[n];
      tmp2 = A_QA[k - n - 1];
#if defined(OPUSCPP_SIMD_NEON)
      const auto left = vset_lane_s32(tmp2, vdup_n_s32(tmp1), 1);
      const auto right = vrev64_s32(left);
      const auto term = vmovn_s64(vrshrq_n_s64(vmull_n_s32(right, rc_Q31), 31));
      const auto sub = vsub_s32(left, term);
      const auto overflow = vand_s32(veor_s32(left, term), veor_s32(left, sub));
      const auto saturated = veor_s32(vshr_n_s32(left, 31), vdup_n_s32(opus_int32_max));
      const auto reflected = vbsl_s32(vreinterpret_u32_s32(vshr_n_s32(overflow, 31)), saturated, sub);
      const auto result = vrshlq_s64(vmull_n_s32(reflected, rc_mult2), vdupq_n_s64(-mult2Q));
      const opus_int64 steps[]{vgetq_lane_s64(result, 0), vgetq_lane_s64(result, 1)};
#else
      const opus_int64 steps[]{inverse_prediction_step(tmp1, tmp2, rc_Q31, rc_mult2, mult2Q),
                               inverse_prediction_step(tmp2, tmp1, rc_Q31, rc_mult2, mult2Q)};
#endif
      for (const int side : {0, 1}) {
        if (steps[side] > opus_int32_max || steps[side] < opus_int32_min) {
          return 0;
        }
        A_QA[side == 0 ? n : k - n - 1] = static_cast<opus_int32>(steps[side]);
      }
    }
  }
  return invGain_Q30;
}

static opus_int32 silk_LPC_inverse_pred_gain_c(const opus_int16* A_Q12, const int order) {
  std::array<opus_int32, silk_nlsf_max_order> coefficients;
  opus_int32 DC_resp = 0;
  for (int k = 0; k < order; ++k) {
    DC_resp += static_cast<opus_int32>(A_Q12[k]);
    coefficients[k] = wrap_shift_left(A_Q12[k], 24 - 12);
  }
  return DC_resp >= 4096 ? 0 : LPC_inverse_pred_gain_QA_c(std::span{coefficients}.first(static_cast<std::size_t>(order)));
}

static void silk_NLSF2A_find_poly(opus_int32* out, const opus_int32* cLSF, int dd) {
  out[0] = 1 << 16;
  out[1] = -cLSF[0];
  for (int k = 1; k < dd; ++k) {
    const opus_int32 ftmp = cLSF[2 * k];
    out[k + 1] =
        wrap_subtract(wrap_shift_left(out[k - 1], 1), static_cast<opus_int32>(rounded_rshift(static_cast<opus_int64>(ftmp) * out[k], 16)));
    for (int n = k; n > 1; --n) {
      out[n] += out[n - 2] - static_cast<opus_int32>(rounded_rshift(static_cast<opus_int64>(ftmp) * out[n - 1], 16));
    }
    out[1] -= ftmp;
  }
}

static void silk_NLSF2A(opus_int16* a_Q12, const opus_int16* NLSF, const int d) {
  constexpr std::array<unsigned char, 16> ordering16{0, 15, 8, 7, 4, 11, 12, 3, 2, 13, 10, 5, 6, 9, 14, 1};
  constexpr std::array<unsigned char, 10> ordering10{0, 9, 6, 3, 4, 5, 8, 1, 2, 7};
  opus_int32 cos_LSF_QA[24];
  opus_int32 P[24 / 2 + 1], Q[24 / 2 + 1];
  opus_int32 a32_QA1[24];
  const auto* ordering = d == 16 ? ordering16.data() : ordering10.data();
  for (int k = 0; k < d; ++k) {
    const opus_int32 f_int = NLSF[k] >> (15 - 7);
    const opus_int32 f_frac = NLSF[k] - wrap_shift_left(f_int, 15 - 7);
    const opus_int32 cos_val = silk_LSFCosTab_FIX_Q12[f_int];
    const opus_int32 delta = silk_LSFCosTab_FIX_Q12[f_int + 1] - cos_val;
    cos_LSF_QA[ordering[k]] = rounded_rshift(wrap_add(wrap_shift_left(cos_val, 8), delta * f_frac), 4);
  }
  const int dd = d >> 1;
  silk_NLSF2A_find_poly(P, &cos_LSF_QA[0], dd);
  silk_NLSF2A_find_poly(Q, &cos_LSF_QA[1], dd);
  for (int k = 0; k < dd; ++k) {
    const opus_int32 Ptmp = P[k + 1] + P[k];
    const opus_int32 Qtmp = Q[k + 1] - Q[k];
    a32_QA1[k] = -Qtmp - Ptmp;
    a32_QA1[d - k - 1] = Qtmp - Ptmp;
  }
  silk_LPC_fit(a32_QA1, d);
  for (int i = 0;; ++i) {
    for (int k = 0; k < d; ++k) {
      a_Q12[k] = static_cast<opus_int16>(rounded_rshift(a32_QA1[k], 5));
    }
    if (i == 16 || silk_LPC_inverse_pred_gain_c(a_Q12, d) != 0) {
      break;
    }
    silk_bwexpander(a32_QA1, static_cast<std::size_t>(d), 65536 - wrap_shift_left(2, i));
  }
}

static void silk_interpolate(opus_int16* xi, const opus_int16* x0, const opus_int16* x1, const int ifact_Q2, const int d) {
  for (int index = 0; index < d; ++index) {
    xi[index] = static_cast<opus_int16>(x0[index] + silk_mul_i16_shift<2>(x1[index] - x0[index], ifact_Q2));
  }
}

static void silk_NLSF2A_pair(opus_int16 PredCoef_Q12[2][16], const opus_int16* NLSF_Q15, const opus_int16* prev_NLSF_Q15, const int ifact_Q2,
                             const bool interpolate, const int d, const bool expand) {
  const auto convert = [&](opus_int16* a_Q12, const opus_int16* nlsf) {
    silk_NLSF2A(a_Q12, nlsf, d);
    if (expand) {
      silk_bwexpander(a_Q12, static_cast<std::size_t>(d), 63570);
    }
  };
  convert(PredCoef_Q12[1], NLSF_Q15);
  if (interpolate) {
    opus_int16 NLSF0_Q15[16]{};
    silk_interpolate(NLSF0_Q15, prev_NLSF_Q15, NLSF_Q15, ifact_Q2, d);
    convert(PredCoef_Q12[0], NLSF0_Q15);
  } else {
    std::memcpy(PredCoef_Q12[0], PredCoef_Q12[1], static_cast<std::size_t>(d * sizeof(opus_int16)));
  }
}

static void silk_NLSF_stabilize(opus_int16* NLSF_Q15, const opus_int16* NDeltaMin_Q15, const int L) {
  for (int loops = 0; loops < 20; ++loops) {
    opus_int32 min_diff_Q15 = opus_int32_max;
    int I = 0;
    for (int i = 0; i <= L; ++i) {
      const opus_int32 diff_Q15 = (i < L ? NLSF_Q15[i] : 1 << 15) - (i ? NLSF_Q15[i - 1] : 0) - NDeltaMin_Q15[i];
      if (diff_Q15 < min_diff_Q15) {
        min_diff_Q15 = diff_Q15;
        I = i;
      }
    }
    if (min_diff_Q15 >= 0) {
      return;
    }
    if (I == 0) {
      NLSF_Q15[0] = NDeltaMin_Q15[0];
    } else if (I == L) {
      NLSF_Q15[L - 1] = (1 << 15) - NDeltaMin_Q15[L];
    } else {
      opus_int32 min_center_Q15 = NDeltaMin_Q15[I] >> 1;
      opus_int32 max_center_Q15 = (1 << 15) - (NDeltaMin_Q15[I] >> 1);
      for (int k = 0; k < I; ++k) {
        min_center_Q15 += NDeltaMin_Q15[k];
      }
      for (int k = L; k > I; --k) {
        max_center_Q15 -= NDeltaMin_Q15[k];
      }
      const auto center_freq_Q15 = static_cast<opus_int16>(std::clamp(rounded_rshift(static_cast<opus_int32>(NLSF_Q15[I - 1]) + NLSF_Q15[I], 1), min_center_Q15, max_center_Q15));
      NLSF_Q15[I - 1] = center_freq_Q15 - (NDeltaMin_Q15[I] >> 1);
      NLSF_Q15[I] = NLSF_Q15[I - 1] + NDeltaMin_Q15[I];
    }
  }
  for (int i = 1; i < L; ++i) {
    const auto value = NLSF_Q15[i];
    int position = i;
    for (; position > 0 && NLSF_Q15[position - 1] > value; --position) {
      NLSF_Q15[position] = NLSF_Q15[position - 1];
    }
    NLSF_Q15[position] = value;
  }
  for (int i = 0; i < L; ++i) {
    NLSF_Q15[i] = std::max(NLSF_Q15[i], saturate_int16_from_int32((i ? static_cast<opus_int32>(NLSF_Q15[i - 1]) : 0) + NDeltaMin_Q15[i]));
  }
  for (int i = L - 1; i >= 0; --i) {
    NLSF_Q15[i] = std::min(NLSF_Q15[i], static_cast<opus_int16>((i + 1 < L ? NLSF_Q15[i + 1] : 1 << 15) - NDeltaMin_Q15[i + 1]));
  }
}

template <bool Entropy, bool Prediction>
static void silk_NLSF_unpack(opus_int16* ec_ix, opus_uint8* pred_Q8, const silk_NLSF_CB_struct* codebook, int CB1_index) {
  static_assert(Entropy || Prediction);
  const auto* selector = codebook->ec_sel + CB1_index * codebook->order / 2;
  for (int i = 0; i < codebook->order; i += 2) {
    const opus_uint8 entry = *selector++;
    if constexpr (Entropy) {
      ec_ix[i] = ((entry >> 1) & 7) * (2 * 4 + 1);
      ec_ix[i + 1] = ((entry >> 5) & 7) * (2 * 4 + 1);
    }
    if constexpr (Prediction) {
      pred_Q8[i] = codebook->pred_Q8[i + (entry & 1) * (codebook->order - 1)];
      pred_Q8[i + 1] = codebook->pred_Q8[i + (((entry) >> (4)) & 1) * (codebook->order - 1) + 1];
    }
  }
}

constexpr auto silk_nlsf_quant_step_nb_mb_q16 = fixed_q<16>(0.18);

consteval auto make_silk_nlsf_levels(opus_int32 quant_step_Q16) -> std::array<opus_int16, 21> {
  std::array<opus_int16, 21> levels{};
  for (int i = -10; i <= 10; ++i)
    levels[static_cast<std::size_t>(i + 10)] = static_cast<opus_int16>(
        silk_mul_wb(wrap_shift_left(i, 10) + (i > 0 ? -fixed_q<10>(0.1) : (i < 0 ? fixed_q<10>(0.1) : 0)), quant_step_Q16));
  return levels;
}

constexpr auto silk_nlsf_levels_nb_mb = make_silk_nlsf_levels(silk_nlsf_quant_step_nb_mb_q16);
constexpr auto silk_nlsf_levels_wb = make_silk_nlsf_levels(fixed_q<16>(0.15));

[[nodiscard]] constexpr auto silk_nlsf_levels(int quant_step_Q16) noexcept -> const opus_int16* {
  return (quant_step_Q16 == silk_nlsf_quant_step_nb_mb_q16 ? silk_nlsf_levels_nb_mb : silk_nlsf_levels_wb).data() + 10;
}

static void silk_NLSF_decode(std::span<opus_int16, 16> pNLSF_Q15, std::span<opus_int8, 17> NLSFIndices, const silk_NLSF_CB_struct* psNLSF_CB) {
  opus_uint8 pred_Q8[16];
  silk_NLSF_unpack<false, true>(nullptr, pred_Q8, psNLSF_CB, NLSFIndices[0]);
  const auto* pCB_element = &psNLSF_CB->CB1_NLSF_Q8[NLSFIndices[0] * psNLSF_CB->order];
  const auto* pCB_Wght_Q9 = &psNLSF_CB->CB1_Wght_Q9[NLSFIndices[0] * psNLSF_CB->order];
  const std::span<const opus_int8, 16> indices = NLSFIndices.last<16>();
  const auto* levels_Q10 = silk_nlsf_levels(psNLSF_CB->quantStepSize_Q16);
  const opus_int16 order = psNLSF_CB->order;
  int index = order - 1;
  for (; index >= 0 && indices[index] == 0; --index) {
    pNLSF_Q15[index] = static_cast<opus_int16>(pCB_element[index] << 7);
  }
  opus_int16 residual_Q10 = 0;
  for (; index >= 0; --index) {
    residual_Q10 = static_cast<opus_int16>(levels_Q10[indices[index]] + silk_mul_i16_shift<8>(residual_Q10, pred_Q8[index]));
    const opus_int32 NLSF_Q15_tmp = wrap_shift_left(residual_Q10, 14) / pCB_Wght_Q9[index] + wrap_shift_left(pCB_element[index], 7);
    pNLSF_Q15[index] = static_cast<opus_int16>(std::clamp<opus_int32>(NLSF_Q15_tmp, 0, 32767));
  }
  silk_NLSF_stabilize(pNLSF_Q15.data(), psNLSF_CB->deltaMin_Q15, psNLSF_CB->order);
}

static opus_int32 silk_log2lin(const opus_int32 inLog_Q7) {
  opus_int32 out, frac_Q7;
  if (inLog_Q7 < 0) {
    return 0;
  } else if (inLog_Q7 >= 3967) {
    return opus_int32_max;
  }
  out = opus_int32{1} << (inLog_Q7 >> q7_shift);
  frac_Q7 = inLog_Q7 & 0x7F;
  const auto frac_term = parabolic_q7_term(frac_Q7, -174);
  if (inLog_Q7 < 2048) {
    out += static_cast<opus_int32>((static_cast<opus_int64>(out) * frac_term) >> q7_shift);
  } else {
    out += (out >> q7_shift) * frac_term;
  }
  return out;
}

[[nodiscard]] static constexpr auto silk_gain_index(opus_int8 previous, opus_int8 symbol, bool conditional) noexcept -> opus_int8 {
  int next;
  if (!conditional) {
    next = std::max<int>(symbol, previous - 16);
  } else {
    const int step = symbol - 4;
    const int threshold = 8 + previous;
    next = previous + (step > threshold ? 2 * step - threshold : step);
  }
  return static_cast<opus_int8>(std::clamp(next, 0, 63));
}

static void silk_gains_dequant(opus_int32 gain_Q16[4], const opus_int8 ind[4], opus_int8* prev_ind, const int conditional, const int nb_subfr) {
  for (int k = 0; k < nb_subfr; k++) {
    *prev_ind = silk_gain_index(*prev_ind, ind[k], k != 0 || conditional != 0);
    gain_Q16[k] = silk_log2lin(static_cast<opus_int32>((1907825LL * static_cast<opus_int16>(*prev_ind) >> 16) + 2090));
  }
}

[[nodiscard]] static auto silk_shifted_sum_sqr(std::span<const opus_int16> samples, const int shft, const opus_int32 initial = 0) noexcept
    -> opus_int32 {
  auto energy = initial;
  const auto count = samples.size();
  const auto even_count = count & ~std::size_t{1};
  for (std::size_t index = 0; index < even_count; index += 2) {
    const auto first = static_cast<opus_int32>(samples[index]);
    auto pair_energy = first * first;
    const auto second = static_cast<opus_int32>(samples[index + 1]);
    pair_energy = wrap_add(pair_energy, second * second);
    energy = wrap_add(energy, static_cast<opus_int32>(static_cast<opus_uint32>(pair_energy) >> shft));
  }
  if (even_count != count) {
    const auto tail = static_cast<opus_int32>(samples[even_count]);
    energy = wrap_add(energy, (tail * tail) >> shft);
  }
  return energy;
}

static void silk_sum_sqr_shift(opus_int32* energy, int* shift, const opus_int16* x, int len) {
  const std::span<const opus_int16> samples{x, static_cast<std::size_t>(len)};
  const auto initial_shift = 31 - silk_CLZ32(len);
  const auto initial_energy = silk_shifted_sum_sqr(samples, initial_shift, len);
  const auto shft = std::max(0, initial_shift + 3 - silk_CLZ32(initial_energy));
  *shift = shft;
  *energy = shft == initial_shift ? wrap_subtract(initial_energy, len) : silk_shifted_sum_sqr(samples, shft);
}

[[nodiscard]] static auto silk_stereo_pred_level_q13(const int coarse_index, const int fine_index) noexcept -> opus_int32 {
  const auto step = silk_mul_wb(silk_stereo_pred_quant_Q13[coarse_index + 1] - silk_stereo_pred_quant_Q13[coarse_index], 6554);
  return silk_stereo_pred_quant_Q13[coarse_index] +
         static_cast<opus_int32>(static_cast<opus_int16>(step)) * static_cast<opus_int32>(static_cast<opus_int16>(2 * fine_index + 1));
}

static void silk_stereo_dequant_pred(const silk_stereo_pred_indices& ix, opus_int32 pred_Q13[]) noexcept {
  for (int n = 0; n < 2; ++n) {
    pred_Q13[n] = silk_stereo_pred_level_q13(ix[n][0] + 3 * ix[n][2], ix[n][1]);
  }
  pred_Q13[0] -= pred_Q13[1];
}

static void silk_stereo_swap_history(std::array<opus_int16, 2>& history, opus_int16 x[], int frame_length) noexcept {
  std::memcpy(x, history.data(), static_cast<std::size_t>(2 * sizeof(opus_int16)));
  std::memcpy(history.data(), &x[frame_length], static_cast<std::size_t>(2 * sizeof(opus_int16)));
}

template <int Sign, typename SideQ8, typename Finish>
static void silk_stereo_predict_side(std::array<opus_int16, 2>& pred_prev_Q13, const opus_int32 pred_Q13[], const opus_int16 mid[], opus_int16 side[], int fs_kHz, int frame_length, SideQ8 side_Q8, Finish finish) {
  const opus_int32 denom_Q16 = (1 << 16) / (8 * fs_kHz);
  opus_int32 pred0_Q13 = Sign * pred_prev_Q13[0];
  opus_int32 pred1_Q13 = Sign * pred_prev_Q13[1];
  const opus_int32 delta0_Q13 = Sign * rounded_i16_product_shift<16>(pred_Q13[0] - pred_prev_Q13[0], denom_Q16);
  const opus_int32 delta1_Q13 = Sign * rounded_i16_product_shift<16>(pred_Q13[1] - pred_prev_Q13[1], denom_Q16);
  const auto predict = [&](int n, auto interpolating) {
    const auto sum = silk_mla_wb(side_Q8(side[n + 1], interpolating), wrap_shift_left(mid[n] + 2 * mid[n + 1] + mid[n + 2], 9), pred0_Q13);
    side[n + 1] = rounded_rshift_to_int16<8>(silk_mla_wb(sum, wrap_shift_left(mid[n + 1], 11), pred1_Q13));
    finish(n);
  };
  for (int n = 0; n < 8 * fs_kHz; ++n) {
    pred0_Q13 += delta0_Q13;
    pred1_Q13 += delta1_Q13;
    predict(n, std::true_type{});
  }
  pred0_Q13 = Sign * pred_Q13[0];
  pred1_Q13 = Sign * pred_Q13[1];
  for (int n = 8 * fs_kHz; n < frame_length; ++n) {
    predict(n, std::false_type{});
  }
  pred_prev_Q13[0] = static_cast<opus_int16>(pred_Q13[0]);
  pred_prev_Q13[1] = static_cast<opus_int16>(pred_Q13[1]);
}

static void silk_stereo_MS_to_LR(stereo_dec_state* state, opus_int16 x1[], opus_int16 x2[], const opus_int32 pred_Q13[], int fs_kHz, int frame_length) {
  silk_stereo_swap_history(state->sSide, x2, frame_length);
  const auto reconstruct = [&](int index) {
    if (index == 0) {
      return;
    }
    const opus_int32 sum = x1[index] + static_cast<opus_int32>(x2[index]);
    const opus_int32 diff = x1[index] - static_cast<opus_int32>(x2[index]);
    x1[index] = saturate_int16_from_int32(sum);
    x2[index] = saturate_int16_from_int32(diff);
  };
  const auto side_Q8 = [](opus_int32 side, auto) {
    return wrap_shift_left(side, 8);
  };
  silk_stereo_predict_side<1>(state->pred_prev_Q13, pred_Q13, x1, x2, fs_kHz, frame_length, side_Q8, reconstruct);
  reconstruct(frame_length);
}

[[nodiscard]] static constexpr auto silk_pitch_contour_icdf(const int fs_kHz, const int nb_subfr) noexcept -> std::span<const opus_uint8> {
  if (fs_kHz == 8) {
    return nb_subfr == 4 ? std::span<const opus_uint8>{silk_pitch_contour_NB_iCDF}
                         : std::span<const opus_uint8>{silk_pitch_contour_10_ms_NB_iCDF};
  }
  return nb_subfr == 4 ? std::span<const opus_uint8>{silk_pitch_contour_iCDF} : std::span<const opus_uint8>{silk_pitch_contour_10_ms_iCDF};
}

[[nodiscard]] static constexpr auto silk_pitch_lag_low_bits_icdf(const int fs_kHz) noexcept -> const opus_uint8* {
  return fs_kHz == 16   ? silk_uniform8_iCDF.data()
         : fs_kHz == 12 ? silk_uniform6_iCDF.data()
                        : silk_uniform4_iCDF.data();
}

[[nodiscard]] constexpr auto silk_nlsf_codebook_for_fs(const int fs_kHz) noexcept -> const silk_NLSF_CB_struct* {
  return fs_kHz == 8 || fs_kHz == 12 ? &silk_NLSF_CB_NB_MB : &silk_NLSF_CB_WB;
}

[[nodiscard]] constexpr auto silk_nlsf_cb1_icdf(const silk_NLSF_CB_struct* cb, const int signalType) noexcept -> const opus_uint8* {
  return cb->CB1_iCDF + (signalType >> 1) * silk_nlsf_cb1_vectors;
}

static void silk_PLC_Reset(silk_decoder_state* psDec) {
  psDec->sPLC.pitchL_Q8 = wrap_shift_left(psDec->frame_length, 8 - 1);
  psDec->sPLC.prevGain_Q16[0] = 1 << 16;
  psDec->sPLC.prevGain_Q16[1] = 1 << 16;
  psDec->sPLC.pitch_history.fill(0);
  psDec->sPLC.pitch_history_index = 0;
  psDec->sPLC.subfr_length = 20;
  psDec->sPLC.nb_subfr = 2;
}
static void silk_stereo_LR_to_MS(stereo_enc_state* state, opus_int16 x1[], opus_int16 x2[], silk_stereo_pred_indices& ix, opus_uint8* mid_only_flag, opus_int32 mid_side_rates_bps[], opus_int32 total_rate_bps, int prev_speech_act_Q8, bool allow_low_activity_collapse, int toMono, int preserve_stereo, int fs_kHz, int frame_length, bool projected = false);
constexpr int silk_ltp_order = 5;
constexpr int silk_ltp_matrix_values = silk_ltp_order * (silk_ltp_order + 1) / 2;
constexpr int silk_ltp_row_offset(int row) noexcept {
  return row * (2 * silk_ltp_order + 1 - row) / 2;
}

static opus_int32 silk_lin2log(const opus_int32 inLin);
static void silk_control_SNR(silk_encoder_state* psEncC, opus_int32 TargetRate_bps);
struct silk_shape_state_FLP {
  opus_int8 LastGainIndex;
  float HarmShapeGain_smth, Tilt_smth;
};

template <int Q> static void silk_Q_to_FLP(float*, const opus_int16*, int);
struct silk_sample_history {
  std::array<opus_int16, 720> samples{};
  std::array<opus_uint8, 36> tags{};

  void unpack(float* values, std::size_t count) const noexcept {
    silk_Q_to_FLP<0>(values, samples.data(), static_cast<int>(count));
    for (std::size_t byte = 0; byte < count / 20; ++byte) {
      const auto bits = tags[byte];
      if (bits == 0)
        continue;
      for (unsigned lane = 0; lane < 4; ++lane) {
        const auto tag = (bits >> (2 * lane)) & 3;
        if (tag == 1)
          values[5 * (4 * byte + lane)] += 1e-6f;
        else if (tag == 2)
          values[5 * (4 * byte + lane)] -= 1e-6f;
      }
    }
  }
  void write(const opus_int16* values, std::size_t offset, std::size_t count) noexcept {
    copy_n_items(values, count, samples.data() + offset);
    zero_n_items(tags.data() + offset / 20, count / 20);
  }
  void commit(const opus_int16* values, std::size_t frame, std::size_t history) noexcept {
    const auto append = [&](std::size_t count, std::size_t retained) {
      const auto carry = retained - count;
      std::memmove(samples.data(), samples.data() + count, carry * sizeof(opus_int16));
      std::memmove(tags.data(), tags.data() + count / 20, carry / 20);
      write(values, carry, count);
      for (unsigned i = 0; i < 8; ++i) {
        const auto index = carry + i * (count >> 3);
        tags[index / 20] |= static_cast<opus_uint8>(((i & 2) == 0 ? 1U : 2U) << (2 * ((index / 5) % 4)));
      }
      copy_n_items(values, count, samples.data() + retained);
      copy_n_items(tags.data() + carry / 20, count / 20, tags.data() + retained / 20);
    };
    if (frame == 320 && history == 400)
      append(320, 400);
    else
      append(frame, history);
  }
};
static_assert(sizeof(silk_sample_history) == 1476);

struct silk_encoder_state_FLP {
  silk_encoder_state sCmn;
  silk_shape_state_FLP sShape;
  float LTPCorr;
  silk_sample_history x_buf;
};

struct silk_encoder_control_FLP {
  float Gains[4], PredCoef[2][16], LTPCoef[5 * 4], AR[4 * 24], LF_MA_shp[4], LF_AR_shp[4], Tilt[4], HarmShapeGain[4], Lambda, input_quality,
      coding_quality, predGain, LTPredCodGain, ResNrg[4];
  int pitchL[4];
  opus_int32 GainsUnq_Q16[4];
  int lastGainIndexPrev;
};

struct silk_encoder {
  stereo_enc_state sStereo;
  silk_lbrr_state* lbrr;
  opus_int32 nBitsExceeded;
  int nChannelsAPI, nChannelsInternal, nPrevChannelsInternal, timeSinceSwitchAllowed_ms, allowBandwidthSwitch, prev_decode_only_middle;
};

[[nodiscard]] static inline auto silk_encoder_channel_states(silk_encoder* encoder) noexcept -> silk_encoder_state_FLP* {
  return offset_ptr<silk_encoder_state_FLP>(encoder, align(sizeof(silk_encoder)));
}
static void silk_init_encoder(silk_encoder_state_FLP* psEnc);

struct StereoWidthState {
  opus_val32 XX, XY, YY;
  opus_val16 smoothed_width;
  opus_val16 max_follower;
};

enum class VoiceDenoiseModel : opus_uint8 {
  undecided,
  conservative,
  broadband
};

struct VoiceDenoiseState {
  std::array<opus_val32, 2> lowpass;
  opus_val32 previous_high_energy;
  std::array<opus_val32, 3> noise_energy;
  std::array<opus_val16, 3> gain, target_gain;
  opus_val16 confidence;
  int evidence_samples, hold_samples;
  bool initialized;
  VoiceDenoiseModel model;
  opus_val32 noise_variance;
  opus_res companion_input;
  bool companion_initialized;
};

static void reset_voice_denoise_state(VoiceDenoiseState& state) noexcept {
  state = {.gain = {1, 1, 1}, .target_gain = {1, 1, 1}};
}

struct voice_hum_filter {
  std::array<float, 40> means;
  int used, partial, held;
  float sum, hz;
  std::array<std::array<float, 2>, 2> memory;
};

struct voice_conditioning_channel {
  opus_val32 raw_dc_memory, hp_dc_memory;
  opus_val32 cond_lf_state, cond_dc_state, cond_score, cond_mix;
  opus_val32 cond_mid_hp, cond_mid_hp2, cond_mid_lp;
  opus_val32 cue_lf_ref;
  int cue_provisional, cue_dc_seen;
  opus_val32 cue_dc_idle;
  opus_int64 cue_provisional_run, cue_adapt_count, cue_consec;
  opus_val64 cue_adapt_sum;
  opus_int64 cue_run, cue_unknown_run, cue_floor_hold, cue_strict_run, cue_adapt_run, cue_rumble_consec;
  int cond_started, cue_dirty, cond_init_done, cue_released;
};

struct OpusEncoder {
  classical_leak_state classical_leak;
  opus_uint16 celt_enc_offset, silk_enc_offset;
  silk_EncControlStruct silk_mode;
  int application, channels;
  opus_int16 delay_compensation, encoder_buffer;
  opus_int32 Fs;
  int use_vbr, vbr_constraint;
  opus_int32 user_bitrate_bps;
  int use_dtx;
  opus_int32 bitrate_bps;
  opus_int32 vbr_budget_reservoir_bits;
  opus_int16 stream_channels;
  opus_int16 hybrid_stereo_width_Q14;
  opus_uint16 vbr_target_remainder;
  opus_uint8 stereo_similarity_ms_Q1;
  opus_uint8 stereo_recovery_frames;
  opus_int32 variable_HP_smth2_Q15;
  opus_val16 prev_HB_gain;
  opus_val32 hp_mem[4];
  int mode, prev_mode, prev_channels, prev_framesize, bandwidth, auto_bandwidth, silk_bw_switch, lightweight_voice_score_Q7,
      lightweight_music_score_Q7, lightweight_vad_score_Q7, lightweight_analysis_frames;
  int lightweight_harmonic_music_Q7, lightweight_high_z_tonal_Q7, audio_preprocess_mode, audio_preprocess_hold;
  int centred_harmonic_music_Q7;
  bool centred_counter_evidence, harmonic_lower_arm, plucked_lower_arm;
  int preprocess_filter_state;
  StereoWidthState width_mem;
  opus_val32 peak_signal_energy;
  opus_int32 rate_servo_bits;
  std::array<voice_conditioning_channel, 2> conditioning;
  voice_hum_filter hum;
  opus_uint32 rangeFinal;
  int nb_no_activity_ms_Q1;
  bool previous_frame_omitted;
  opus_val32 dtx_smoothed_energy;
  int voip_noise_confidence_Q7;
  VoiceDenoiseState* voice_denoise;
};
static_assert(std::is_standard_layout_v<OpusEncoder>);

[[nodiscard]] static auto next_vbr_target_bits(OpusEncoder* st, int frame_size) noexcept -> opus_int32 {
  const auto numerator = static_cast<opus_int64>(st->bitrate_bps) * frame_size + st->vbr_target_remainder;
  st->vbr_target_remainder = static_cast<opus_uint16>(numerator % st->Fs);
  return static_cast<opus_int32>(numerator / st->Fs);
}

[[nodiscard]] static auto rate_servo_enabled(const OpusEncoder* st) noexcept -> bool {
  return st->application == OPUS_APPLICATION_VOIP && st->use_vbr && st->user_bitrate_bps > 0 && st->mode != opus_mode_silk_only;
}

[[nodiscard]] static inline auto encoder_silk_state(OpusEncoder* st) noexcept -> silk_encoder* {
  return offset_ptr<silk_encoder>(st, st->silk_enc_offset);
}

static void reset_vbr_budget(OpusEncoder* st) noexcept {
  if (st->prev_mode != 0 && encoder_uses_silk(st->application)) {
    auto* encoder = encoder_silk_state(st);
    if (encoder->lbrr != nullptr)
      for (auto& channel : encoder->lbrr->channels)
        channel.enabled |= 4;
  }
  st->vbr_budget_reservoir_bits = 0;
  st->vbr_target_remainder = 0;
}

[[nodiscard]] static constexpr auto encoder_delay_buffer_count(int channels, int application) noexcept -> std::size_t {
  return encoder_uses_silk(application) ? static_cast<std::size_t>(480 * channels) : 0;
}

[[nodiscard]] static constexpr auto encoder_silk_offset(int channels, int application) noexcept -> int {
  return align(sizeof(OpusEncoder)) + align(static_cast<int>(encoder_delay_buffer_count(channels, application) * sizeof(opus_res)));
}

[[nodiscard]] static constexpr auto encoder_celt_offset(int channels, int application) noexcept -> int {
  return encoder_silk_offset(channels, application) + (encoder_uses_silk(application) ? align(silk_encoder_get_size(channels)) : 0);
}

[[nodiscard]] static inline auto encoder_delay_buffer(OpusEncoder* st) noexcept -> opus_res* {
  return offset_ptr<opus_res>(st, align(sizeof(OpusEncoder)));
}

[[nodiscard]] static inline auto encoder_celt_state(OpusEncoder* st) noexcept -> CeltEncoderInternal* {
  return offset_ptr<CeltEncoderInternal>(st, st->celt_enc_offset);
}

[[nodiscard]] static auto ensure_encoder_lbrr_state(OpusEncoder* st) noexcept -> bool {
  if (!encoder_uses_silk(st->application)) {
    return true;
  }
  auto* silk_enc = encoder_silk_state(st);
  if (silk_enc->lbrr == nullptr) {
    silk_enc->lbrr = static_cast<silk_lbrr_state*>(std::calloc(1, sizeof(silk_lbrr_state)));
    if (silk_enc->lbrr != nullptr && st->prev_mode != 0)
      for (auto& channel : silk_enc->lbrr->channels)
        channel.enabled = 4;
  }
  return silk_enc->lbrr != nullptr;
}

static void reset_signal_bandwidth(CeltEncoderInternal* celt_enc) noexcept {
  celt_enc->intensity_history = celt_enc->intensity;
  std::fill_n(celt_enc->signal_bw_retained, signal_bw_retained_bands, signal_bw_retained_inactive);
  celt_enc->signal_bw_temporal = {};
}

static void reset_encoder_silk_state(OpusEncoder* st) {
  auto* silk_enc = encoder_silk_state(st);
  auto* lbrr = silk_enc->lbrr;
  *silk_enc = {.lbrr = lbrr, .nChannelsAPI = 1, .nChannelsInternal = 1};
  for (int n = 0; n < st->channels; n++)
    silk_init_encoder(&silk_encoder_channel_states(silk_enc)[n]);
  if (lbrr != nullptr) {
    zero_object(*lbrr);
  }
}

constexpr std::array<opus_uint16, 8> voice_bandwidth_thresholds_common{9000, 700, 9000, 700, 13500, 1000, 14000, 2000};
constexpr std::array<opus_uint16, 8> music_bandwidth_thresholds_common{9000, 700, 9000, 700, 11000, 1000, 12000, 2000};
constexpr opus_int32 stereo_voice_threshold = 19000;
constexpr opus_int32 stereo_music_threshold = 17000;
constexpr opus_int32 mono_voice_mode_threshold = 64000;
constexpr opus_int32 stereo_voice_mode_threshold = 44000;
constexpr opus_int32 music_mode_threshold = 10000;
constexpr int audio_preprocess_music = 0;
constexpr int audio_preprocess_speech = 1;
constexpr int audio_preprocess_warmup_frames = 12;
constexpr int audio_preprocess_hold_frames = 50;
constexpr int stereo_preservation_probe_frames = 8;
constexpr int quiet_tonal_bypass_hold_frames = 250;
constexpr int tonal_confirmation_frames = 3;
constexpr int preprocess_filter_general_audio = -2;
constexpr int preprocess_filter_stable_tonal = -1;
constexpr int silk_preserve_stereo_bias = 1;
constexpr int silk_preserve_stereo_force = 2;
static inline void set_ref_encoder_defaults(OpusEncoder* st) {
  st->hybrid_stereo_width_Q14 = 1 << 14;
  st->prev_HB_gain = 1.0f;
  st->variable_HP_smth2_Q15 = silk_log_60_q15;
  st->mode = opus_mode_hybrid;
  st->bandwidth = 1105;
  st->audio_preprocess_hold = audio_preprocess_warmup_frames;
}

static unsigned char gen_toc(int mode, int framerate, int bandwidth, int channels) {
  const int period = std::bit_width(static_cast<unsigned>((399 + framerate) / framerate - 1));
  const int config = mode == opus_mode_silk_only   ? ((bandwidth - 1101) << 5) | ((period - 2) << 3)
                     : mode == opus_mode_celt_only ? 0x80 | (std::max(0, bandwidth - 1102) << 5) | (period << 3)
                                                   : 0x60 | ((bandwidth - 1104) << 4) | ((period - 2) << 3);
  return static_cast<unsigned char>(config | ((channels == 2) << 2));
}

template <int Channels> static void dc_reject(const opus_val16* in, opus_val16* out, opus_val32* hp_mem, int len, opus_int32 Fs) {
  const float coef = 6.3f * 3 / Fs;
  std::array<float, Channels> memory;
  for (int channel = 0; channel < Channels; ++channel) {
    memory[channel] = hp_mem[2 * channel];
  }
  const float feedback = 1 - coef;
  for (int i = 0; i < len; ++i) {
    for (int channel = 0; channel < Channels; ++channel) {
      const auto index = Channels * i + channel;
      const float sample = in[index];
      out[index] = sample - memory[channel];
      memory[channel] = coef * sample + 1e-30f + feedback * memory[channel];
    }
  }
  for (int channel = 0; channel < Channels; ++channel) {
    hp_mem[2 * channel] = zero_tiny_float_mem(memory[channel]);
  }
}

template <typename Apply>
static void fade_frames(opus_val16 first_gain, opus_val16 final_gain, int frame_size, opus_int32 Fs, Apply&& apply) {
  const int step = std::max(1, static_cast<int>(48000 / Fs));
  const int overlap = celt_default_overlap / step;
  int frame = 0;
  for (; frame < overlap; ++frame) {
    const auto& fade = celt_tables.comb_fade[frame * step];
    apply(frame, fade[0] * final_gain + fade[1] * first_gain);
  }
  for (; frame < frame_size; ++frame) {
    apply(frame, final_gain);
  }
}

static void stereo_fade(opus_res* pcm, int width1_Q14, int width2_Q14, int frame_size, opus_int32 Fs) {
  fade_frames(1.0f - width1_Q14 * (1.f / 16384), 1.0f - width2_Q14 * (1.f / 16384), frame_size, Fs, [&](int frame, opus_val16 gain) {
    const int index = frame * 2;
    const opus_val32 difference = gain * .5f * (pcm[index] - pcm[index + 1]);
    pcm[index] -= difference;
    pcm[index + 1] += difference;
  });
}

static void gain_fade(opus_res* pcm, opus_val16 g1, opus_val16 g2, int frame_size, int channels, opus_int32 Fs) {
  fade_frames(g1, g2, frame_size, Fs, [&](int frame, opus_val16 gain) {
    const int offset = frame * channels;
    for (int channel = 0; channel < channels; ++channel) {
      pcm[offset + channel] = gain * pcm[offset + channel];
    }
  });
}

static opus_int32 user_bitrate_to_bitrate(OpusEncoder* st, int frame_rate, int max_data_bytes) {
  const opus_int32 user_bitrate = st->user_bitrate_bps == -1000 ? 60 * frame_rate + st->Fs * st->channels
                                  : st->user_bitrate_bps == -1  ? 1500000
                                                                : st->user_bitrate_bps;
  return std::min(user_bitrate, bits_to_bitrate_for_frame_rate(max_data_bytes * 8, frame_rate));
}

static opus_int32 frame_size_select(opus_int32 frame_size, opus_int32 Fs) {
  const auto samples = static_cast<opus_int64>(frame_size);
  const auto scaled_by_50 = 50 * samples;
  const bool supported = 400 * samples == Fs || 200 * samples == Fs || 100 * samples == Fs || scaled_by_50 == Fs || 25 * samples == Fs ||
                         scaled_by_50 == 3 * Fs || scaled_by_50 == 4 * Fs || scaled_by_50 == 5 * Fs || scaled_by_50 == 6 * Fs;
  return supported ? frame_size : -1;
}

struct frame_activity_metrics {
  int is_silence;
  opus_val32 energy;
  opus_val32 mono_diff_ratio, mono_zero_cross_rate, stereo_coherence;
  bool stereo_shape_match, silent_input;
};

template <bool MeasureWidth = false>
static frame_activity_metrics measure_frame_activity(const opus_res* pcm, int frame_size, int channels, int lsb_depth,
                                                     StereoWidthState* width_mem = nullptr, opus_val16* stereo_width = nullptr,
                                                     opus_int32 sample_rate = 48000) {
  opus_val32 energy = 0, sample_max = 0, xx = 0, xy = 0, yy = 0;
  opus_val64 mono_energy = 0, mono_diff_energy = 0;
  opus_val32 right_difference_energy = 0, left_difference_energy = 0;
  opus_val32 previous_mono = pcm[0];
  opus_val32 previous_left = 0, previous_right = 0;
  int zero_crossings = 0;
  for (int i = 0; i < frame_size; ++i) {
    const auto left = pcm[i * channels];
    const auto right = pcm[i * channels + channels - 1];
    const auto mono = channels == 1 ? left : .5f * (left + right);
    energy += channels == 1 ? left * left : left * left + right * right;
    sample_max = std::max(sample_max, channels == 1 ? std::abs(left) : std::max(std::abs(left), std::abs(right)));
    mono_energy += static_cast<opus_val64>(mono) * mono;
    if (i != 0) {
      zero_crossings += (mono >= 0) != (previous_mono >= 0);
      const auto delta = mono - previous_mono;
      mono_diff_energy += static_cast<opus_val64>(delta) * delta;
    }
    previous_mono = mono;
    if constexpr (MeasureWidth) {
      xx += left * left;
      xy += left * right;
      yy += right * right;
      if (i != 0) {
        const auto right_delta = right - previous_right;
        right_difference_energy += right_delta * right_delta;
        const auto left_delta = left - previous_left;
        left_difference_energy += left_delta * left_delta;
      }
      previous_left = left;
      previous_right = right;
    }
  }
  float predictability = -1;
  bool shape_match = false;
  if constexpr (MeasureWidth) {
    const auto frame_rate = static_cast<opus_val16>(sample_rate / frame_size);
    const auto alpha = 25.0f / std::max<opus_val16>(50, frame_rate);
    if (!(xx < 1e9f) || !(yy < 1e9f)) {
      xy = xx = yy = 0;
    }
    width_mem->XX += alpha * (xx - width_mem->XX);
    width_mem->XY = (1.0f - alpha) * width_mem->XY + alpha * xy;
    width_mem->YY += alpha * (yy - width_mem->YY);
    width_mem->XX = std::max(0.f, width_mem->XX);
    width_mem->XY = std::max(0.f, width_mem->XY);
    width_mem->YY = std::max(0.f, width_mem->YY);
    if (std::max(width_mem->XX, width_mem->YY) > 8e-4f) {
      const auto sqrt_xx = static_cast<opus_val16>(std::sqrt(width_mem->XX));
      const auto sqrt_yy = static_cast<opus_val16>(std::sqrt(width_mem->YY));
      const auto fourth_xx = static_cast<opus_val16>(std::sqrt(sqrt_xx));
      const auto fourth_yy = static_cast<opus_val16>(std::sqrt(sqrt_yy));
      width_mem->XY = std::min(width_mem->XY, sqrt_xx * sqrt_yy);
      const auto correlation = width_mem->XY / (1e-15f + sqrt_xx * sqrt_yy);
      const auto level_difference = std::abs(fourth_xx - fourth_yy) / (1e-15f + fourth_xx + fourth_yy);
      const auto decorrelation = static_cast<opus_val16>(std::sqrt(1.f - correlation * correlation));
      const auto width = std::min(1.0f, decorrelation) * level_difference;
      width_mem->smoothed_width += (width - width_mem->smoothed_width) / frame_rate;
      width_mem->max_follower = std::max(width_mem->max_follower - 0.02f / frame_rate, width_mem->smoothed_width);
    }
    *stereo_width = std::min(1.0f, 20.0f * width_mem->max_follower);
    const float left_shape = left_difference_energy / (xx + 1e-20f);
    const float right_shape = right_difference_energy / (yy + 1e-20f);
    if (xx * yy > 1e-20f) {
      predictability = std::clamp(xy * xy / (xx * yy), 0.f, 1.f);
      const float rate_scale = 48000.f / sample_rate;
      shape_match = 8.f * std::abs(left_shape - right_shape) <= left_shape + right_shape && left_shape + right_shape < .03f * rate_scale * rate_scale;
    }
  }
  const auto sample_count = frame_size * channels;
  return {sample_max <= static_cast<opus_val16>(1) / (1 << lsb_depth), energy / sample_count,
          static_cast<opus_val32>(mono_diff_energy / (mono_energy + 1e-12f)),
          static_cast<opus_val32>(zero_crossings) / std::max(1, frame_size - 1), predictability, shape_match, sample_max == 0};
}

static int compute_silk_rate_for_hybrid(int rate, int bandwidth, int vbr, int channels, bool fec) {
  rate /= channels;
  const auto& rate_table = fec ? hybrid_fec_rate_table : hybrid_rate_table;
  const auto upper = std::find_if(rate_table.begin() + 1, rate_table.end(), [rate](const hybrid_rate_entry& entry) {
    return entry.threshold > rate;
  });
  const auto& lower = *(upper - 1);
  int silk_rate = upper == rate_table.end()
                      ? lower.rate + (rate - lower.threshold) / 2
                      : (lower.rate * (upper->threshold - rate) + upper->rate * (rate - lower.threshold)) / (upper->threshold - lower.threshold);
  if (!vbr) {
    silk_rate += 100;
  }
  if (bandwidth == 1104) {
    silk_rate += 300;
  }
  silk_rate *= channels;
  if (channels == 2 && rate >= 12000) {
    silk_rate -= 1000;
  }
  return silk_rate;
}

[[nodiscard]] static auto decide_fec(const silk_EncControlStruct& control, int mode, int& bandwidth, opus_int32 rate) noexcept -> int {
  if (!control.useInBandFEC || control.packetLossPercentage == 0 || mode == opus_mode_celt_only) {
    return 0;
  }
  const int original_bandwidth = bandwidth;
  while (bandwidth >= 1101) {
    const auto index = static_cast<std::size_t>(2 * (bandwidth - 1101));
    auto threshold = static_cast<opus_int32>(fec_thresholds[index]);
    const auto hysteresis = static_cast<opus_int32>(fec_thresholds[index + 1]);
    threshold += control.LBRR_coded ? -hysteresis : hysteresis;
    if (bandwidth != 1101 || control.packetLossPercentage < 10) {
      threshold = threshold * (125 - std::min(control.packetLossPercentage, 25)) / 100;
    }
    if (rate > threshold) {
      return 1;
    }
    if (control.packetLossPercentage <= 5 || bandwidth == 1101) {
      break;
    }
    --bandwidth;
  }
  bandwidth = original_bandwidth;
  return 0;
}

static opus_int32 compute_equiv_rate(opus_int32 bitrate, int channels, int frame_rate, int vbr, int mode, int complexity, int loss) {
  opus_int32 equiv = bitrate;
  if (frame_rate > 50) {
    equiv -= (40 * channels + 20) * (frame_rate - 50);
  }
  if (!vbr) {
    equiv -= equiv / 12;
  }
  equiv = equiv * (90 + complexity) / 100;
  if (mode == opus_mode_silk_only || mode == opus_mode_hybrid) {
    if (complexity < 2) {
      equiv = equiv * 4 / 5;
    }
    equiv -= equiv * loss / (6 * loss + 10);
  } else if (mode == opus_mode_celt_only) {
    if (complexity < 5) {
      equiv = equiv * 9 / 10;
    }
  } else {
    equiv -= equiv * loss / (12 * loss + 20);
  }
  return equiv;
}

constexpr int lightweight_analysis_frame_limit = 127;

constexpr opus_int32 voip_voice_low_band_keep_min_bps = 16000;
constexpr opus_int32 voip_noisy_voice_low_band_min_bps = 22000;
constexpr opus_val32 voip_noisy_voice_energy_max = 0.001f;
constexpr opus_val32 voip_noisy_voice_diff_ratio_min = 0.18f;
constexpr opus_val32 voip_noisy_voice_zero_cross_min = 0.14f;
constexpr opus_val16 voip_noisy_voice_smoothing = 0.18f;
constexpr int voip_noise_confidence_apply_Q7 = 90;
constexpr opus_val32 voip_quiet_hissy_voice_diff_ratio_min = 0.40f;
constexpr opus_val16 voip_quiet_hissy_voice_low_band_keep = 0.50f;
constexpr opus_val16 voip_mid_diff_voice_low_band_keep = 0.42f;

[[nodiscard]] static constexpr bool is_sparse_high_z_tonal_frame(const frame_activity_metrics& metrics) noexcept {
  return metrics.energy > 1e-5f && metrics.mono_diff_ratio > .40f && metrics.mono_zero_cross_rate > .20f;
}

static inline opus_val16 tone_detect(const celt_sig* x, int N, opus_val32* toneishness, opus_int32 Fs);

static void update_lightweight_voice_estimate(OpusEncoder* st, opus_val16 stereo_width, const frame_activity_metrics& frame_metrics, const opus_res* raw_pcm, int raw_frame_size) noexcept {
  const auto track_score = [](int score, bool detected, int attack, int release_Q7) noexcept {
    score = detected ? score + std::max(1, (115 - score) / attack) : (score * release_Q7) >> 7;
    return std::clamp(score, 0, 115);
  };
  auto& voice_score = st->lightweight_voice_score_Q7;
  auto& music_score = st->lightweight_music_score_Q7;
  auto& vad_score = st->lightweight_vad_score_Q7;
  st->lightweight_analysis_frames = std::min(st->lightweight_analysis_frames + 1, lightweight_analysis_frame_limit);
  const bool stereo_music = st->channels == 2 && stereo_width > .05f;
  const bool active = !frame_metrics.is_silence && frame_metrics.energy > 1e-7f;
  const auto diff = frame_metrics.mono_diff_ratio;
  const auto zcr = frame_metrics.mono_zero_cross_rate;
  const bool high_z_shape = active && is_sparse_high_z_tonal_frame(frame_metrics);
  const bool harmonic_shape = active && diff < .025f && zcr < .075f;
  bool tone_supported = st->application != OPUS_APPLICATION_VOIP || st->channels != 1;
  if (!tone_supported && (high_z_shape || harmonic_shape)) {
    opus_val32 toneishness = 0;
    tone_detect(raw_pcm, raw_frame_size, &toneishness, st->Fs);
    tone_supported = toneishness >= .98f;
  }
  const bool high_z = high_z_shape && tone_supported;
  const bool sustained_harmonic = harmonic_shape && tone_supported;
  const bool speech_activity = active && diff > .006f && diff < .12f && zcr > .018f && zcr < .18f && !sustained_harmonic;
  auto& harmonic_music = st->lightweight_harmonic_music_Q7;
  harmonic_music = track_score(harmonic_music, sustained_harmonic, 8, 104);
  if (st->channels == 1 && st->application == OPUS_APPLICATION_AUDIO) {
    // The same harmonic shape measured about the frame mean, used only by the mono music lower arm. A DC offset inflates the
    // energy that normalises the (DC-free) derivative and hides zero crossings, and an exact constant passes as a perfect
    // low-pass shape, so harmonic_music can saturate on a DC pedestal alone.
    double sum = 0;
    for (int i = 0; i < raw_frame_size; ++i) {
      sum += raw_pcm[i];
    }
    const double mean = sum / raw_frame_size;
    double centred_energy = 0, diff_energy = 0;
    int crossings = 0;
    for (int i = 0; i < raw_frame_size; ++i) {
      const double centred = raw_pcm[i] - mean;
      centred_energy += centred * centred;
      if (i != 0) {
        const double delta = static_cast<double>(raw_pcm[i]) - raw_pcm[i - 1];
        diff_energy += delta * delta;
        crossings += (centred >= 0) != (raw_pcm[i - 1] - mean >= 0);
      }
    }
    const bool centred_active = !frame_metrics.is_silence && centred_energy > 1e-7 * raw_frame_size;
    const bool centred_shape = centred_active && diff_energy < .025 * (centred_energy + 1e-12) && crossings < .075 * (raw_frame_size - 1);
    st->centred_harmonic_music_Q7 = track_score(st->centred_harmonic_music_Q7, centred_shape, 8, 104);
    st->centred_counter_evidence = centred_active && !centred_shape;
  }
  auto& high_z_tonal = st->lightweight_high_z_tonal_Q7;
  high_z_tonal = track_score(high_z_tonal, high_z, 4, high_z_tonal > 64 && st->bitrate_bps < 40000 ? 124 : 104);
  vad_score = track_score(vad_score, speech_activity, 4, 112);
  voice_score = track_score(voice_score, speech_activity && !stereo_music, st->bitrate_bps < 40000 && vad_score > 64 ? 4 : 5,
                            sustained_harmonic ? 112 : 126);
  music_score = track_score(music_score, stereo_music || sustained_harmonic || high_z, 8, 112);
}

static void update_voip_noise_confidence(OpusEncoder* st, const frame_activity_metrics& metrics) noexcept {
  if (st->channels != 1) {
    return;
  }
  auto& confidence = st->voip_noise_confidence_Q7;

  const bool broadband_noise = !metrics.is_silence && metrics.energy > 1e-7f && metrics.energy < .03f && metrics.mono_diff_ratio > .40f &&
                               metrics.mono_zero_cross_rate > .22f;
  if (broadband_noise) {
    const int raised = std::min(115, confidence + std::max(1, (115 - confidence) >> 2));
    confidence = raised >= 64 ? 115 : raised;
  } else {
    confidence = std::max(0, confidence - 4);
  }
}

[[nodiscard]] static bool stereo_downmix_leaks_audible_energy(const opus_res* pcm, int frame_size) noexcept {
  if (pcm == nullptr || frame_size != 960)
    return false;

  static const auto basis = [] {
    std::array<std::array<double, 16>, 16> c{};
    std::array<double, 16> w{};
    double sq = 0.0;
    for (int n = 0; n < 16; ++n) {
      w[n] = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * n / 15.0);
      sq += w[n] * w[n];
    }
    const double g = 0.25 / std::sqrt(sq / 16.0);
    for (int k = 0; k < 16; ++k) {
      const double s = (k == 0 ? std::sqrt(1.0 / 16.0) : std::sqrt(2.0 / 16.0)) * g;
      for (int n = 0; n < 16; ++n)
        c[k][n] = s * w[n] * std::cos(std::numbers::pi * k * (2 * n + 1) / 32.0);
    }
    return c;
  }();

  std::array<double, 16> el{}, er{}, em{};
  for (int b = 0; b < 15; ++b) {
    std::array<double, 16> l, r;
    const opus_res* p = pcm + b * 128;
    for (int n = 0; n < 16; ++n, p += 8) {
      l[n] = static_cast<double>(p[0]) + p[2] + p[4] + p[6];
      r[n] = static_cast<double>(p[1]) + p[3] + p[5] + p[7];
    }
    for (int k = 0; k < 16; ++k) {
      double xl = 0.0, xr = 0.0;
      for (int n = 0; n < 16; ++n) {
        xl += basis[k][n] * l[n];
        xr += basis[k][n] * r[n];
      }
      const double xm = 0.5 * (xl + xr);
      el[k] += xl * xl;
      er[k] += xr * xr;
      em[k] += xm * xm;
    }
  }

  constexpr double abs_floor = 240.0 * 2.0 / (4096.0 * 4096.0);
  const auto leaks = [&](const std::array<double, 16>& e, const std::array<double, 16>& o) noexcept {
    for (int k = 0; k < 16; ++k) {
      double mask = e[k] + 0.01 * o[k];
      if (k > 0)
        mask += 0.1 * e[k - 1];
      if (k < 15)
        mask += 0.03 * e[k + 1];
      const double fl = 0.1 * mask + abs_floor;
      if (em[k] + fl > 10.0 * (e[k] + fl))
        return true;
    }
    return false;
  };
  return leaks(el, er) || leaks(er, el);
}

[[nodiscard]] static opus_int32 quality_mode_threshold(int voice_weight, opus_val16 stereo_width, bool voip_style, int prev_mode) noexcept {
  const auto mode_voice =
      static_cast<opus_int32>((1.0f - stereo_width) * mono_voice_mode_threshold + stereo_width * stereo_voice_mode_threshold);
  auto threshold = music_mode_threshold + ((voice_weight * (mode_voice - music_mode_threshold)) >> 14);
  if (voip_style) {
    threshold += 8000;
  }
  if (prev_mode == opus_mode_celt_only) {
    threshold -= 4000;
  } else if (prev_mode > 0)
    threshold += 4000;
  return threshold;
}

[[nodiscard]] static int bandwidth_floor(opus_int32 rate, int channels, bool celt) noexcept {
  return rate <= 18000 * channels && celt ? 1101 : rate <= 24000 * channels && celt ? 1102
                                               : rate <= 30000 * channels           ? 1103
                                               : rate <= 44000 * channels           ? 1104
                                                                                    : 1105;
}

[[nodiscard]] static int classifier_voice_estimate(OpusEncoder* st) noexcept {
  const auto& info = st->classical_leak.out_info;
  if (!info.valid) {
    return st->application == OPUS_APPLICATION_VOIP ? 115 : 48;
  }
  const float prob = st->prev_mode == 0                     ? info.music_prob
                     : st->prev_mode == opus_mode_celt_only ? info.music_prob_max
                                                            : info.music_prob_min;
  const int voice_ratio = static_cast<int>(std::floor(.5f + 100.f * (1.f - prob)));
  const int voice_est = voice_ratio * 327 >> 8;
  return st->application == OPUS_APPLICATION_AUDIO ? std::min(voice_est, 115) : voice_est;
}

[[nodiscard]] static opus_int32 quality_bandwidth_threshold(int voice_weight, opus_int32 music_threshold, opus_int32 voice_threshold) noexcept {
  return music_threshold + ((voice_weight * (voice_threshold - music_threshold)) >> 14);
}

constexpr int dtx_entry_ms_Q1 = 10 * 20 * 2;
constexpr int dtx_refresh_ms_Q1 = (10 + 20) * 20 * 2;
constexpr opus_val32 dtx_digital_silence_max_energy = 2e-8f;
constexpr opus_val32 dtx_audible_activity_min_energy = 1e-5f;
constexpr int dtx_noise_activity_max_Q8 = 48;
constexpr opus_val32 dtx_noise_energy_stability = .08f;

[[nodiscard]] static int previous_silk_activity_q8(OpusEncoder* st) noexcept {
  if (!encoder_uses_silk(st->application) || st->prev_mode <= 0 || st->prev_mode == opus_mode_celt_only) {
    return -1;
  }
  return silk_encoder_channel_states(encoder_silk_state(st))[0].sCmn.speech_activity_Q8;
}

[[nodiscard]] static bool should_emit_dtx(OpusEncoder* st, const frame_activity_metrics& metrics, int frame_size) noexcept {
  bool active;
  if (metrics.is_silence || (metrics.energy <= dtx_digital_silence_max_energy && metrics.mono_zero_cross_rate == 0)) {
    st->dtx_smoothed_energy *= .875f;
    active = false;
  } else {
    const auto previous_energy = st->dtx_smoothed_energy;
    st->dtx_smoothed_energy += .125f * (metrics.energy - st->dtx_smoothed_energy);
    const auto energy_delta = std::abs(metrics.energy - previous_energy);
    const bool changing_ambience = previous_energy > 1e-9f && energy_delta > .5f * (metrics.energy + previous_energy);
    const int previous_activity_q8 = previous_silk_activity_q8(st);
    const bool stable_noise = st->voip_noise_confidence_Q7 >= voip_noise_confidence_apply_Q7 && previous_activity_q8 >= 0 &&
                              previous_activity_q8 < dtx_noise_activity_max_Q8 && previous_energy > 1e-9f &&
                              energy_delta < dtx_noise_energy_stability * (metrics.energy + previous_energy);
    const bool protected_speech = st->lightweight_voice_score_Q7 >= 24 || st->lightweight_vad_score_Q7 >= 24;
    const bool protected_content =
        protected_speech || (!stable_noise && (st->lightweight_music_score_Q7 >= 24 || st->lightweight_harmonic_music_Q7 >= 24 ||
                                               st->lightweight_high_z_tonal_Q7 >= 24));
    const bool quiet_speech_shape = metrics.mono_diff_ratio > .0001f && metrics.mono_diff_ratio < .18f &&
                                    metrics.mono_zero_cross_rate > .001f && metrics.mono_zero_cross_rate < .22f;
    active = changing_ambience || protected_content || quiet_speech_shape ||
             (metrics.energy >= dtx_audible_activity_min_energy && !stable_noise);
  }
  if (active) {
    st->nb_no_activity_ms_Q1 = 0;
    return false;
  }

  st->nb_no_activity_ms_Q1 += 2 * 1000 * frame_size / st->Fs;
  if (st->nb_no_activity_ms_Q1 > dtx_refresh_ms_Q1) {
    st->nb_no_activity_ms_Q1 = dtx_entry_ms_Q1;
    return false;
  }
  return st->nb_no_activity_ms_Q1 > dtx_entry_ms_Q1;
}

[[nodiscard]] static bool encoder_is_in_dtx(const OpusEncoder* st) noexcept {
  return st->nb_no_activity_ms_Q1 >= dtx_entry_ms_Q1;
}

[[nodiscard]] static opus_int32 finalize_dtx_packet(OpusEncoder* st, unsigned char* data, opus_int32 length, bool emit_dtx) noexcept {
  if (length <= 0) {
    return length;
  }
  st->previous_frame_omitted = emit_dtx;
  if (!emit_dtx) {
    return length;
  }
  st->rangeFinal = 0;
  data[0] &= 0xFC;
  return 1;
}

[[nodiscard]] static int choose_audio_preprocess_mode(OpusEncoder* st) noexcept {
  if (st->audio_preprocess_hold > 0) {
    --st->audio_preprocess_hold;
  } else if (st->lightweight_analysis_frames >= audio_preprocess_warmup_frames) {
    const bool speech_like = st->channels == 1 && st->lightweight_voice_score_Q7 > 88 && st->lightweight_harmonic_music_Q7 < 32 &&
                             st->lightweight_music_score_Q7 < 32;
    const bool music_like = st->lightweight_harmonic_music_Q7 > 48;
    const int next_mode = speech_like ? audio_preprocess_speech : music_like ? audio_preprocess_music
                                                                             : st->audio_preprocess_mode;
    if (next_mode != st->audio_preprocess_mode) {
      st->audio_preprocess_mode = next_mode;
      st->audio_preprocess_hold = audio_preprocess_hold_frames;
    }
  }
  return st->audio_preprocess_mode;
}

static int compute_redundancy_bytes(opus_int32 max_data_bytes, opus_int32 bitrate_bps, int frame_rate, int channels) {
  const int base_bits = 40 * channels + 20;
  const opus_int32 redundancy_rate = 3 * (bitrate_bps + base_bits * (200 - frame_rate)) / 2;
  const opus_int32 available_bits = max_data_bytes * 8 - 2 * base_bits;
  const int redundancy_bytes_cap = (available_bits * 240 / (240 + 48000 / frame_rate) + base_bits) / 8;
  const int redundancy_bytes = std::min(redundancy_rate / 1600, redundancy_bytes_cap);
  return redundancy_bytes > 4 + 8 * channels ? std::min(257, redundancy_bytes) : 0;
}

static inline void apply_previous_sample_tilt(opus_res* pcm, int frame_size, int channels, opus_val16 smoothing,
                                              opus_val16 gain = 1.0f) noexcept {
  for (int channel = 0; channel < channels; ++channel) {
    opus_res previous = pcm[channel] * gain;
    pcm[channel] = previous;
    for (int i = channel + channels; i < frame_size * channels; i += channels) {
      const opus_res current = pcm[i] * gain;
      pcm[i] = current + smoothing * (previous - current);
      previous = current;
    }
  }
}

static inline void apply_voice_denoise_companion(VoiceDenoiseState& state, opus_res* pcm, int samples, opus_val16 smoothing, bool silence) noexcept {
  const opus_res first = pcm[0];
  const opus_res last = pcm[samples - 1];
  if (smoothing != 0) {
    apply_previous_sample_tilt(pcm, samples, 1, smoothing);
    if (state.companion_initialized)
      pcm[0] = first + smoothing * (state.companion_input - first);
  }
  state.companion_input = last;
  state.companion_initialized = !silence;
}

[[nodiscard]] static constexpr auto encoder_error_balance_filter_for(const OpusEncoder* st) noexcept -> opus_val16 {
  if (st->mode == opus_mode_celt_only && st->bitrate_bps < 40000)
    return 1.0f;
  const auto bitrate = st->bitrate_bps;
  if (bitrate >= 24000 && bitrate <= 64000) {
    return bitrate >= 40000 ? .985f : .994f;
  }
  if (bitrate >= 80000) {
    return bitrate <= 128000 ? .994f : .998f;
  }
  return 1.0f;
}

[[nodiscard]] constexpr auto encoder_delay_compensation(const OpusEncoder* st) noexcept -> int {
  return st->application == OPUS_APPLICATION_RESTRICTED_LOWDELAY ? 0 : st->delay_compensation;
}

[[nodiscard]] static auto encode_low_rate_packet(OpusEncoder* st, const int frame_size, const opus_int32 out_data_bytes, opus_int32 max_data_bytes, unsigned char* data) -> opus_int32 {
  encoder_celt_state(st)->prefilter_history_valid = false;
  int tocmode = st->mode == 0 ? opus_mode_silk_only : st->mode;
  int frame_rate = st->Fs / frame_size;
  int bw = st->bandwidth == 0 ? 1101 : st->bandwidth, count = 1;
  if (frame_rate > 100) {
    tocmode = opus_mode_celt_only;
  }
  if (frame_rate == 25 && tocmode != opus_mode_silk_only) {
    frame_rate = 50;
    count = 2;
  }
  if (frame_rate <= 16) {
    if (out_data_bytes == 1 || (tocmode == opus_mode_silk_only && frame_rate != 10)) {
      tocmode = opus_mode_silk_only;
      count = 1 + (frame_rate <= 12);
      frame_rate = frame_rate == 12 ? 25 : 16;
    } else {
      count = 50 / frame_rate;
      frame_rate = 50;
    }
  }
  if (tocmode == opus_mode_silk_only && bw > 1103) {
    bw = 1103;
  } else if (tocmode == opus_mode_hybrid && bw <= 1104)
    bw = 1104;
  const std::array<unsigned char, 49> empty_packet{gen_toc(tocmode, frame_rate, bw, st->stream_channels)};
  const std::array<opus_int16, 48> empty_frames{};
  return write_packet_frames(empty_packet.data(), std::span{empty_frames}.first(static_cast<std::size_t>(count)), data, std::max(max_data_bytes, count > 2 ? 2 : 1), !st->use_vbr);
}

static void commit_packet_budget(OpusEncoder* st, bool governed_vbr, opus_int32 packet_bytes, opus_int32 target_bits) noexcept {
  const bool in_dtx = encoder_is_in_dtx(st);
  if (!in_dtx && packet_bytes > 2 && rate_servo_enabled(st)) {
    st->rate_servo_bits = std::clamp(st->rate_servo_bits + target_bits - packet_bytes * 8, -25 * target_bits, 25 * target_bits);
  }
  if (in_dtx) {
    reset_vbr_budget(st);
  } else if (governed_vbr && packet_bytes > 0) {
    st->vbr_budget_reservoir_bits = update_vbr_credit(st->vbr_budget_reservoir_bits, packet_bytes, target_bits);
  } else if (packet_bytes > 0 && st->mode == opus_mode_hybrid && st->use_vbr && st->vbr_constraint && st->user_bitrate_bps > 0) {
    st->vbr_budget_reservoir_bits = update_hybrid_fec_credit(st->vbr_budget_reservoir_bits, packet_bytes, target_bits);
  }
}

struct multiframe_encode_params final {
  bool governed_vbr;
  int lsb_depth;
  int redundancy, celt_to_silk, to_celt, prefill;
  opus_int32 equiv_rate, target_bits;
  bool quiet_silk_first_pass;
};

static opus_int32 opus_encode_frame_native(OpusEncoder* st, const opus_res* pcm, int frame_size, unsigned char* data, opus_int32 max_data_bytes, opus_int32 allocator_target_bits, const frame_activity_metrics& metrics, int redundancy, int celt_to_silk, int prefill, opus_int32 equiv_rate, int to_celt, bool nonfinal_frame, int rate_servo_frames, std::span<opus_res> stage_storage, opus_int16* body_bytes = nullptr, opus_int32 range_storage_bytes = 0, bool quiet_silk_first_pass = false);
static inline void clear_coarse_rd_successor(CeltEncoderInternal* st) noexcept {
  st->coarse_rd_succ_lm = 0;
  st->coarse_rd_succ_end = 0;
  st->coarse_rd_succ_c = 0;
}

[[nodiscard]] static auto encode_multiframe_packet(OpusEncoder* st, const opus_res* pcm, const int frame_size, unsigned char* data, const opus_int32 max_data_bytes, const multiframe_encode_params& params, const vbr_frame_budget& packet_budget) -> opus_int32 {
  const int enc_frame_size = st->mode != opus_mode_silk_only ? st->Fs / 50
                             : frame_size == 2 * st->Fs / 25 ? st->Fs / 25
                             : frame_size == 3 * st->Fs / 25 ? 3 * st->Fs / 50
                                                             : st->Fs / 50;
  const int nb_frames = frame_size / enc_frame_size;
  const int max_header_bytes = nb_frames == 2 ? 3 : (2 + (nb_frames - 1) * 2);
  if (st->classical_leak.analysis_read_pos_bak != -1) {
    st->classical_leak.read_pos = st->classical_leak.analysis_read_pos_bak;
    st->classical_leak.read_subframe = st->classical_leak.analysis_read_subframe_bak;
  }
  std::array<opus_res, encoder_max_stage_samples> stage_storage;
  opus_int32 tot_size = 0;
  int dtx_count = 0;
  const opus_int32 repacketize_len = std::min(max_data_bytes, packet_budget.max_bytes);
  const opus_int32 max_len_sum = repacketize_len - (max_header_bytes - nb_frames);
  opus_int32 local_credit_bits = st->vbr_budget_reservoir_bits;
  opus_int32 remaining_target_bits = params.target_bits;
  std::array<unsigned char, opus_max_multiframe_packet_bytes> packet_storage;
  std::array<opus_int16, 48> frame_bytes;
  auto* curr_data = packet_storage.data();
  const int bak_to_mono = st->silk_mode.toMono;
  int result = 0;
  if (!bak_to_mono) {
    st->prev_channels = st->stream_channels;
  }
  for (int frame_index = 0; frame_index < nb_frames; ++frame_index) {
    st->silk_mode.toMono = 0;
    const int frame_to_celt = params.to_celt && frame_index == nb_frames - 1;
    const int frame_redundancy = params.redundancy && (frame_to_celt || (!params.to_celt && frame_index == 0));
    const opus_int32 frame_target_bits = remaining_target_bits / (nb_frames - frame_index);
    const auto frame_budget = params.governed_vbr
                                  ? make_vbr_frame_budget(frame_target_bits, local_credit_bits)
                                  : vbr_frame_budget{.allocator_bits = 0, .max_bytes = frame_target_bits / 8};
    const opus_int32 curr_max = std::min(max_len_sum - tot_size, std::min(max_len_sum / nb_frames, frame_budget.max_bytes));
    const auto* frame_pcm = pcm + frame_index * (st->channels * enc_frame_size);
    if (st->classical_leak.analysis_read_pos_bak != -1) {
      classical_leak_get_info(&st->classical_leak, &st->classical_leak.out_info, st->Fs, enc_frame_size);
    }

    const bool needs_activity = st->application != OPUS_APPLICATION_RESTRICTED_LOWDELAY || st->channels != 1 ||
                                params.lsb_depth != 16 || st->use_dtx || st->voice_denoise != nullptr;
    const auto frame_metrics = needs_activity ? measure_frame_activity(frame_pcm, enc_frame_size, st->channels, params.lsb_depth)
                                              : frame_activity_metrics{};
    const int tmp_len =
        opus_encode_frame_native(st, frame_pcm, enc_frame_size, curr_data, curr_max, frame_budget.allocator_bits, frame_metrics,
                                 frame_redundancy, params.celt_to_silk, params.prefill, params.equiv_rate, frame_to_celt,
                                 frame_index < nb_frames - 1, nb_frames, stage_storage, &frame_bytes[frame_index]);
    if (tmp_len == 1) {
      ++dtx_count;
      frame_bytes[frame_index] = 0;
    }
    if (tmp_len < 1 || (packet_storage[0] & 0xFC) != (curr_data[0] & 0xFC) ||
        frame_bytes[frame_index] < 0 || frame_bytes[frame_index] > 1275) {
      result = -3;
      break;
    }
    curr_data += frame_bytes[frame_index] + 1;
    tot_size += tmp_len;
    if (params.governed_vbr) {
      local_credit_bits = update_vbr_credit(local_credit_bits, tmp_len, frame_target_bits);
    }
    remaining_target_bits -= frame_target_bits;
  }
  st->silk_mode.toMono = bak_to_mono;
  if (result < 0) {
    return result;
  }
  result = write_packet_frames(packet_storage.data(), std::span{frame_bytes}.first(static_cast<std::size_t>(nb_frames)), data, repacketize_len, !st->use_vbr && dtx_count != nb_frames);
  commit_packet_budget(st, params.governed_vbr, result, params.target_bits);
  return result < 0 ? -3 : result;
}

template <std::size_t Capacity>
[[nodiscard]] static auto encode_single_frame_with_storage(OpusEncoder* st, const opus_res* pcm, int frame_size, unsigned char* data, opus_int32 max_data_bytes, const multiframe_encode_params& params, const frame_activity_metrics& frame_metrics, const vbr_frame_budget& frame_budget) -> opus_int32 {
  std::array<opus_res, Capacity> stage_storage;
  const auto physical_bytes = max_data_bytes;
  max_data_bytes = std::min(max_data_bytes, frame_budget.max_bytes);
  auto range_storage_bytes = physical_bytes;
  if (max_data_bytes != physical_bytes) {
    const opus_int64 debt_headroom_bits = std::max<opus_int32>(params.target_bits, 8) +
                                          std::min<opus_int32>(st->vbr_budget_reservoir_bits, 0);
    const opus_int64 complete_debt_capacity_bits = static_cast<opus_int64>(max_data_bytes) * 8 +
                                                   std::max<opus_int64>(0, debt_headroom_bits);
    range_storage_bytes = static_cast<opus_int32>(
        std::clamp<opus_int64>(complete_debt_capacity_bits / 8, max_data_bytes, physical_bytes));
  }
  const auto ret =
      opus_encode_frame_native(st, pcm, frame_size, data, max_data_bytes, frame_budget.allocator_bits, frame_metrics, params.redundancy,
                               params.celt_to_silk, params.prefill, params.equiv_rate, params.to_celt, false, 1, stage_storage, nullptr, range_storage_bytes, params.quiet_silk_first_pass);
  commit_packet_budget(st, params.governed_vbr, ret, params.target_bits);
  return ret;
}

[[nodiscard]] static constexpr auto allow_stereo_policy(const OpusEncoder* st, int frame_size) noexcept -> bool {
  return st->application == OPUS_APPLICATION_AUDIO && st->channels == 2 && st->Fs == 48000 && frame_size == 960 &&
         st->silk_mode.complexity >= 9 && !st->use_dtx && st->silk_mode.packetLossPercentage == 0 &&
         st->use_vbr && st->vbr_constraint && st->bitrate_bps >= 48000 && st->bitrate_bps < 112000;
}

[[nodiscard]] static bool auto_audio_side_has_rate(const StereoWidthState& moments, int frame_size, int sample_rate, opus_int32 equivalent_rate) noexcept {
  const double total = static_cast<double>(moments.XX) + moments.YY;
  const double cross = 2.0 * moments.XY;
  const double mid = total + cross;
  const double side = std::max(0.0, total - cross);
  const int bits = bitrate_to_bits(equivalent_rate, sample_rate, frame_size);
  return side > 0 && bits > 0 && frame_size > 1 && side > mid * std::exp2(-2.0 * bits / (frame_size - 1));
}

static opus_int32 encode_native(OpusEncoder* st, const opus_res* pcm, int frame_size, unsigned char* data, opus_int32 out_data_bytes, int lsb_depth, bool float_api) {
  int prefill = 0, redundancy = 0, celt_to_silk = 0, to_celt = 0;
  auto max_data_bytes = std::min(opus_max_multiframe_packet_bytes, out_data_bytes);
  st->rangeFinal = 0;
  if (max_data_bytes <= 0) {
    return -1;
  }
  if (max_data_bytes == 1 && st->Fs == (frame_size * 10)) {
    return -2;
  }
  const int frame_rate = st->Fs / frame_size;
  opus_val16 stereo_width = 0;
  auto staged_width_mem = st->width_mem;
  const auto frame_metrics = st->channels == 1 ? measure_frame_activity(pcm, frame_size, 1, lsb_depth)
                                               : measure_frame_activity<true>(pcm, frame_size, 2, lsb_depth, &staged_width_mem, &stereo_width, st->Fs);
  if (float_api && (!std::isfinite(frame_metrics.energy) || frame_metrics.energy >= 1e9f / (frame_size * st->channels))) {
    return OPUS_BAD_ARG;
  }
  if (st->channels == 2) {
    st->width_mem = staged_width_mem;
  }

  auto* celt_enc = encoder_celt_state(st);
  st->classical_leak.analysis_read_pos_bak = -1;
  if (st->silk_mode.complexity >= 7 && st->Fs >= 16000 && st->Fs <= 48000) {
    st->classical_leak.analysis_read_pos_bak = st->classical_leak.read_pos;
    st->classical_leak.analysis_read_subframe_bak = st->classical_leak.read_subframe;
    st->classical_leak.pcm_bounded = !float_api;
    classical_leak_ingest_pcm(&st->classical_leak, pcm, frame_size, st->channels, st->Fs, lsb_depth);
    classical_leak_get_info(&st->classical_leak, &st->classical_leak.out_info, st->Fs, frame_size);
  } else if (st->classical_leak.initialized) {
    classical_leak_reset(&st->classical_leak);
  }
  st->bitrate_bps = user_bitrate_to_bitrate(st, frame_rate, max_data_bytes);
  const bool previous_stereo_policy = st->prev_mode != 0 && celt_enc->stereo_policy_celt;
  const bool previous_unsteady = st->stereo_recovery_frames != 0;
  celt_enc->stereo_policy_celt = false;
  const bool stereo_policy_allowed = allow_stereo_policy(st, frame_size);
  const bool voip_style = st->application == OPUS_APPLICATION_VOIP;
  const bool first = st->prev_mode == 0;
  const bool harmonic_lower_arm_held = st->harmonic_lower_arm && st->prev_mode == opus_mode_celt_only;
  const bool plucked_lower_arm_held = st->plucked_lower_arm && st->prev_mode == opus_mode_celt_only;
  st->harmonic_lower_arm = false;
  st->plucked_lower_arm = false;
  if (!st->use_vbr) {
    const opus_int32 cbr_budget_bytes = (bitrate_to_bits_for_frame_rate(st->bitrate_bps, frame_rate) + 4) / 8;
    const auto cbr_bytes = std::min(cbr_budget_bytes, max_data_bytes);
    st->bitrate_bps = bits_to_bitrate_for_frame_rate(cbr_bytes * 8, frame_rate);
    max_data_bytes = std::max(1, cbr_bytes);
  }

  if (!frame_metrics.is_silence) {
    st->peak_signal_energy = std::max<opus_val32>(0.999f * st->peak_signal_energy, frame_metrics.energy);
  }
  if (max_data_bytes < 3 || st->bitrate_bps < 3 * frame_rate * 8 ||
      (frame_rate < 50 && (max_data_bytes * static_cast<opus_int32>(frame_rate) < 300 || st->bitrate_bps < 2400))) {
    if (st->voice_denoise != nullptr && frame_metrics.is_silence) {
      reset_voice_denoise_state(*st->voice_denoise);
    }
    clear_coarse_rd_successor(celt_enc);
    return encode_low_rate_packet(st, frame_size, out_data_bytes, max_data_bytes, data);
  }
  if (first) {
    celt_enc->stereo_coherence_Q8 = 255;
  }
  if (st->application == OPUS_APPLICATION_AUDIO && st->channels == 2 && frame_metrics.stereo_coherence >= 0) {
    const int elapsed = 2000 * frame_size / st->Fs;
    st->stereo_similarity_ms_Q1 = static_cast<opus_uint8>(frame_metrics.stereo_shape_match ? std::min(240, st->stereo_similarity_ms_Q1 + elapsed) : std::max(0, st->stereo_similarity_ms_Q1 - 2 * elapsed));
    const int estimate = static_cast<int>(255 * frame_metrics.stereo_coherence + .5f);
    const int previous = celt_enc->stereo_coherence_Q8;
    celt_enc->stereo_coherence_Q8 = static_cast<opus_uint8>((3 * previous + estimate + 2) / 4);
  }
  if (st->application == OPUS_APPLICATION_AUDIO && st->channels == 2 && frame_metrics.energy > 1e-7f) {
    if (frame_metrics.mono_diff_ratio >= .025f || frame_metrics.mono_zero_cross_rate >= .075f) {
      st->stereo_recovery_frames = previous_stereo_policy || (st->stereo_recovery_frames > 0 && st->stereo_recovery_frames < 255) ? 10 : 255;
    } else if (st->stereo_recovery_frames > 0 && st->stereo_recovery_frames < 255) {
      --st->stereo_recovery_frames;
    }
  }
  if (st->application == OPUS_APPLICATION_VOIP || st->application == OPUS_APPLICATION_AUDIO) {
    update_lightweight_voice_estimate(st, stereo_width, frame_metrics, pcm, frame_size);
    if (voip_style) {
      update_voip_noise_confidence(st, frame_metrics);
    }
  }
  const auto voice_est = classifier_voice_estimate(st);
  const auto voice_weight = voice_est * voice_est;
  celt_enc->high_z_tonal_Q7 = static_cast<opus_uint8>(st->lightweight_high_z_tonal_Q7);
  const bool sparse_tonal_frame = is_sparse_high_z_tonal_frame(frame_metrics);
  const bool sparse_high_z_tonal = st->lightweight_high_z_tonal_Q7 > 0 || sparse_tonal_frame;
  const bool preserve_stereo = st->application == OPUS_APPLICATION_AUDIO && st->channels == 2 &&
                               ((st->bitrate_bps == 48000 && sparse_high_z_tonal) ||
                                (st->bitrate_bps >= 56000 && st->bitrate_bps < 80000 &&
                                 (st->lightweight_analysis_frames <= stereo_preservation_probe_frames || sparse_high_z_tonal)));
  st->silk_mode.preserveStereo = preserve_stereo ? (st->bitrate_bps == 48000 ? silk_preserve_stereo_force : silk_preserve_stereo_bias) : 0;
  if (stereo_policy_allowed && st->stereo_recovery_frames < 255 && st->lightweight_analysis_frames >= audio_preprocess_hold_frames && frame_metrics.mono_diff_ratio < .025f && frame_metrics.mono_zero_cross_rate < .075f && frame_metrics.stereo_coherence >= 0 && frame_metrics.stereo_coherence < .1f && !frame_metrics.stereo_shape_match) {
    st->silk_mode.preserveStereo = silk_preserve_stereo_force;
  }
  auto equiv_rate = compute_equiv_rate(st->bitrate_bps, st->channels, frame_rate, st->use_vbr, 0, st->silk_mode.complexity, st->silk_mode.packetLossPercentage);
  if (st->channels == 2) {
    const opus_int32 stereo_threshold = quality_bandwidth_threshold(voice_weight, stereo_music_threshold, stereo_voice_threshold) +
                                        (st->stream_channels == 2 ? -1000 : 1000);
    const bool retain_side = equiv_rate <= stereo_threshold && st->application == OPUS_APPLICATION_AUDIO &&
                             auto_audio_side_has_rate(st->width_mem, frame_size, st->Fs, equiv_rate);
    st->stream_channels = (equiv_rate > stereo_threshold || retain_side) ? 2 : 1;
  } else {
    st->stream_channels = st->channels;
  }
  const auto stream_equiv_rate = [&](int mode) {
    return compute_equiv_rate(st->bitrate_bps, st->stream_channels, frame_rate, st->use_vbr, mode, st->silk_mode.complexity, st->silk_mode.packetLossPercentage);
  };
  if (st->stream_channels != st->channels) {
    equiv_rate = stream_equiv_rate(0);
  }
  const int mode_voice_weight = st->classical_leak.out_info.valid && st->application == OPUS_APPLICATION_AUDIO
                                    ? std::min(voice_weight, 115 * 115)
                                    : voice_weight;
  bool threshold_requested_silk = false;
  bool quiet_silk_first_pass = false;
  if (st->application == OPUS_APPLICATION_RESTRICTED_LOWDELAY) {
    st->mode = opus_mode_celt_only;
  } else {
    const auto threshold = quality_mode_threshold(mode_voice_weight, stereo_width, voip_style, st->prev_mode);
    st->mode = (equiv_rate >= threshold) ? opus_mode_celt_only : opus_mode_silk_only;
    threshold_requested_silk = st->mode == opus_mode_silk_only;
    const bool mature = st->lightweight_analysis_frames >= audio_preprocess_warmup_frames;
    if (!voip_style && mature && voice_est <= 16) {
      // Confident mono CBR music codes better in CELT from 12 kb/s once harmonic evidence measured about the frame mean
      // confirms it. After this arm has entered it stays until active non-harmonic frames bring that evidence under 32; the
      // hold needs the previous frame to be this arm's own CELT, so another CELT cause (a higher rate, caller capacity)
      // never stands in for the entry. Stereo, loss-protected (SILK LBRR) and VBR streams (CELT spends the TOC byte above
      // the request) keep 15 kb/s.
      const bool mono_cbr = st->channels == 1 && !st->use_vbr && !(st->silk_mode.useInBandFEC && st->silk_mode.packetLossPercentage > 0);
      const bool lower_arm = mono_cbr && (harmonic_lower_arm_held ? !(st->centred_counter_evidence && st->centred_harmonic_music_Q7 < 32)
                                                                  : st->centred_harmonic_music_Q7 >= 64);
      // A plucked or struck note is a set of partials decaying from a sharp attack. At the same bytes CELT codes those
      // partials and their decay envelope directly, where SILK's speech model (LPC envelope, one pitch lag) leaves them to
      // the residual. Independent analysis evidence of such decays, mostly above CELT's lowest band, also lowers the
      // threshold, but only where the centred arm leaves the frame in SILK. It enters at 64 and holds at 32 on its own latch,
      // set only by its own CELT below 15 kb/s, so neither arm's CELT (nor any other cause) stands in for the other's entry.
      const bool plucked_arm = mono_cbr && !lower_arm && st->classical_leak.plucked_evidence_Q7 >= (plucked_lower_arm_held ? 32 : 64);
      st->mode = st->bitrate_bps >= (lower_arm || plucked_arm ? 12000 : 15000) ? opus_mode_celt_only : opus_mode_silk_only;
      st->harmonic_lower_arm = lower_arm && st->mode == opus_mode_celt_only;
      st->plucked_lower_arm = plucked_arm && st->bitrate_bps < 15000 && st->mode == opus_mode_celt_only;
    }
    if (max_data_bytes < bitrate_to_bits_for_frame_rate(frame_rate > 50 ? 9000 : 6000, frame_rate) / 8) {
      st->mode = opus_mode_celt_only;
    }
  }
  if (st->application == OPUS_APPLICATION_AUDIO && st->channels == 2) {
    const bool confident_high_z_tonal = st->lightweight_high_z_tonal_Q7 > 64 || sparse_tonal_frame;
    const bool segment_selected_bitrate = st->bitrate_bps >= 48000 && st->bitrate_bps < 112000;
    if (segment_selected_bitrate && st->preprocess_filter_state >= 0) {
      const bool stable_tonal_frame = frame_metrics.mono_diff_ratio > .0015f && frame_metrics.mono_diff_ratio < .003f &&
                                      frame_metrics.mono_zero_cross_rate > .008f && frame_metrics.mono_zero_cross_rate < .018f;
      st->preprocess_filter_state = !stable_tonal_frame                ? preprocess_filter_general_audio
                                    : st->preprocess_filter_state == 2 ? preprocess_filter_stable_tonal
                                                                       : st->preprocess_filter_state + 1;
    }
    const bool stable_tonal_segment = st->preprocess_filter_state != preprocess_filter_general_audio;
    if (segment_selected_bitrate && (st->bitrate_bps >= 56000 || !confident_high_z_tonal) && !stable_tonal_segment) {
      celt_enc->stereo_policy_celt = stereo_policy_allowed && ((previous_stereo_policy && !previous_unsteady) || (!st->stereo_recovery_frames && st->lightweight_analysis_frames >= audio_preprocess_hold_frames && st->lightweight_harmonic_music_Q7 >= 64 && st->stereo_similarity_ms_Q1 < 160 && celt_enc->stereo_coherence_Q8 < (st->prev_mode == opus_mode_celt_only ? 51 : 25)));
    }
  }
  const bool severe_voip_noise = frame_metrics.mono_diff_ratio > .8f && frame_metrics.mono_zero_cross_rate > .30f;
  if (voip_style && st->channels == 1 && (st->voip_noise_confidence_Q7 >= voip_noise_confidence_apply_Q7 || severe_voip_noise)) {
    st->mode = st->bitrate_bps <= 24000 ? opus_mode_silk_only : st->bitrate_bps <= 48000 ? opus_mode_hybrid
                                                                                         : st->mode;
  }
  if (voip_style && st->silk_mode.useInBandFEC && (st->silk_mode.useInBandFEC != 2 || voice_est > 25) &&
      st->silk_mode.packetLossPercentage > 0 && st->mode == opus_mode_celt_only &&
      frame_size >= st->Fs / 100 &&
      st->bitrate_bps <= std::array{32000, 48000}[static_cast<std::size_t>(st->channels - 1)]) {
    st->mode = opus_mode_silk_only;
  }
  if (st->use_dtx && st->prev_mode > 0 && encoder_is_in_dtx(st) &&
      max_data_bytes >= bitrate_to_bits_for_frame_rate(frame_rate > 50 ? 9000 : 6000, frame_rate) / 8) {
    st->mode = st->prev_mode == opus_mode_celt_only ? opus_mode_celt_only : opus_mode_silk_only;
  }
  celt_enc->lowrate_refinement = st->use_vbr && voip_style && st->channels == 1 && st->silk_mode.complexity >= 5 &&
                                 st->bitrate_bps <= 16000 && frame_size == st->Fs / 50 && st->mode == opus_mode_celt_only;
  if (st->mode != opus_mode_celt_only && frame_size < st->Fs / 100) {
    st->mode = opus_mode_celt_only;
  }
  if (st->mode == opus_mode_celt_only && st->prev_mode > 0 && st->prev_mode != opus_mode_celt_only && frame_size >= st->Fs / 100 &&
      compute_redundancy_bytes(max_data_bytes, st->bitrate_bps, frame_rate, st->stream_channels) != 0) {
    st->mode = st->prev_mode;
    redundancy = 1;
    to_celt = 1;
  }
  if (st->stream_channels == 1 && st->prev_channels == 2 && st->silk_mode.toMono == 0 && st->mode != opus_mode_celt_only &&
      st->prev_mode != opus_mode_celt_only) {
    st->silk_mode.toMono = 1;
    st->stream_channels = 2;
  } else {
    st->silk_mode.toMono = 0;
  }
  equiv_rate = stream_equiv_rate(st->mode);
  const int incoming_bandwidth = st->bandwidth;
  const auto select_auto_bandwidth = [&](opus_int32 rate) {
    int bandwidth = 1105;
    for (; bandwidth > 1101; --bandwidth) {
      const auto threshold_slot = static_cast<std::size_t>(2 * (bandwidth - 1102));
      int threshold = quality_bandwidth_threshold(voice_weight, music_bandwidth_thresholds_common[threshold_slot],
                                                  voice_bandwidth_thresholds_common[threshold_slot]);
      const int hysteresis = quality_bandwidth_threshold(voice_weight, music_bandwidth_thresholds_common[threshold_slot + 1],
                                                         voice_bandwidth_thresholds_common[threshold_slot + 1]);
      if (!first) {
        threshold += st->auto_bandwidth >= bandwidth ? -hysteresis : hysteresis;
      }
      if (rate >= threshold) {
        break;
      }
    }
    return bandwidth == 1102 ? 1103 : bandwidth;
  };
  const auto sample_rate_bandwidth = 1101 + (st->Fs >= 12000) + (st->Fs >= 16000) + (st->Fs >= 24000) + (st->Fs >= 48000);
  celt_enc->lsb_depth = lsb_depth;
  const int det_band = st->classical_leak.out_info.bandwidth;
  const int detected_bandwidth_limit = !st->classical_leak.out_info.valid ? 0
                                       : det_band <= 12                   ? 1101
                                       : det_band <= 14                   ? 1102
                                       : det_band <= 16                   ? 1103
                                       : det_band <= 18                   ? 1104
                                                                          : 1105;
  const auto clamp_detected_bandwidth = [&](int bandwidth, opus_int32 rate, bool celt) {
    return detected_bandwidth_limit != 0 ? std::min(bandwidth, std::max(detected_bandwidth_limit, bandwidth_floor(rate, st->stream_channels, celt))) : bandwidth;
  };
  const auto celt_bandwidth = [&](int auto_bandwidth, opus_int32 rate) {
    const int held_bandwidth = st->prev_mode == opus_mode_celt_only && st->prev_framesize == frame_size && celt_enc->overlap_max > 0 &&
                                       auto_bandwidth > incoming_bandwidth && frame_metrics.silent_input
                                   ? incoming_bandwidth
                                   : auto_bandwidth;
    const int bandwidth = clamp_detected_bandwidth(std::min(held_bandwidth, sample_rate_bandwidth), rate, true);
    return bandwidth == 1102 ? 1103 : bandwidth;
  };
  if (st->mode == opus_mode_celt_only) {
    st->auto_bandwidth = select_auto_bandwidth(equiv_rate);
    st->bandwidth = celt_bandwidth(st->auto_bandwidth, equiv_rate);
    st->silk_mode.LBRR_coded = 0;
  } else {
    const bool inherited_bandwidth = !first && !st->silk_mode.allowBandwidthSwitch;
    if (!inherited_bandwidth) {
      st->auto_bandwidth = select_auto_bandwidth(equiv_rate);
      st->bandwidth = st->auto_bandwidth;
      if (!first && !st->silk_mode.inWBmodeWithoutVariableLP && st->bandwidth > 1103) {
        st->bandwidth = 1103;
      }
    }
    if (bits_to_bitrate_for_frame_rate(max_data_bytes * 8, frame_rate) < 15000) {
      st->bandwidth = std::min(st->bandwidth, 1103);
    }
    st->bandwidth = std::min(st->bandwidth, sample_rate_bandwidth);
    const bool pre_floor_hybrid_bandwidth = st->bandwidth > 1103;
    if (st->Fs >= 24000) {
      const opus_int32 hybrid_floor_bps = voice_est >= 100 && st->lightweight_harmonic_music_Q7 < 80 ? 14000
                                          : st->channels == 2                                        ? 12000
                                                                                                     : 13000;
      if (st->bitrate_bps < hybrid_floor_bps) {
        st->bandwidth = std::min(st->bandwidth, 1103);
      } else if (st->bandwidth <= 1103) {
        quiet_silk_first_pass = st->mode == opus_mode_silk_only && st->stream_channels == 1 && st->channels == 1 &&
                                frame_size == st->Fs / 50 && !st->use_vbr && !st->use_dtx && !st->silk_mode.useInBandFEC &&
                                st->lightweight_analysis_frames >= audio_preprocess_hold_frames &&
                                detected_bandwidth_limit > 0 && detected_bandwidth_limit <= 1104 &&
                                voice_est >= 100 && st->lightweight_harmonic_music_Q7 < 80 &&
                                st->peak_signal_energy < 0.0004f &&
                                bitrate_to_bits_for_frame_rate(st->bitrate_bps -
                                                                   compute_silk_rate_for_hybrid(st->bitrate_bps, 1104, false, 1, false),
                                                               frame_rate) <= 37;
        if (!quiet_silk_first_pass && !(first && frame_metrics.silent_input && frame_size <= st->Fs / 50 &&
                                        !st->use_vbr && !st->use_dtx && !st->silk_mode.useInBandFEC))
          st->bandwidth = 1104;
      }
    }
    st->bandwidth = clamp_detected_bandwidth(st->bandwidth, equiv_rate, false);
    if (frame_metrics.silent_input && st->prev_mode == opus_mode_silk_only && st->mode == opus_mode_silk_only &&
        st->prev_framesize == frame_size) {
      st->bandwidth = std::min(st->bandwidth, incoming_bandwidth);
    }
    st->silk_mode.LBRR_coded = decide_fec(st->silk_mode, st->mode, st->bandwidth, equiv_rate);
    if (st->bandwidth > 1103 && st->mode == opus_mode_silk_only) {
      st->mode = opus_mode_hybrid;
    } else if (st->bandwidth <= 1103 && st->mode == opus_mode_hybrid) {
      st->mode = opus_mode_silk_only;
    }
    if (st->mode == opus_mode_hybrid && st->bandwidth == 1105 && st->prev_mode == opus_mode_hybrid && !redundancy && !to_celt &&
        st->application == OPUS_APPLICATION_AUDIO && st->stream_channels == 2 && !st->silk_mode.toMono && st->use_vbr &&
        st->vbr_constraint && !st->silk_mode.useInBandFEC && !st->use_dtx && st->channels == 2 && st->Fs == 48000 &&
        frame_size == 960 && st->classical_leak.out_info.valid &&
        st->silk_mode.preserveStereo != silk_preserve_stereo_force &&
        encoder_silk_state(st)->sStereo.width_prev_Q14 > 0) {
      const auto* silk = encoder_silk_state(st);
      const auto total = bits_to_bitrate_for_frame_rate(
          std::min(8 * std::min(max_data_bytes, 1276), bitrate_to_bits_for_frame_rate(st->bitrate_bps, frame_rate)) - 8, frame_rate);
      const int planned = compute_silk_rate_for_hybrid(total, st->bandwidth, st->use_vbr, st->stream_channels, st->silk_mode.LBRR_coded != 0);
      const int lbrr_bits = silk->lbrr != nullptr ? silk->lbrr->average_bits : 0;
      const int forecast = std::clamp(std::max(0, planned * 20 / 1000 - lbrr_bits) * 50 - 2 * silk->nBitsExceeded, std::min(5000, planned),
                                      std::max(5000, planned) - 2 * std::min(0, silk->nBitsExceeded)) -
                           600;
      const int reserve = compute_redundancy_bytes(max_data_bytes, st->bitrate_bps, frame_rate, st->stream_channels);
      const double m = double(st->width_mem.XX) + st->width_mem.YY + 2.0 * st->width_mem.XY;
      const double s = std::max(0.0, double(st->width_mem.XX) + st->width_mem.YY - 2.0 * st->width_mem.XY);
      const double d = double(st->width_mem.XX) - st->width_mem.YY;
      const int prior_celt_voice =
          std::min(static_cast<int>(std::floor(.5f + 100.f * (1.f - st->classical_leak.out_info.music_prob_max))) * 327 >> 8, 115);
      const auto celt_rate = stream_equiv_rate(opus_mode_celt_only);
      if (reserve != 0 && 8 * (max_data_bytes - reserve) - 8 >= bitrate_to_bits_for_frame_rate(st->bitrate_bps, frame_rate) &&
          m > 0 && s - d * d / m > .10 * (m + s) &&
          stream_equiv_rate(0) >= quality_mode_threshold(prior_celt_voice * prior_celt_voice, stereo_width, voip_style, opus_mode_celt_only) &&
          celt_bandwidth(select_auto_bandwidth(celt_rate), celt_rate) == st->bandwidth &&
          8 * forecast < 12 * (2000 + 16 * 600) && stereo_downmix_leaks_audible_energy(pcm, frame_size)) {
        st->mode = opus_mode_celt_only;
        st->auto_bandwidth = select_auto_bandwidth(celt_rate);
        st->silk_mode.LBRR_coded = 0;
        equiv_rate = celt_rate;
      }
    }
    if (threshold_requested_silk && st->mode == opus_mode_hybrid && st->prev_mode == opus_mode_celt_only &&
        inherited_bandwidth && pre_floor_hybrid_bandwidth && st->bandwidth == incoming_bandwidth &&
        !(st->silk_mode.useInBandFEC && st->silk_mode.packetLossPercentage != 0) &&
        st->bitrate_bps - compute_silk_rate_for_hybrid(st->bitrate_bps, st->bandwidth, st->use_vbr,
                                                       st->stream_channels, false) >
            500 &&
        frame_metrics.stereo_coherence >= 0) {
      const auto live_stereo_width = 1.f - frame_metrics.stereo_coherence;
      if (live_stereo_width > stereo_width) {
        if (stream_equiv_rate(0) >= quality_mode_threshold(mode_voice_weight, live_stereo_width, voip_style, st->prev_mode)) {
          const auto destination_equiv_rate = stream_equiv_rate(opus_mode_celt_only);
          const int destination_auto_bandwidth = select_auto_bandwidth(destination_equiv_rate);
          if (celt_bandwidth(destination_auto_bandwidth, destination_equiv_rate) == st->bandwidth) {
            st->mode = opus_mode_celt_only;
            st->auto_bandwidth = destination_auto_bandwidth;
            equiv_rate = destination_equiv_rate;
          }
        }
      }
    }
  }
  celt_enc->midrate_quality_boost_bps = st->application == OPUS_APPLICATION_AUDIO && st->mode == opus_mode_celt_only &&
                                                frame_size == st->Fs / 50 && st->bitrate_bps >= audio_midrate_celt_quality_boost_min_bps &&
                                                st->bitrate_bps < audio_midrate_celt_quality_boost_max_bps
                                            ? audio_midrate_celt_quality_boost_bps
                                            : opus_int32{0};
  if (st->mode != opus_mode_celt_only && st->prev_mode == opus_mode_celt_only) {
    redundancy = 1;
    celt_to_silk = 1;
    prefill = previous_stereo_policy && stereo_policy_allowed ? 3 : 1;
    reset_encoder_silk_state(st);
  }
  const bool outer_vbr_eligible = st->use_vbr && st->vbr_constraint && st->user_bitrate_bps > 0;
  const auto activity_rate_scale = 48000.f / st->Fs;
  const bool native_audio_silk = outer_vbr_eligible && st->mode == opus_mode_silk_only &&
                                 st->application == OPUS_APPLICATION_AUDIO && !st->use_dtx && st->silk_mode.useInBandFEC == 0 &&
                                 st->bitrate_bps >= 12000 * st->channels && frame_metrics.energy >= .03f &&
                                 frame_metrics.energy < .1f && frame_metrics.mono_diff_ratio >= .0015f &&
                                 frame_metrics.mono_diff_ratio < .002f * activity_rate_scale * activity_rate_scale;
  if (native_audio_silk) {
    st->vbr_budget_reservoir_bits = 0;
    st->vbr_target_remainder = 0;
  }
  const bool governed_vbr = outer_vbr_eligible && st->mode == opus_mode_silk_only && !native_audio_silk;
  if (outer_vbr_eligible && st->mode != st->prev_mode) {
    reset_vbr_budget(st);
  }
  const opus_int32 requested_frame_bits =
      governed_vbr ? next_vbr_target_bits(st, frame_size) : bitrate_to_bits_for_frame_rate(st->bitrate_bps, frame_rate);
  const auto frame_budget = governed_vbr ? make_vbr_frame_budget(requested_frame_bits, st->vbr_budget_reservoir_bits) : vbr_frame_budget{.allocator_bits = 0, .max_bytes = max_data_bytes};
  const multiframe_encode_params params{governed_vbr, lsb_depth, redundancy, celt_to_silk, to_celt, prefill, equiv_rate, requested_frame_bits, quiet_silk_first_pass};
  if ((frame_size > st->Fs / 50 && (st->mode != opus_mode_silk_only)) || frame_size > 3 * st->Fs / 50) {
    return encode_multiframe_packet(st, pcm, frame_size, data, max_data_bytes, params, frame_budget);
  }
  if (frame_size > st->Fs / 50) {
    return encode_single_frame_with_storage<encoder_max_stage_samples>(st, pcm, frame_size, data, max_data_bytes, params, frame_metrics, frame_budget);
  }
  return st->channels == 1 ? encode_single_frame_with_storage<encoder_short_stage_samples_per_channel>(st, pcm, frame_size, data, max_data_bytes, params, frame_metrics, frame_budget)
                           : encode_single_frame_with_storage<encoder_short_stage_samples_per_channel * celt_max_channels>(st, pcm, frame_size, data, max_data_bytes, params, frame_metrics, frame_budget);
}

static void apply_voice_denoise(OpusEncoder* st, opus_res* pcm, int frame_size, const frame_activity_metrics& metrics, bool broadband) noexcept;

[[nodiscard]] static opus_val16 voip_noise_smoothing_for(const OpusEncoder* st, const frame_activity_metrics& metrics) noexcept {
  return st->voice_denoise != nullptr && st->bitrate_bps >= voip_voice_low_band_keep_min_bps && st->bitrate_bps <= 24000 &&
                 metrics.mono_diff_ratio > voip_noisy_voice_diff_ratio_min && metrics.mono_zero_cross_rate > voip_noisy_voice_zero_cross_min
             ? voip_noisy_voice_smoothing
             : 0.f;
}

struct voice_conditioning_coefficients {
  opus_val32 lf_coef, dc_coef, mid_hp_coef, mid_lp_coef;

  explicit voice_conditioning_coefficients(opus_int32 sample_rate) {
    constexpr opus_val32 lf_coef_hz = 150.f;
    constexpr opus_val32 dc_coef_hz = 5.f;
    lf_coef = 1.f - std::exp(-6.2831853f * lf_coef_hz / static_cast<opus_val32>(sample_rate));
    dc_coef = 1.f - std::exp(-6.2831853f * dc_coef_hz / static_cast<opus_val32>(sample_rate));
    mid_hp_coef = 1.f - std::exp(-6.2831853f * 300.f / static_cast<opus_val32>(sample_rate));
    mid_lp_coef = 1.f - std::exp(-6.2831853f * 3000.f / static_cast<opus_val32>(sample_rate));
  }
};

static void update_voice_conditioning(voice_conditioning_channel& state, const opus_res* pcm, int frame_size, int stride, opus_int32 sample_rate, const voice_conditioning_coefficients& coefficients) {
  const auto& [lf_coef, dc_coef, mid_hp_coef, mid_lp_coef] = coefficients;
  opus_val32 lf = state.cond_lf_state, dc = state.cond_init_done == 0 ? pcm[0] : state.cond_dc_state, lf_e = 0, tot_e = 0, mid_e = 0;
  opus_val32 mid_hp = state.cond_mid_hp, mid_hp2 = state.cond_mid_hp2, mid_lp = state.cond_mid_lp;
  double sample_sum = 0, raw_e = 0;
  for (int index = 0; index < frame_size; ++index) {
    const opus_val32 sample = pcm[index * stride];
    sample_sum += sample;
    raw_e += static_cast<double>(sample) * sample;
    dc += dc_coef * (sample - dc);
    const opus_val32 high = sample - dc;
    tot_e += high * high;
    lf += lf_coef * (high - lf);
    lf_e += lf * lf;
    mid_hp += mid_hp_coef * (high - mid_hp);
    const opus_val32 hp1 = high - mid_hp;
    mid_hp2 += mid_hp_coef * (hp1 - mid_hp2);
    const opus_val32 hp2 = hp1 - mid_hp2;
    mid_lp += mid_lp_coef * (hp2 - mid_lp);
    mid_e += mid_lp * mid_lp;
  }
  state.cond_lf_state = lf;
  state.cond_dc_state = dc;
  state.cond_mid_hp = mid_hp;
  state.cond_mid_hp2 = mid_hp2;
  state.cond_mid_lp = mid_lp;
  const opus_val32 samples = static_cast<opus_val32>(frame_size);
  const opus_val32 lf_abs = lf_e / samples;
  const opus_val32 mid_abs = mid_e / samples;
  const bool active = (tot_e / samples) > 1e-7f;
  const double frame_mean_d = sample_sum / samples;
  const opus_val32 frame_mean = static_cast<opus_val32>(frame_mean_d);
  const double raw_power_d = raw_e / samples;
  const double ac_power_d = std::max(0.0, raw_power_d - frame_mean_d * frame_mean_d);
  const opus_val32 ac_power = static_cast<opus_val32>(ac_power_d);
  const opus_val32 ac_rms = std::sqrt(ac_power);
  const bool low_ac = ac_rms < .01f;
  if (low_ac && (state.cond_init_done || raw_e > 0.0)) {
    if (state.cue_dc_seen == 0) {
      state.cue_dc_idle = frame_mean;
      state.cue_dc_seen = 1;
    } else {
      state.cue_dc_idle += (frame_mean - state.cue_dc_idle) * .2f;
    }
  }
  const bool dc_evidence = state.cue_dc_seen != 0 && std::fabs(state.cue_dc_idle) > .02f;
  const bool dc_fast = active && std::fabs(frame_mean) > .02f && std::fabs(frame_mean) > .8f * ac_rms;
  const bool evidence = active && lf_abs > 3e-6f && (lf_abs + mid_abs) > 1e-7f;
  const bool source_supported = ac_power > 3e-6f;
  const bool rumble_evidence = evidence && source_supported && lf_abs > 200.f * (mid_abs + 1e-20f);
  bool dirty_evidence = dc_evidence || rumble_evidence;
  const bool clean_evidence = evidence && mid_abs > 3e-4f && lf_abs < 20.f * (mid_abs + 1e-20f);
  const opus_int64 sample_count = static_cast<opus_int64>(frame_size);
  const opus_int64 run_need = static_cast<opus_int64>(100) * sample_rate / 1000;
  const opus_int64 release_need = static_cast<opus_int64>(300) * sample_rate / 1000;
  const opus_int64 expiry_need = static_cast<opus_int64>(400) * sample_rate / 1000;
  const opus_int64 fallback_need = static_cast<opus_int64>(3000) * sample_rate / 1000;
  state.cue_consec = dirty_evidence ? state.cue_consec + sample_count : 0;
  state.cue_rumble_consec = rumble_evidence ? state.cue_rumble_consec + sample_count : 0;
  state.cue_unknown_run = dirty_evidence || clean_evidence ? 0 : state.cue_unknown_run + sample_count;
  if (dirty_evidence) {
    state.cue_run = std::min(state.cue_run + sample_count, run_need);
  } else if (clean_evidence) {
    state.cue_run = state.cue_run > 2 * sample_count ? state.cue_run - 2 * sample_count : 0;
  } else if (state.cue_unknown_run >= expiry_need) {
    state.cue_run = 0;
  }
  if (state.cue_dirty == 0 &&
      (dc_fast || (dirty_evidence && state.cue_consec >= static_cast<opus_int64>(40) * sample_rate / 1000))) {
    state.cue_provisional = 1;
    state.cue_provisional_run = 0;
  }
  const bool dc_cleared = state.cue_dc_seen != 0 && std::fabs(state.cue_dc_idle) <= .02f;
  const bool floor_declined = state.cue_dirty != 0 &&
                              ((state.cue_lf_ref > 0.f && lf_abs < 0.5f * state.cue_lf_ref) ||
                               (dc_cleared && state.cue_rumble_consec == 0 && !rumble_evidence));
  state.cue_floor_hold = floor_declined ? state.cue_floor_hold + sample_count : 0;
  const bool adapting = !floor_declined && state.cue_dirty != 0 && lf_abs < 0.8f * state.cue_lf_ref;
  const opus_int64 adapt_need = static_cast<opus_int64>(2000) * sample_rate / 1000;
  if (adapting) {
    state.cue_adapt_run += sample_count;
    state.cue_adapt_sum += static_cast<opus_val64>(lf_abs) * sample_count;
    state.cue_adapt_count += sample_count;
    if (state.cue_adapt_run >= adapt_need) {
      state.cue_lf_ref = static_cast<opus_val32>(state.cue_adapt_sum / state.cue_adapt_count);
    }
  }
  if (!adapting || state.cue_adapt_run >= adapt_need) {
    state.cue_adapt_run = 0;
    state.cue_adapt_sum = 0;
    state.cue_adapt_count = 0;
  }
  const bool strict_clean = evidence && mid_abs > 3e-4f && lf_abs < 5.f * (mid_abs + 1e-20f);
  state.cue_strict_run = strict_clean ? state.cue_strict_run + sample_count : 0;
  const opus_int64 rumble_need = static_cast<opus_int64>(60) * sample_rate / 1000;
  if (state.cue_run >= run_need || state.cue_rumble_consec >= rumble_need) {
    if (state.cue_dirty == 0) {
      state.cue_lf_ref = lf_abs;
    }
    state.cue_dirty = 1;
    state.cue_released = 0;
  } else if (state.cue_dirty != 0 &&
             ((floor_declined && state.cue_floor_hold >= release_need) ||
              (strict_clean && state.cue_strict_run >= fallback_need))) {
    state.cue_dirty = 0;
    state.cue_released = 1;
    state.cue_strict_run = 0;
  }
  opus_val32 target = state.cond_score;
  if (active) {
    if (state.cue_dirty != 0) {
      target = 1.f;
      state.cue_provisional = 0;
      state.cue_provisional_run = 0;
    } else if (state.cue_provisional != 0) {
      state.cue_provisional_run += sample_count;
      if (state.cue_provisional_run > release_need) {
        state.cue_provisional = 0;
        target = 0.f;
      } else {
        target = (dirty_evidence || dc_fast) ? 1.f : (clean_evidence ? 0.f : state.cond_score);
      }
    } else {
      target = 0.f;
    }
  } else if (state.cue_dirty == 0 && state.cue_released != 0 && state.cond_score > 0.f) {
    target = 0.f;
  }
  if (!state.cond_started && (active || dc_evidence)) {
    state.cond_started = 1;
    state.cond_score = dirty_evidence || dc_fast ? 1.f : 0.f;
    state.cond_mix = state.cond_score;
    state.cue_provisional = dirty_evidence ? 1 : 0;
  } else if (state.cond_started) {
    const opus_val32 dt = static_cast<opus_val32>(frame_size) / static_cast<opus_val32>(sample_rate);
    const bool dc_driven = target == 1.f && (dc_fast || dc_evidence);
    const opus_val32 coef = (target > state.cond_score)
                                ? (dc_driven ? 1.f - std::exp(-dt / (static_cast<opus_val32>(20) * .001f)) : 1.f - std::exp(-dt / .10f))
                                : 1.f - std::exp(-dt / .80f);
    state.cond_score += coef * (target - state.cond_score);
  }
  if (state.cond_init_done == 0 && raw_e > 0.0) {
    state.cond_init_done = 1;
    state.raw_dc_memory = dc_fast ? frame_mean : pcm[0];
    state.hp_dc_memory = 0.f;
  }
}

static float voice_hum_frequency(std::span<const float> x) {
  float energy = 0.f, slope = 0.f;
  for (std::size_t i = 0; i < x.size(); ++i) {
    energy += x[i] * x[i];
    if (i > 0)
      slope += (x[i] - x[i - 1]) * (x[i] - x[i - 1]);
  }
  if (energy < 1e-5f || slope > .28f * energy || slope < .06f * energy)
    return 0.f;
  float hz;
  if (x.size() == 20) {
    std::array<float, 12> smooth{};
    for (int i = 0; i < 12; ++i)
      for (int j = 0; j < 9; ++j)
        smooth[i] += x[i + j];
    float dot = 0.f, norm = 0.f;
    for (int i = 1; i < 11; ++i) {
      dot += (smooth[i - 1] + smooth[i + 1]) * smooth[i];
      norm += smooth[i] * smooth[i];
    }
    if (!(dot > 1.83f * norm && dot < 1.92f * norm))
      return 0.f;
    hz = std::acos(dot / (2.f * norm)) * (500.f / std::numbers::pi_v<float>);
  } else {
    std::array<float, 11> error{};
    for (int lag = 14; lag <= 24; ++lag) {
      for (int i = lag; i < 40; ++i) {
        const float d = x[i] - x[i - lag];
        error[lag - 14] += d * d;
      }
      error[lag - 14] /= 40 - lag;
    }
    const auto i = std::min_element(error.begin(), error.end()) - error.begin();
    if (i == 0 || i == 10 || error[i] > .0015f * energy)
      return 0.f;
    const float a = error[i - 1], b = error[i], c = error[i + 1];
    const float lag = 14.f + i + .5f * (a - c) / (a + c - 2.f * b);
    hz = 1000.f / lag;
  }
  if (!(hz >= 45.f && hz <= 65.f))
    return 0.f;
  const float half = 500.f / hz;
  const int offset = static_cast<int>(half);
  const float frac = half - offset;
  float even = 0.f;
  for (std::size_t i = offset + 1; i < x.size(); ++i) {
    const float v = x[i] + std::lerp(x[i - offset], x[i - offset - 1], frac);
    even += v * v;
  }
  return even > .06f * energy && even < .85f * energy ? hz : 0.f;
}

static void suppress_voice_hum(voice_hum_filter& filter, const float* pcm, float* out, int len, int rate) {
  const bool starting = filter.held == 0;
  const int step = rate / 1000;
  for (int i = 0; i < len;) {
    const int n = std::min(len - i, step - filter.partial);
    for (int j = 0; j < n; ++j)
      filter.sum += pcm[i++];
    filter.partial += n;
    if (filter.partial != step)
      break;
    filter.means[filter.used++] = filter.sum / step;
    filter.sum = 0.f;
    filter.partial = 0;
    if (filter.used == 20 || filter.used == 40) {
      const float hz = voice_hum_frequency(std::span{filter.means}.first(filter.used));
      if (hz > 0.f && (filter.used == 20 || std::abs(filter.hz - hz) < 3.f)) {
        filter.hz = hz;
        filter.held = filter.used == 20 ? 20 : 600;
      } else if (!filter.held) {
        filter.hz = hz;
      } else {
        filter.held -= 20;
        if (filter.held == 0) {
          filter.memory = {};
          filter.hz = 0.f;
        }
      }
      if (filter.used == 40) {
        std::copy_n(filter.means.begin() + 20, 20, filter.means.begin());
        filter.used = 20;
      }
    }
  }
  if (!filter.held)
    return;
  for (int h = 0; h < 2; ++h) {
    auto& [s1, s2] = filter.memory[h];
    const float g = std::tan(std::numbers::pi_v<float> * (h + 1) * filter.hz / rate);
    const float k = starting ? .18f : .05f;
    const float a = 1.f / (1.f + g * (g + k));
    for (int i = 0; i < len; ++i) {
      const float v = a * (s1 + g * (out[i] - s2));
      s1 = 2.f * v - s1;
      s2 += (2.f * g) * v;
      out[i] -= k * v;
    }
  }
}

static bool voip_prepare_frame(OpusEncoder* st, silk_encoder* silk_enc, const opus_res* pcm, opus_res* frame_pcm, int frame_size, const frame_activity_metrics& frame_metrics) {
  const voice_conditioning_coefficients coefficients{st->Fs};
  const int hp_freq_smth1 = st->mode == opus_mode_celt_only ? silk_log_60_q15 : silk_encoder_channel_states(silk_enc)[0].sCmn.variable_HP_smth1_Q15;
  st->variable_HP_smth2_Q15 += silk_mul_wb(hp_freq_smth1 - st->variable_HP_smth2_Q15, fixed_q<16>(0.015f));
  const int cutoff_Hz = silk_log2lin(st->variable_HP_smth2_Q15 >> 8);
  const opus_int32 Fc_Q19 = 2471 * static_cast<opus_int16>(cutoff_Hz) / (st->Fs / 1000);
  const opus_int32 r_Q28 = (1 << 28) - 471 * Fc_Q19;
  const opus_int32 r_Q22 = r_Q28 >> 6;
  const opus_int32 fc_squared_Q22 = static_cast<opus_int32>((static_cast<opus_int64>(Fc_Q19) * Fc_Q19) >> 16);
  const opus_int32 A_Q28[2]{static_cast<opus_int32>((static_cast<opus_int64>(r_Q22) * (fc_squared_Q22 - (2 << 22))) >> 16),
                            static_cast<opus_int32>((static_cast<opus_int64>(r_Q22) * r_Q22) >> 16)};
  constexpr float inv28 = 1.f / (1 << 28);
  const std::array<opus_val32, 2> A{A_Q28[0] * inv28, A_Q28[1] * inv28};
  const opus_val32 r = r_Q28 * inv28;
  opus_val16 restoration = 0.f;
  if (st->channels == 1) {
    if (st->bitrate_bps <= 16000) {
      const auto diff = frame_metrics.mono_diff_ratio;
      restoration = diff >= .015f && diff < .055f ? voip_mid_diff_voice_low_band_keep
                                                  : 0.f;
    } else if (st->bitrate_bps <= 64000 && !st->use_dtx) {
      restoration = .30f;
    }
    if (st->bitrate_bps >= voip_voice_low_band_keep_min_bps && st->bitrate_bps < voip_noisy_voice_low_band_min_bps &&
        frame_metrics.energy < voip_noisy_voice_energy_max && frame_metrics.mono_diff_ratio > voip_quiet_hissy_voice_diff_ratio_min) {
      restoration = voip_quiet_hissy_voice_low_band_keep;
    }
  }
  const float dc_coefficient = 6.3f * 3 / st->Fs;
  const float dc_feedback = 1.f - dc_coefficient;
  const int stride = st->channels;
  const bool use_ac = st->bitrate_bps > 16000 && restoration > 0;
  for (int channel = 0; channel < stride; ++channel) {
    auto& state = st->conditioning[channel];
    update_voice_conditioning(state, pcm + channel, frame_size, stride, st->Fs, coefficients);
    opus_val32 hp0 = st->hp_mem[2 * channel], hp1 = st->hp_mem[2 * channel + 1], mix = state.cond_mix;
    float raw_memory = state.raw_dc_memory, hp_memory = state.hp_dc_memory;
    const opus_val32 step = (state.cond_score - state.cond_mix) / static_cast<opus_val32>(frame_size);
    for (int i = 0; i < frame_size; ++i) {
      const float raw = pcm[i * stride + channel];
      const opus_val32 filtered_input = r * raw;
      const opus_val32 hp = hp0 + filtered_input;
      hp0 = hp1 - hp * A[0] - 2.f * filtered_input;
      hp1 = -hp * A[1] + filtered_input + 1e-30f;
      float protected_sample = hp;
      if (stride == 1) {
        const float raw_ac = raw - raw_memory;
        const float hp_ac = hp - hp_memory;
        raw_memory = dc_coefficient * raw + 1e-30f + dc_feedback * raw_memory;
        hp_memory = dc_coefficient * hp + 1e-30f + dc_feedback * hp_memory;
        const float base = use_ac ? hp_ac : hp;
        protected_sample = base + restoration * (raw_ac - base);
      }
      mix += step;
      frame_pcm[i * stride + channel] = raw + mix * (protected_sample - raw);
    }
    st->hp_mem[2 * channel] = zero_tiny_float_mem(hp0);
    st->hp_mem[2 * channel + 1] = zero_tiny_float_mem(hp1);
    state.raw_dc_memory = zero_tiny_float_mem(raw_memory);
    state.hp_dc_memory = zero_tiny_float_mem(hp_memory);
    state.cond_mix = state.cond_score;
  }
  if (stride == 1) {
    if (!frame_metrics.is_silence)
      suppress_voice_hum(st->hum, pcm, frame_pcm, frame_size, st->Fs);
    else if (st->hum.used || st->hum.partial)
      st->hum = {};
  }
  if (st->channels != 1 || st->voice_denoise == nullptr) {
    return false;
  }
  const bool broadband = st->voice_denoise->model == VoiceDenoiseModel::broadband;
  if (broadband)
    apply_voice_denoise(st, frame_pcm, frame_size, frame_metrics, true);
  apply_voice_denoise_companion(*st->voice_denoise, frame_pcm, frame_size, voip_noise_smoothing_for(st, frame_metrics), frame_metrics.is_silence);
  if (st->bitrate_bps <= 16000 && frame_metrics.energy > .004f && frame_metrics.energy < .015f && frame_metrics.mono_diff_ratio > .04f &&
      frame_metrics.mono_diff_ratio < .18f && frame_metrics.mono_zero_cross_rate < .12f) {
    apply_previous_sample_tilt(frame_pcm, frame_size, 1, -.020f);
  }
  return broadband;
}

static bool opus_prepare_frame_highpass(OpusEncoder* st, silk_encoder* silk_enc, const opus_res* pcm, opus_res* frame_pcm, int frame_size, const frame_activity_metrics& frame_metrics) {
  if (st->application == OPUS_APPLICATION_VOIP) {
    const bool denoise_handled = voip_prepare_frame(st, silk_enc, pcm, frame_pcm, frame_size, frame_metrics);
    if (const auto gain = encoder_error_balance_filter_for(st); gain != 1.0f) {
      apply_previous_sample_tilt(frame_pcm, frame_size, st->channels, 0, gain);
    }
    return denoise_handled;
  }
  if (st->application != OPUS_APPLICATION_AUDIO) {
    if (st->channels == 2)
      dc_reject<2>(pcm, frame_pcm, st->hp_mem, frame_size, st->Fs);
    else
      dc_reject<1>(pcm, frame_pcm, st->hp_mem, frame_size, st->Fs);
    return false;
  }
  const bool low_z_mono = st->channels == 1 && frame_metrics.energy > 1e-4f && frame_metrics.mono_diff_ratio < .001f &&
                          frame_metrics.mono_zero_cross_rate < .005f;
  const bool quiet_tonal_stereo = st->channels == 2 && st->bitrate_bps < 20000 && frame_metrics.energy > 5e-5f &&
                                  frame_metrics.energy < .0008f && frame_metrics.mono_diff_ratio > .015f &&
                                  frame_metrics.mono_diff_ratio < .12f && frame_metrics.mono_zero_cross_rate > .025f &&
                                  frame_metrics.mono_zero_cross_rate < .12f;
  if (st->bitrate_bps < 20000) {
    if (st->preprocess_filter_state >= tonal_confirmation_frames) {
      --st->preprocess_filter_state;
    } else if (quiet_tonal_stereo) {
      st->preprocess_filter_state =
          st->preprocess_filter_state == tonal_confirmation_frames - 1 ? quiet_tonal_bypass_hold_frames : st->preprocess_filter_state + 1;
    } else {
      st->preprocess_filter_state = 0;
    }
  }
  const bool apply_mono_preprocess = st->channels == 1 && !low_z_mono && st->preprocess_filter_state <= 0 &&
                                     choose_audio_preprocess_mode(st) != audio_preprocess_speech;
  copy_n_items(pcm, static_cast<std::size_t>(frame_size * st->channels), frame_pcm);
  if (apply_mono_preprocess && st->bitrate_bps >= 20000 && st->bitrate_bps < 28000 && st->lightweight_music_score_Q7 > 16 &&
      st->lightweight_voice_score_Q7 == 0) {
    apply_previous_sample_tilt(frame_pcm, frame_size, 1, .08f);
  } else if (st->channels == 1 && st->bitrate_bps >= 28000 && st->bitrate_bps <= 40000 &&
             st->lightweight_high_z_tonal_Q7 < 64) {
    apply_previous_sample_tilt(frame_pcm, frame_size, 1, -.035f);
  }
  return false;
}

static opus_int32 opus_encode_frame_native(OpusEncoder* st, const opus_res* pcm, int frame_size, unsigned char* data, opus_int32 orig_max_data_bytes, opus_int32 allocator_target_bits, const frame_activity_metrics& metrics, int redundancy, int celt_to_silk, int prefill, opus_int32 equiv_rate, int to_celt, bool nonfinal_frame, int rate_servo_frames, std::span<opus_res> stage_storage, opus_int16* body_bytes, opus_int32 range_storage_bytes, bool quiet_silk_first_pass) {
  const auto history_samples = static_cast<std::size_t>(st->encoder_buffer * st->channels);
  copy_n_items(encoder_delay_buffer(st), history_samples, stage_storage.data());
  const bool emit_dtx = st->use_dtx && should_emit_dtx(st, metrics, frame_size);
  const bool skip_celt_for_dtx = emit_dtx && st->mode == opus_mode_hybrid;
  int ret = 0, redundancy_bytes = 0, nb_compr_bytes;
  opus_int32 nBytes = 0;
  ec_enc enc;
  opus_uint32 redundant_rng = 0;
  auto celt_pcm = stage_storage.subspan(static_cast<std::size_t>((st->encoder_buffer - encoder_delay_compensation(st)) * st->channels));
  auto frame_pcm = stage_storage.subspan(history_samples);
  const int max_data_bytes = std::min<opus_int32>(orig_max_data_bytes, 1276);
  const int body_cap = max_data_bytes - 1;
  const bool expanded_range_storage = st->mode == opus_mode_silk_only && st->use_vbr && orig_max_data_bytes < 1276 &&
                                      range_storage_bytes > orig_max_data_bytes;
  const int storage_max_data_bytes = expanded_range_storage ? std::min<opus_int32>(range_storage_bytes, 1276) : orig_max_data_bytes;
  const int frame_rate = st->Fs / frame_size;
  st->rangeFinal = 0;
  auto* silk_enc = encoder_uses_silk(st->application) ? encoder_silk_state(st) : nullptr;
  auto* celt_enc = encoder_celt_state(st);
  const int celt_lm = std::countr_zero(static_cast<unsigned>(frame_size * celt_enc->upsample / celt_short_mdct_size));
  const bool celt_history_ready = celt_enc->prefilter_history_valid;
  bool celt_history_current = false;
  if (st->mode == opus_mode_silk_only || skip_celt_for_dtx) {
    reset_signal_bandwidth(celt_enc);
  }
  auto refresh_redundancy = [&] {
    redundancy_bytes = compute_redundancy_bytes(max_data_bytes, st->bitrate_bps, frame_rate, st->stream_channels);
    redundancy = redundancy_bytes != 0;
  };
  const auto prime_celt = [&](const opus_res* next_pcm) {
    unsigned char dummy[2];
    celt_encode_with_ec(celt_enc, next_pcm - st->channels * (st->Fs / 400), st->Fs / 400, dummy, 2, nullptr);
  };
  const auto encode_redundant_frame = [&](const opus_res* redundant_pcm, bool primed) {
    celt_enc->start = 0;
    celt_enc->vbr = 0;
    celt_enc->bitrate = -1;
    if (primed)
      prime_celt(redundant_pcm);
    const int err = celt_encode_with_ec(celt_enc, redundant_pcm, st->Fs / 200, data + nb_compr_bytes, redundancy_bytes, nullptr);
    redundant_rng = celt_enc->rng;
    return err >= 0;
  };
  int curr_bandwidth = st->bandwidth;
  if (st->silk_bw_switch) {
    redundancy = 1;
    celt_to_silk = 1;
    st->silk_bw_switch = 0;
    prefill = 2;
  }
  if (st->mode == opus_mode_celt_only || skip_celt_for_dtx) {
    redundancy = 0;
  }
  if (redundancy) {
    refresh_redundancy();
  }
  opus_int32 nominal_target_bits = bitrate_to_bits_for_frame_rate(st->bitrate_bps, frame_rate);
  if (rate_servo_enabled(st)) {
    nominal_target_bits += std::clamp(st->rate_servo_bits / (256 * rate_servo_frames), -nominal_target_bits / 4,
                                      nominal_target_bits / 2);
  }
  funded_lbrr_packet funding;
  const auto* lbrr_state = silk_enc == nullptr ? nullptr : silk_enc->lbrr;
  const bool known_earned_credit = lbrr_state != nullptr && (lbrr_state->channels[0].enabled & 4) == 0;
  const bool fundable_hybrid = known_earned_credit && st->mode == opus_mode_hybrid && st->prev_mode == opus_mode_hybrid &&
                               st->use_vbr && st->vbr_constraint && st->user_bitrate_bps > 0 &&
                               st->silk_mode.useInBandFEC && st->silk_mode.packetLossPercentage > 0 &&
                               frame_size <= st->Fs / 50 && body_bytes == nullptr && st->silk_mode.inWBmodeWithoutVariableLP &&
                               !redundancy && !prefill && !nonfinal_frame && !emit_dtx;
  if (fundable_hybrid) {
    const auto earned_bits = std::max<opus_int32>(0, st->vbr_budget_reservoir_bits);
    funding.available_bits = earned_bits > 0 ? earned_bits : 288;
    funding.supplemental = earned_bits == 0;
    funding.physical_bits = (storage_max_data_bytes - 1) * 8;
    funding.celt_reserve_bits = hybrid_celt_funding_reserve(celt_lm, st->stream_channels, bandwidth_to_endband(curr_bandwidth), nominal_target_bits);
    funding.generate = !st->silk_mode.LBRR_coded;
  }

  allocator_target_bits = allocator_target_bits > 0 ? allocator_target_bits : nominal_target_bits;
  const bool transition = expanded_range_storage && redundancy_bytes > 0;
  const opus_int32 silk_target_bits = st->mode == opus_mode_hybrid || transition ? nominal_target_bits : allocator_target_bits;
  const int target_capacity_bytes = expanded_range_storage ? std::min(storage_max_data_bytes, max_data_bytes + redundancy_bytes) : max_data_bytes;
  const int bits_target = std::min(8 * (target_capacity_bytes - redundancy_bytes), silk_target_bits) - 8;
  const opus_int32 allocator_bitrate_bps = bits_to_bitrate_for_frame_rate(allocator_target_bits, frame_rate);
  data += 1;
  ec_enc_init(&enc, data, storage_max_data_bytes - 1);
  const bool denoise_handled = opus_prepare_frame_highpass(st, silk_enc, pcm, frame_pcm.data(), frame_size, metrics);
  if (st->use_dtx && metrics.energy <= dtx_digital_silence_max_energy && metrics.mono_zero_cross_rate == 0) {
    zero_n_items(frame_pcm.data(), static_cast<std::size_t>(frame_size * st->channels));
  }
  if (st->voice_denoise != nullptr && !denoise_handled) {
    apply_voice_denoise(st, frame_pcm.data(), frame_size, metrics, false);
  }
  copy_n_items(stage_storage.data() + frame_size * st->channels, history_samples, encoder_delay_buffer(st));
  opus_val16 HB_gain = 1.0f;
  if (st->mode != opus_mode_celt_only) {
    const opus_int32 total_bitRate = bits_to_bitrate_for_frame_rate(bits_target, frame_rate);
    if (st->mode == opus_mode_hybrid) {
      st->silk_mode.bitRate =
          compute_silk_rate_for_hybrid(total_bitRate, curr_bandwidth, st->use_vbr, st->stream_channels, st->silk_mode.LBRR_coded != 0);
      const opus_int32 celt_rate = total_bitRate - st->silk_mode.bitRate;
      HB_gain = 1.0f - std::exp2(-celt_rate * (1.f / 1024));
    } else {
      st->silk_mode.bitRate = total_bitRate;
    }
    st->silk_mode.payloadSize_ms = 1000 * frame_size / st->Fs;
    st->silk_mode.nChannelsAPI = st->channels;
    st->silk_mode.nChannelsInternal = st->stream_channels;
    st->silk_mode.desiredInternalSampleRate = curr_bandwidth == 1101 ? 8000 : curr_bandwidth == 1102 ? 12000
                                                                                                     : 16000;
    st->silk_mode.minInternalSampleRate = st->mode == opus_mode_hybrid ? 16000 : 8000;
    st->silk_mode.maxInternalSampleRate = 16000;
    if (st->mode == opus_mode_silk_only) {
      opus_int32 effective_max_rate = bits_to_bitrate_for_frame_rate(max_data_bytes * 8, frame_rate);
      if (frame_rate > 50) {
        effective_max_rate = effective_max_rate * 2 / 3;
      }
      st->silk_mode.maxInternalSampleRate = effective_max_rate < 7000 ? 8000 : effective_max_rate < 8000 ? 12000
                                                                                                         : 16000;
      st->silk_mode.desiredInternalSampleRate = std::min(st->silk_mode.desiredInternalSampleRate, st->silk_mode.maxInternalSampleRate);
    }
    st->silk_mode.useCBR = !st->use_vbr && st->mode != opus_mode_hybrid && !quiet_silk_first_pass;
    st->silk_mode.packet_cbr = !st->use_vbr;
    st->silk_mode.maxBits = body_cap * 8;
    if (redundancy && redundancy_bytes >= 2) {
      st->silk_mode.maxBits -= redundancy_bytes * 8 + 1 + (st->mode == opus_mode_hybrid ? 20 : 0);
    }
    if (st->mode == opus_mode_hybrid) {
      if (!st->use_vbr) {
        const auto reserved_bits = st->silk_mode.bitRate * frame_size / st->Fs;
        const auto other_bits = std::max<opus_int32>(0, st->silk_mode.maxBits - reserved_bits);
        st->silk_mode.maxBits = std::max<opus_int32>(0, st->silk_mode.maxBits - other_bits * 3 / 4);
      } else {
        opus_int32 maxBitRate = compute_silk_rate_for_hybrid(st->silk_mode.maxBits * frame_rate, curr_bandwidth, st->use_vbr,
                                                             st->stream_channels, st->silk_mode.LBRR_coded != 0);
        st->silk_mode.maxBits = bitrate_to_bits_for_frame_rate(maxBitRate, frame_rate);
      }
    }
    if (prefill) {
      opus_int32 zero = 0;
      int prefill_offset = st->channels * (st->encoder_buffer - st->delay_compensation - st->Fs / 400);
      gain_fade(stage_storage.data() + prefill_offset, prefill == 3 ? .75f : 0.f, 1.0f, st->Fs / 400, st->channels, st->Fs);
      if (prefill == 3) {
        for (int i = 0; i < prefill_offset; ++i) {
          stage_storage[i] *= .75f;
        }
      } else {
        zero_n_items(stage_storage.data(), static_cast<std::size_t>(prefill_offset));
      }
      silk_Encode(silk_enc, &st->silk_mode, stage_storage.data(), st->encoder_buffer, nullptr, &zero, prefill);
      st->silk_mode.opusCanSwitch = 0;
    }
    const auto channels = silk_encoder_channel_states(silk_enc);
    for (int channel = 0; channel < st->channels; ++channel) {
      auto& omission = channels[channel].sCmn.dtx_omitted;
      omission = static_cast<opus_int8>((omission & 1) | (emit_dtx ? 2 : 0));
    }
    silk_Encode(silk_enc, &st->silk_mode, frame_pcm.data(), frame_size, &enc, &nBytes, 0, fundable_hybrid ? &funding : nullptr);
    if (st->mode == opus_mode_silk_only) {
      curr_bandwidth = st->silk_mode.internalSampleRate == 8000 ? 1101 : st->silk_mode.internalSampleRate == 12000 ? 1102
                                                                                                                   : 1103;
    }
    st->silk_mode.opusCanSwitch = st->silk_mode.switchReady && !nonfinal_frame && !encoder_is_in_dtx(st);
    if (nBytes == 0) {
      celt_enc->prefilter_history_valid = false;
      reset_signal_bandwidth(celt_enc);
      data[-1] = gen_toc(st->mode, frame_rate, curr_bandwidth, st->stream_channels);
      return finalize_dtx_packet(st, data - 1, 1, emit_dtx);
    }
    if (st->silk_mode.opusCanSwitch) {
      refresh_redundancy();
      celt_to_silk = 0;
      st->silk_bw_switch = 1;
    }
  }
  celt_enc->end = bandwidth_to_endband(curr_bandwidth);
  celt_enc->stream_channels = st->stream_channels;
  celt_enc->bitrate = -1;
  if (st->mode != opus_mode_silk_only) {
    celt_enc->prediction_disabled = st->prev_mode == 0 || st->previous_frame_omitted;
  }
  if (st->prev_HB_gain < 1.0f || HB_gain < 1.0f) {
    gain_fade(celt_pcm.data(), st->prev_HB_gain, HB_gain, frame_size, st->channels, st->Fs);
  }
  st->prev_HB_gain = HB_gain;
  if (st->mode != opus_mode_hybrid || st->stream_channels == 1)
    st->silk_mode.stereoWidth_Q14 = equiv_rate > 32000 || (st->mode == opus_mode_celt_only && st->stream_channels == 2)
                                        ? 16384
                                    : equiv_rate < 16000 ? 0
                                                         : 16384 - 2048 * static_cast<opus_int32>(32000 - equiv_rate) / (equiv_rate - 14000);
  if (st->channels == 2 && (st->hybrid_stereo_width_Q14 < (1 << 14) || st->silk_mode.stereoWidth_Q14 < (1 << 14))) {
    stereo_fade(celt_pcm.data(), st->hybrid_stereo_width_Q14, st->silk_mode.stereoWidth_Q14, frame_size, st->Fs);
    st->hybrid_stereo_width_Q14 = st->silk_mode.stereoWidth_Q14;
  }
  if (st->mode != opus_mode_celt_only && ec_tell(&enc) + 17 + 20 * (st->mode == opus_mode_hybrid) <= 8 * body_cap) {
    if (st->mode == opus_mode_hybrid) {
      ec_enc_bit_logp(&enc, redundancy, 12);
    }
    if (redundancy) {
      ec_enc_bit_logp(&enc, celt_to_silk, 1);
      const int max_redundancy = body_cap - ((ec_tell(&enc) + (st->mode == opus_mode_hybrid ? 18 : 7)) >> 3);
      redundancy_bytes = std::min(max_redundancy, redundancy_bytes);
      redundancy_bytes = std::clamp(redundancy_bytes, 2, 257);
      if (st->mode == opus_mode_hybrid) {
        ec_enc_uint(&enc, redundancy_bytes - 2, 256);
      }
    }
  } else {
    redundancy = 0;
  }
  if (!redundancy) {
    st->silk_bw_switch = 0;
    redundancy_bytes = 0;
  }
  if (st->mode == opus_mode_silk_only) {
    ret = (ec_tell(&enc) + 7) >> 3;
    ec_enc_done(&enc);
    nb_compr_bytes = ret;
  } else {
    nb_compr_bytes = body_cap - redundancy_bytes;
    ec_enc_shrink(&enc, nb_compr_bytes);
  }
  if (st->mode == opus_mode_hybrid) {
    celt_enc->silk_info = {st->silk_mode.offset, allocator_bitrate_bps,
                           bits_to_bitrate_for_frame_rate((static_cast<int>(nBytes) - funding.silk_bytes) * 8, frame_rate), st->silk_mode.signalType};
  }
  if (redundancy && celt_to_silk) {
    if (!encode_redundant_frame(celt_pcm.data(), false)) {
      return -3;
    }
    celt_encoder_reset_state(celt_enc);
  }
  celt_enc->start = st->mode == opus_mode_celt_only ? 0 : 17;
  celt_enc->content_vbr = false;
  if (st->mode != opus_mode_silk_only) {
    celt_enc->vbr = st->use_vbr;
    if (st->use_vbr) {
      celt_enc->loss_rate = st->silk_mode.packetLossPercentage;
      if (st->mode == opus_mode_hybrid) {
        opus_int32 celt_vbr_bps = allocator_bitrate_bps - st->silk_mode.bitRate;
        celt_enc->bitrate = std::min<opus_int32>(std::max<opus_int32>(500, celt_vbr_bps), 750000 * celt_enc->channels);
        celt_enc->constrained_vbr = 0;
      } else {
        celt_enc->constrained_vbr = st->vbr_constraint;
        celt_enc->content_vbr = st->application == OPUS_APPLICATION_AUDIO && st->bandwidth == 1105 && st->bitrate_bps < 56000 &&
                                nominal_target_bits >= 8 * (30 + 5 * celt_lm);
        celt_enc->bitrate = std::min<opus_int32>(allocator_bitrate_bps, 750000 * celt_enc->channels);
      }
    }
    const bool encode_celt_frame = !skip_celt_for_dtx && ec_tell(&enc) <= 8 * nb_compr_bytes;
    if ((st->mode != st->prev_mode || (encode_celt_frame && !celt_history_ready)) &&
        st->prev_mode > 0 && encoder_uses_silk(st->application)) {
      if (!redundancy || !celt_to_silk) {
        celt_encoder_reset_state(celt_enc);
      }
      prime_celt(celt_pcm.data());
      celt_enc->prediction_disabled = true;
    }
    if (st->prev_channels != st->stream_channels) {
      reset_signal_bandwidth(celt_enc);
      clear_coarse_rd_successor(celt_enc);
    }
    if (skip_celt_for_dtx || ec_tell(&enc) > 8 * nb_compr_bytes ||
        (ret = celt_encode_with_ec(celt_enc, celt_pcm.data(), frame_size, nullptr, nb_compr_bytes, &enc, st->mode == opus_mode_hybrid && allow_stereo_policy(st, frame_size) && st->stereo_recovery_frames > 0 && st->stereo_recovery_frames < 255, funding.reserved_bytes, funding.prefix_frac,
                                   st->mode == opus_mode_celt_only && st->vbr_constraint && body_bytes == nullptr &&
                                       8 * (max_data_bytes - 1) <= nominal_target_bits)) < 0) {
      reset_signal_bandwidth(celt_enc);
      clear_coarse_rd_successor(celt_enc);
      if (ret < 0)
        return -3;
    } else if (redundancy && celt_to_silk && st->mode == opus_mode_hybrid && nb_compr_bytes != ret) {
      move_n_items(data + nb_compr_bytes, static_cast<std::size_t>(redundancy_bytes), data + ret);
      nb_compr_bytes = ret + redundancy_bytes;
    }
    celt_history_current = encode_celt_frame;
    st->rangeFinal = celt_enc->rng;
  } else {
    clear_coarse_rd_successor(celt_enc);
    st->rangeFinal = enc.rng;
  }
  if (redundancy && !celt_to_silk) {
    if (st->mode == opus_mode_hybrid) {
      nb_compr_bytes = ret;
      ec_enc_shrink(&enc, nb_compr_bytes);
    }
    celt_encoder_reset_state(celt_enc);
    celt_enc->prediction_disabled = true;
    if (!encode_redundant_frame(celt_pcm.data() + st->channels * (frame_size - st->Fs / 200), true)) {
      return -3;
    }
    celt_history_current = true;
  }
  data--;
  data[0] = gen_toc(st->mode, frame_rate, curr_bandwidth, st->stream_channels);
  st->rangeFinal ^= redundant_rng;
  st->prev_mode = to_celt ? opus_mode_celt_only : st->mode;
  st->prev_channels = st->stream_channels;
  st->prev_framesize = frame_size;
  const int tell_bits = ec_tell(&enc);
  if (tell_bits > body_cap * 8) {
    if (expanded_range_storage && !st->use_dtx && body_cap >= 3 && tell_bits == body_cap * 8 + 1 && enc.error == 0 &&
        enc.offs == static_cast<opus_uint32>(body_cap)) {
      ret = body_cap;
    } else {
      reset_signal_bandwidth(celt_enc);
      clear_coarse_rd_successor(celt_enc);
      if (max_data_bytes < 2) {
        return -2;
      }
      data[1] = 0;
      ret = 1;
      st->rangeFinal = 0;
      if (st->mode == opus_mode_silk_only)
        celt_history_current = false;
    }
  } else if (st->mode == opus_mode_silk_only && !redundancy) {
    for (; ret > 2 && data[ret] == 0; --ret) {}
  }
  celt_enc->prefilter_history_valid = celt_history_current;
  ret += 1 + redundancy_bytes;
  if (body_bytes != nullptr) {
    *body_bytes = static_cast<opus_int16>(ret - 1);
  }
  if (!st->use_vbr) {
    if (ret != orig_max_data_bytes) {
      if (ret > orig_max_data_bytes || ret > 1276)
        return -3;
      if (body_bytes == nullptr)
        write_packet_frames(data, std::array{static_cast<opus_int16>(ret - 1)}, data, orig_max_data_bytes, true);
    }
    ret = orig_max_data_bytes;
  }
  return finalize_dtx_packet(st, data, ret, emit_dtx);
}

struct voice_denoise_coefficients {
  opus_val16 low, middle;
};

[[nodiscard]] static constexpr auto voice_denoise_filter_coefficients(opus_int32 sample_rate) noexcept -> voice_denoise_coefficients {
  switch (sample_rate) {
  case 8000:
    return {.low = .20991872f, .middle = .91899741f};
  case 12000:
    return {.low = .14536400f, .middle = .84000230f};
  case 16000:
    return {.low = .11113483f, .middle = .74702048f};
  case 24000:
    return {.low = .07553475f, .middle = .60000285f};
  default:
    return {.low = .03850884f, .middle = .36754672f};
  }
}

[[nodiscard]] static auto voice_denoise_noise_weights(voice_denoise_coefficients coefficients) noexcept -> std::array<opus_val32, 3> {
  const float low = coefficients.low / (2.f - coefficients.low);
  const float middle = coefficients.middle / (2.f - coefficients.middle);
  const float cross = coefficients.low * coefficients.middle / (coefficients.low + coefficients.middle - coefficients.low * coefficients.middle);
  const float high = 2.f * (1.f - coefficients.middle) * (1.f - coefficients.middle) / (2.f - coefficients.middle);
  return {low, low + middle - 2.f * cross, high};
}

static void apply_voice_denoise(OpusEncoder* st, opus_res* pcm, int frame_size, const frame_activity_metrics& metrics, bool broadband) noexcept {
  auto* state = st->voice_denoise;
  if (metrics.is_silence) {
    reset_voice_denoise_state(*state);
    return;
  }
  const int previous_activity = previous_silk_activity_q8(st);
  const bool silk_noise_activity = previous_activity >= 0 && previous_activity < dtx_noise_activity_max_Q8 && st->lightweight_vad_score_Q7 < 24 &&
                                   st->lightweight_music_score_Q7 < 24 && st->lightweight_harmonic_music_Q7 < 24 &&
                                   st->lightweight_high_z_tonal_Q7 < 24;
  const bool noise_shape = metrics.energy > 2e-4f && metrics.energy < .03f &&
                           (silk_noise_activity || (metrics.mono_diff_ratio > .40f && metrics.mono_zero_cross_rate > .22f));
  const bool attenuating = state->gain != std::array<opus_val16, 3>{1, 1, 1} || state->target_gain != std::array<opus_val16, 3>{1, 1, 1};
  if (!broadband && !noise_shape && state->hold_samples <= 0 && !attenuating) {
    state->evidence_samples = std::max(0, state->evidence_samples - frame_size);
    if (state->evidence_samples == 0) {
      state->confidence = 0;
    }
    state->initialized = false;
    return;
  }

  if (!state->initialized) {
    state->lowpass.fill(pcm[0]);
  }
  const auto coefficients = voice_denoise_filter_coefficients(st->Fs);
  const auto split_bands = [&coefficients](std::array<opus_val32, 2>& filter, opus_val32 sample, bool update) {
    if (update) {
      filter[0] += coefficients.low * (sample - filter[0]);
      filter[1] += coefficients.middle * (sample - filter[1]);
    }
    return std::array{filter[0], filter[1] - filter[0], sample - filter[1]};
  };
  const auto start_gain = state->gain;
  const auto end_gain = state->target_gain;
  std::array<opus_val32, 3> energy{};
  const auto gain_step = 1.f / frame_size;
  std::array<std::array<opus_val32, 2>, celt_max_frame_samples> lowpass_cache;
  const bool cache_lowpass = broadband && frame_size <= celt_max_frame_samples;
  auto analysis_lowpass = state->lowpass;
  for (int i = 0; i < frame_size; ++i) {
    const auto bands = split_bands(analysis_lowpass, pcm[i], true);
    if (cache_lowpass) {
      lowpass_cache[i] = analysis_lowpass;
    }
    for (int band = 0; band < 3; ++band) {
      energy[band] += bands[band] * bands[band];
    }
    if (attenuating && !broadband) {
      const auto position = (i + 1) * gain_step;
      pcm[i] = std::clamp(bands[0] * (start_gain[0] + position * (end_gain[0] - start_gain[0])) +
                              bands[1] * (start_gain[1] + position * (end_gain[1] - start_gain[1])) +
                              bands[2] * (start_gain[2] + position * (end_gain[2] - start_gain[2])),
                          -1.f, 1.f);
    }
  }
  auto lowpass = std::exchange(state->lowpass, analysis_lowpass);
  if (!broadband)
    state->gain = end_gain;
  for (auto& band_energy : energy) {
    band_energy *= gain_step;
  }

  const bool initialized = std::exchange(state->initialized, true);
  const auto previous_high_energy = std::exchange(state->previous_high_energy, energy[2]);
  const bool stable_noise = initialized && std::min(energy[2], previous_high_energy) > .72f * std::max(energy[2], previous_high_energy) && noise_shape;
  const int reference_frame_size = st->Fs / 50;
  const auto frame_rate_for = [&](opus_val16 rate) {
    return frame_size == reference_frame_size
               ? rate
               : 1.f - std::pow(1.f - rate, static_cast<float>(frame_size) / static_cast<float>(reference_frame_size));
  };
  if (broadband) {
    const auto fractions = voice_denoise_noise_weights(coefficients);
    const float observed = energy[2] / fractions[2];
    if (const bool below = observed < state->noise_variance; below || stable_noise) {
      const float rate = frame_rate_for(below ? .25f : .008f);
      state->noise_variance += rate * (observed - state->noise_variance);
    }
    std::array<opus_val16, 3> gain_base, gain_delta;
    for (int band = 0; band < 3; ++band) {
      state->target_gain[band] = std::sqrt(std::clamp(1.f - state->noise_variance * fractions[band] / (energy[band] + 1e-20f), 0.f, 1.f));
      const auto delta = state->target_gain[band] - start_gain[band];
      const bool restoring = state->target_gain[band] > start_gain[band];
      gain_base[band] = restoring ? start_gain[band] + delta : start_gain[band];
      gain_delta[band] = restoring ? 0.f : delta;
    }
    for (int i = 0; i < frame_size; ++i) {
      if (cache_lowpass) {
        lowpass = lowpass_cache[i];
      }
      const auto bands = split_bands(lowpass, pcm[i], !cache_lowpass);
      const float position = (i + 1) * gain_step;
      pcm[i] = std::clamp(bands[0] * (gain_base[0] + position * gain_delta[0]) +
                              bands[1] * (gain_base[1] + position * gain_delta[1]) +
                              bands[2] * (gain_base[2] + position * gain_delta[2]),
                          -1.f, 1.f);
    }
    state->gain = state->target_gain;
    return;
  }
  state->evidence_samples = stable_noise
                                ? std::min(8 * reference_frame_size, state->evidence_samples + frame_size)
                                : std::max(0, state->evidence_samples - frame_size);
  const bool confirmed = state->evidence_samples >= 6 * reference_frame_size;
  if (confirmed) {
    state->hold_samples = (st->bitrate_bps <= 16000 ? 1 : 5) * reference_frame_size;
  } else if (state->hold_samples > 0) {
    state->hold_samples = std::max(0, state->hold_samples - frame_size);
  }

  for (int band = 0; band < 3; ++band) {
    if (!initialized) {
      state->noise_energy[band] = energy[band];
    } else {
      const auto rate = frame_rate_for(energy[band] < state->noise_energy[band] ? .25f : stable_noise ? .008f
                                                                                                      : .0005f);
      state->noise_energy[band] += rate * (energy[band] - state->noise_energy[band]);
    }
  }

  const auto observed_confidence = silk_noise_activity
                                       ? 1.f - static_cast<float>(previous_activity) / dtx_noise_activity_max_Q8
                                   : st->lightweight_voice_score_Q7 > 32
                                       ? std::min(std::clamp((metrics.mono_diff_ratio - 1.8f) * 5.f, 0.f, 1.f), std::clamp((metrics.mono_zero_cross_rate - .46f) * 25.f, 0.f, 1.f))
                                       : std::min(std::clamp((metrics.mono_diff_ratio - .35f) / .30f, 0.f, 1.f), std::clamp((metrics.mono_zero_cross_rate - .18f) / .24f, 0.f, 1.f));
  state->confidence += noise_shape ? frame_rate_for(.35f) * (observed_confidence - state->confidence) : -frame_rate_for(.15f) * state->confidence;
  const auto noise_fraction = (state->noise_energy[0] + state->noise_energy[1] + state->noise_energy[2]) /
                              (energy[0] + energy[1] + energy[2] + 1e-20f);
  const auto raw_confidence = state->confidence * std::clamp((noise_fraction - .45f) / .35f, 0.f, 1.f);
  const auto confidence_floor = st->bitrate_bps <= 16000 ? .50f : .25f;
  const auto denoise_confidence = raw_confidence > confidence_floor ? (raw_confidence - confidence_floor) / (1.f - confidence_floor) : 0.f;

  constexpr std::array<opus_val16, 3> strength{.15f, .42f, .68f};
  const bool protect_voice = st->lightweight_voice_score_Q7 > 72 || metrics.energy < .001f;
  const std::array<opus_val16, 3> floor = protect_voice ? std::array<opus_val16, 3>{.98f, .90f, .72f}
                                                        : std::array<opus_val16, 3>{.94f, .76f, .48f};
  for (int band = 0; band < 3; ++band) {
    const auto ratio = std::clamp(state->noise_energy[band] / (energy[band] + 1e-20f), 0.f, 1.f);
    const auto attenuation = strength[band] * ratio * denoise_confidence;
    const auto desired = state->hold_samples > 0 ? std::max(floor[band], 1.f - attenuation) : 1.f;
    const auto rate = frame_rate_for(desired < state->target_gain[band] ? .35f : .65f);
    state->target_gain[band] += rate * (desired - state->target_gain[band]);
  }
  if (state->model == VoiceDenoiseModel::undecided && confirmed) {
    const auto weights = voice_denoise_noise_weights(coefficients);
    const float low = weights[0], mid_band = weights[1], high = weights[2];
    const bool broadband = state->confidence >= .9f && state->noise_energy[0] * high >= .25f * low * state->noise_energy[2] &&
                           state->noise_energy[0] * high <= 4.f * low * state->noise_energy[2] &&
                           state->noise_energy[1] * high >= .5f * mid_band * state->noise_energy[2] &&
                           state->noise_energy[1] * high <= 2.f * mid_band * state->noise_energy[2];
    state->model = broadband ? VoiceDenoiseModel::broadband : VoiceDenoiseModel::conservative;
    if (broadband) {
      const auto smoothing = voip_noise_smoothing_for(st, metrics);
      const auto gain = encoder_error_balance_filter_for(st);
      const auto tilt_power = (1.f - smoothing) * (1.f - smoothing) + smoothing * smoothing -
                              smoothing * (1.f - smoothing) * coefficients.middle;
      state->noise_variance = state->noise_energy[2] / (high * tilt_power * gain * gain);
    }
  }
}

static int replace_sealed_silk_backup(OpusEncoder* st, unsigned char* data, int bytes) noexcept;

template <std::size_t Capacity>
static int encode_pcm16_input(OpusEncoder* st, const opus_int16* pcm, int frame_size, unsigned char* data, int max_data_bytes) noexcept {
  std::array<opus_res, Capacity> input_storage;
  for (int index = 0; index < frame_size * st->channels; ++index) {
    input_storage[index] = pcm[index] * (1.0f / 32768.0f);
  }
  return encode_native(st, input_storage.data(), frame_size, data, max_data_bytes, 16, false);
}

int opus_encode(OpusEncoder* st, const opus_int16* pcm, int analysis_frame_size, unsigned char* data, int max_data_bytes) noexcept {
  if (st == nullptr || !has_required_storage(pcm, analysis_frame_size) || !has_required_storage(data, max_data_bytes)) {
    return OPUS_BAD_ARG;
  }
  const int frame_size = frame_size_select(analysis_frame_size, st->Fs);
  if (frame_size <= 0) {
    return -1;
  }
  constexpr int short_capacity = celt_max_frame_samples * celt_max_channels;
  const int bytes = frame_size * st->channels <= short_capacity ? encode_pcm16_input<short_capacity>(st, pcm, frame_size, data, max_data_bytes)
                                                                : encode_pcm16_input<opus_max_pcm_samples>(st, pcm, frame_size, data, max_data_bytes);
  return replace_sealed_silk_backup(st, data, bytes);
}

int opus_encode(OpusEncoder* st, std::span<const opus_int16> pcm, std::span<unsigned char> packet) noexcept {
  if (st == nullptr || packet.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return OPUS_BAD_ARG;
  }
  const int frame_size = interleaved_frame_size(pcm.size(), st->channels);
  return frame_size < 0 ? OPUS_BAD_ARG : opus_encode(st, pcm.data(), frame_size, packet.data(), static_cast<int>(packet.size()));
}

int opus_encode_float(OpusEncoder* st, const float* pcm, int analysis_frame_size, unsigned char* data, int out_data_bytes) noexcept {
  if (st == nullptr || !has_required_storage(pcm, analysis_frame_size) || !has_required_storage(data, out_data_bytes)) {
    return OPUS_BAD_ARG;
  }
  const int frame_size = frame_size_select(analysis_frame_size, st->Fs);
  if (frame_size <= 0) {
    return -1;
  }
  const int bytes = encode_native(st, pcm, frame_size, data, out_data_bytes, 24, true);
  return replace_sealed_silk_backup(st, data, bytes);
}

static void reset_ref_encoder_state(OpusEncoder* st, CeltEncoderInternal* celt_enc) {
  classical_leak_reset(&st->classical_leak);
  zero_object_tail(*st, offsetof(OpusEncoder, bitrate_bps), offsetof(OpusEncoder, voice_denoise));
  if (st->voice_denoise != nullptr) {
    reset_voice_denoise_state(*st->voice_denoise);
  }
  zero_n_items(encoder_delay_buffer(st), encoder_delay_buffer_count(st->channels, st->application));
  celt_encoder_reset_state(celt_enc);
  if (encoder_uses_silk(st->application)) {
    reset_encoder_silk_state(st);
  }
  st->silk_mode.LBRR_coded = 0;
  st->stream_channels = st->channels;
  set_ref_encoder_defaults(st);
}

namespace {
constexpr auto eMeans = numeric_blob_array<opus_val16>(
    R"blob(40CE000040C8000040B8000040AA000040A20000409A000040900000408C0000409C00004096000040920000408E0000409C000040940000408A000040900000408C00004094000040980000408E00004070000040700000407000004070000040700000)blob");
extern constinit const std::array<opus_val16, celt_default_nb_ebands> celt_noise_floor_base;
}

template <bool Encode>
static int process_coarse_energy(int start, int end, const celt_glog* eBands, celt_glog* oldEBands, opus_int32 budget, opus_int32 tell, celt_glog* error, ec_ctx* coder, int C, int LM, int intra, celt_glog max_decay, const bool* empty_channel, const int* fine_quant, bool full_budget);
template <bool Encode, bool Finalise>
static void process_fine_energy(int start, int end, celt_glog* oldEBands, celt_glog* error, const int* fine_quant, const int* fine_priority, int bits_left, ec_ctx* coder, int C);
struct celt_band_distortion {
  float weight, spike_square;
  int first_pulse_q3;
  float inverse_dimension_q3;
  float left_fraction;
};
template <bool Encode>
static int clt_compute_allocation(int start, int end, const int* offsets, const int* cap, int alloc_trim, int* intensity, int* dual_stereo, int bytes, int is_transient, int* anti_collapse_rsv, opus_int32* balance, int* pulses, int* ebits, int* fine_priority, int C, int LM, ec_ctx* ec, int prev, int signalBandwidth, const celt_band_distortion* distortion = nullptr, const celt_glog* coarse_error = nullptr);

struct celt_rotation_cache {
  std::uint64_t key{};
  opus_val16 c{}, s{};
  int stride2{};
};

static void renormalise_vector(celt_norm* X, int N, opus_val32 gain);
static opus_int32 stereo_itheta(const celt_norm* X, const celt_norm* Y, int stereo, int N);
static int hysteresis_decision(int val, std::span<const opus_uint8> thresholds, std::span<const opus_uint8> hysteresis, int prev) {
  int i = 0;
  while (i < static_cast<int>(thresholds.size()) && val >= thresholds[static_cast<std::size_t>(i)]) {
    ++i;
  }
  if (i > prev && val < thresholds[prev] + hysteresis[prev]) {
    i = prev;
  }
  if (i < prev && val > thresholds[prev - 1] - hysteresis[prev - 1]) {
    i = prev;
  }
  return i;
}

static opus_uint32 celt_lcg_rand(opus_uint32 seed) {
  return 1664525 * seed + 1013904223;
}

static void negate_n(celt_norm* data, int count) {
  for (int index = 0; index < count; ++index) {
    data[index] = -data[index];
  }
}

static opus_int16 bitexact_cos(opus_int16 x) {
  const auto x32 = static_cast<opus_int32>(x);
  auto x2 = static_cast<opus_int16>((4096 + x32 * x32) >> 13);
  const auto inner = static_cast<opus_int16>(8277 + ((16384 + static_cast<opus_int32>(static_cast<opus_int16>(-626)) * x2) >> 15));
  const auto outer = static_cast<opus_int16>(-7651 + ((16384 + static_cast<opus_int32>(x2) * inner) >> 15));
  x2 = static_cast<opus_int16>((32767 - x2) + ((16384 + static_cast<opus_int32>(x2) * outer) >> 15));
  return 1 + x2;
}

[[nodiscard]] constexpr auto bitexact_log2tan_poly(int value) noexcept -> int {
  const auto x = static_cast<opus_int16>(value);
  const auto inner = static_cast<opus_int16>(((16384 + static_cast<opus_int32>(x) * static_cast<opus_int16>(-2597)) >> 15) + 7932);
  return (16384 + static_cast<opus_int32>(x) * inner) >> 15;
}

static int bitexact_log2tan(int isin, int icos) {
  const int lc = std::bit_width(static_cast<opus_uint32>(icos));
  const int ls = std::bit_width(static_cast<opus_uint32>(isin));
  icos <<= 15 - lc;
  isin <<= 15 - ls;
  return (ls - lc) * (1 << 11) + bitexact_log2tan_poly(isin) - bitexact_log2tan_poly(icos);
}

struct celt_input_spreading_counts {
  int score{};
  int bands{};
  bool valid{};
};

template <class Sample> [[nodiscard]] static inline int celt_spreading_band_score(int size, Sample sample) noexcept {
  std::array<int, 3> below{};
  for (int j = 0; j < size; ++j) {
    const opus_val32 value = sample(j);
    const opus_val32 square = value * value;
    const opus_val32 power = square * size;
    below[0] += power < .25f;
    below[1] += power < .0625f;
    below[2] += power < .015625f;
  }
  return (2 * below[0] >= size) + (2 * below[1] >= size) + (2 * below[2] >= size);
}

static void compute_band_energies_and_normalise(celt_sig* X, celt_ener* bandE, celt_glog* bandLogE, int start, int end, int C, int LM, const float* energy_prefix, celt_input_spreading_counts* spreading_counts, bool Normalise, bool CommonSource) {
  if (spreading_counts != nullptr) {
    *spreading_counts = {0, 0, Normalise && std::numeric_limits<float>::is_iec559 && std::numeric_limits<float>::radix == 2 && std::numeric_limits<float>::digits == 24 && FLT_EVAL_METHOD == 0};
  }
  const int nbEBands = celt_default_nb_ebands;
  const int M = 1 << LM;
  const int N = M * celt_short_mdct_size;
  for (int c = 0; c < (Normalise && CommonSource ? 1 : C); ++c) {
    const int channel_offset = c * N;
    const int energy_offset = c * nbEBands;
    for (int i = 0; i < end; ++i) {
      const int band_begin = M * eband5ms[i];
      const int band_width = M * (eband5ms[i + 1] - eband5ms[i]);
      auto* band = X + channel_offset + band_begin;
      const auto prefix = energy_prefix != nullptr && band_begin + band_width <= N / 2 ? energy_prefix[i + energy_offset] : std::numeric_limits<float>::quiet_NaN();
      const opus_val32 sum = 1e-27f + (energy_prefix != nullptr && std::isfinite(prefix) ? prefix : celt_inner_prod_c(band, band, band_width));
      bandE[i + energy_offset] = std::sqrt(sum);
      bandLogE[i + energy_offset] = std::log2(bandE[i + energy_offset]) - eMeans[i];
      if (Normalise) {
        const int analysis_prefix = C == 2 ? celt_stereo_analysis_bands : 0;
        if (i < analysis_prefix || i >= start) {
          const opus_val16 gain = 1.f / (1e-27f + bandE[i + energy_offset]);
          if (spreading_counts != nullptr && spreading_counts->valid && i >= start && band_width > 8) {
            opus_uint32 unsafe = 0;
            const auto energy_bits = std::bit_cast<opus_uint32>(bandE[i + energy_offset]);
            const bool safe_energy = energy_bits >= 0x29000000U && energy_bits < 0x7f800000U;
            spreading_counts->score += celt_spreading_band_score(band_width, [&](int j) {
              band[j] *= gain;
              const auto bits = std::bit_cast<opus_uint32>(band[j]);
              const auto magnitude = bits & 0x7fffffffU;
              const bool safe = safe_energy && (magnitude == 0 || (magnitude >= 0x20000000U && magnitude <= 0x40000000U));
              unsafe |= static_cast<opus_uint32>(!safe);
              return std::bit_cast<float>(bits & (0U - static_cast<opus_uint32>(safe)));
            });
            ++spreading_counts->bands;
            spreading_counts->valid = unsafe == 0;
          } else {
            for (int j = 0; j < band_width; ++j) {
              band[j] *= gain;
            }
          }
        }
      }
    }
  }
}

template <std::size_t Channels>
static int denormalise_bands(std::array<celt_sig*, Channels> spectrum, std::array<const celt_glog*, Channels> band_log_energy, int start, int end, int M, int downsample, int silence) {
  const int N = M * celt_short_mdct_size;
  int bound = M * eband5ms[end];
  if (downsample != 1) {
    bound = std::min(bound, N / downsample);
  }
  if (silence) {
    for (auto* channel : spectrum) {
      zero_n_items(channel, static_cast<std::size_t>(N));
    }
    return 0;
  }
  const int prefix = M * eband5ms[start];
  for (auto* channel : spectrum) {
    zero_n_items(channel, static_cast<std::size_t>(prefix));
  }
  for (int i = start; i < end; ++i) {
    const int band_begin = M * eband5ms[i];
    const int band_end = M * eband5ms[i + 1];
    std::array<opus_val32, Channels> gain;
    for (std::size_t channel = 0; channel < Channels; ++channel) {
      gain[channel] = exp2f(std::min(32.f, band_log_energy[channel][i] + static_cast<opus_val32>(eMeans[i])));
    }
    for (std::size_t channel = 0; channel < Channels; ++channel) {
      for (int j = band_begin; j < band_end; ++j) {
        spectrum[channel][j] = spectrum[channel][j] * gain[channel];
      }
    }
  }
  for (auto* channel : spectrum) {
    zero_n_items(channel + bound, static_cast<std::size_t>(N - bound));
  }
  return bound;
}

static void anti_collapse(celt_norm* X_, unsigned char* collapse_masks, int LM, int C, int size, int start, int end, const celt_glog* logE, const celt_glog* prev1logE, const celt_glog* prev2logE, const int* pulses, opus_uint32 seed) {
  const int nbEBands = celt_default_nb_ebands;
  const auto block_mask = low_bits_mask(1u << LM);
  for (int i = start; i < end; i++) {
    const int band_start = eband5ms[i];
    const int N0 = eband5ms[i + 1] - band_start;
    const int depth = celt_udiv(1 + pulses[i], N0) >> LM;
    const opus_val16 thresh = depth < static_cast<int>(celt_anti_collapse_thresh_by_depth.size())
                                  ? celt_anti_collapse_thresh_by_depth[static_cast<std::size_t>(depth)]
                                  : .5f * static_cast<float>(std::exp(0.6931471805599453094 * (-.125f * depth)));
    const opus_val16 sqrt_1 = 1.f / static_cast<float>(std::sqrt(N0 << LM));
    for (int c = 0; c < C; ++c) {
      const int log_offset = c * nbEBands + i;
      celt_glog prev1 = prev1logE[log_offset], prev2 = prev2logE[log_offset];
      if (C == 1) {
        prev1 = std::max(prev1, prev1logE[nbEBands + i]);
        prev2 = std::max(prev2, prev2logE[nbEBands + i]);
      }
      opus_val32 Ediff = std::max(0.f, logE[log_offset] - std::min(prev1, prev2));
      celt_norm r = 2.f * static_cast<float>(std::exp(0.6931471805599453094 * (-Ediff)));
      if (LM == 3) {
        r *= 1.41421356f;
      }
      r = std::min(thresh, r) * sqrt_1;
      celt_norm* X = X_ + c * size + (band_start << LM);
      auto missing = block_mask & ~static_cast<opus_uint32>(collapse_masks[i * C + c]);
      if (missing != 0) {
        do {
          const int k = std::countr_zero(missing);
          for (int j = 0; j < N0; j++) {
            seed = celt_lcg_rand(seed);
            X[(j << LM) + k] = (seed & 0x8000 ? r : -r);
          }
          missing &= missing - 1;
        } while (missing != 0);
        renormalise_vector(X, N0 << LM, 1.0f);
      }
    }
  }
}

static void intensity_stereo(celt_norm* X, const celt_norm* Y, const celt_ener* bandE, int bandID, int N) {
  opus_val16 left = bandE[bandID], right = bandE[bandID + celt_default_nb_ebands];
  opus_val16 norm = 1e-15f + std::sqrt(1e-15f + static_cast<opus_val32>(left) * left + static_cast<opus_val32>(right) * right);
  opus_val16 a1 = static_cast<opus_val32>(left) / norm, a2 = static_cast<opus_val32>(right) / norm;
  for (int j = 0; j < N; j++) {
    X[j] = a1 * X[j] + a2 * Y[j];
  }
}

static inline void stereo_split(celt_norm* X, celt_norm* Y, int N) {
  for (int j = 0; j < N; j++) {
    opus_val32 l = .70710678f * X[j], r = .70710678f * Y[j];
    X[j] = l + r;
    Y[j] = r - l;
  }
}

static void stereo_merge(celt_norm* X, celt_norm* Y, opus_val32 mid, int N) {
  opus_val32 xp, side;
  dual_inner_prod_c(Y, X, Y, N, xp, side);
  xp = mid * xp;
  opus_val32 El = mid * mid + side - 2 * xp, Er = mid * mid + side + 2 * xp;
  if (Er < 6e-4f || El < 6e-4f) {
    copy_n_items(X, static_cast<std::size_t>(N), Y);
    return;
  }
  opus_val32 lgain = 1.f / std::sqrt(El), rgain = 1.f / std::sqrt(Er);
  for (int j = 0; j < N; j++) {
    celt_norm l = mid * X[j], r = Y[j];
    X[j] = lgain * (l - r);
    Y[j] = rgain * (l + r);
  }
}

static constexpr std::array<opus_uint8, 30> ordery_table{1, 0, 3, 0, 2, 1, 7, 0, 4, 3, 6, 1, 5, 2, 15,
                                                         0, 8, 7, 12, 3, 11, 4, 14, 1, 9, 6, 13, 2, 10, 5};
static void remap_hadamard(celt_norm* X, int N0, int stride, int hadamard, const bool interleave) {
  if (stride <= 1 || N0 <= 0) {
    return;
  }
  std::array<celt_norm, celt_max_band_samples> tmp;
  const opus_uint8* ordery = ordery_table.data() + stride - 2;
  for (int i = 0; i < stride; ++i) {
    const int reordered_i = hadamard ? ordery[i] : i;
    for (int j = 0; j < N0; ++j) {
      if (interleave) {
        tmp[j * stride + i] = X[reordered_i * N0 + j];
      } else {
        tmp[reordered_i * N0 + j] = X[j * stride + i];
      }
    }
  }
  copy_n_items(tmp.data(), static_cast<std::size_t>(N0 * stride), X);
}

#if defined(OPUSCPP_SIMD_NEON)
template <int Stride>
static inline void haar_band_pairs(celt_norm* X, int pairs, int runtime_stride = Stride) {
  const int stride = Stride != 0 ? Stride : runtime_stride;
  for (int pair = 0; pair < pairs; ++pair) {
    auto* low = X + 2 * pair * stride;
    auto* high = low + stride;
    for (int lane = 0; lane < stride; ++lane) {
      const opus_val32 left = .70710678f * low[lane], right = .70710678f * high[lane];
      low[lane] = left + right;
      high[lane] = left - right;
    }
  }
}

static inline void haar_stride4_pairs(celt_norm* X, int pairs) {
#if defined(__clang__)
#pragma clang loop vectorize(disable)
#endif
  for (int pair = 0; pair < pairs; ++pair) {
    auto* low = X + 8 * pair;
    auto* high = low + 4;
    for (int lane = 0; lane < 4; ++lane) {
      const opus_val32 left = .70710678f * low[lane], right = .70710678f * high[lane];
      low[lane] = left + right;
      high[lane] = left - right;
    }
  }
}

static void haar1(celt_norm* X, int N0, int stride) {
  const auto pairs = N0 >> 1;
  switch (stride) {
  case 1:
    haar_band_pairs<1>(X, pairs);
    break;
  case 2:
    haar_band_pairs<2>(X, pairs);
    break;
  case 4:
    haar_stride4_pairs(X, pairs);
    break;
  case 8:
    haar_band_pairs<8>(X, pairs);
    break;
  default:
    haar_band_pairs<0>(X, pairs, stride);
    break;
  }
}
#else
static void haar1(celt_norm* X, int N0, int stride) {
  for (int i = 0; i < stride; i++) {
    for (int j = 0; j < N0 >> 1; j++) {
      celt_norm* p = X + stride * 2 * j + i;
      const opus_val32 a = .70710678f * p[0], b = .70710678f * p[stride];
      p[0] = a + b;
      p[stride] = a - b;
    }
  }
}
#endif

static constexpr auto celt_qn_table = numeric_blob_array<opus_uint8>(
    R"blob(01010101020202020202020202040404040404060606060808080A0A0C0C0E0E1012141416181A1E2022262A2E32363A40464C525A626C76808C98A6B6C6D8EA00)blob");
[[nodiscard]] static inline auto celt_quantized_theta_runtime(const int theta, const int qn) noexcept -> int {
  return celt_udiv(static_cast<opus_uint32>(theta) * 16384U, static_cast<opus_uint32>(qn));
}

constexpr int celt_max_theta_intervals = 256;

static int compute_qn(int N, int b, int offset, int pulse_cap, int stereo) {
  int N2 = 2 * N - 1;
  if (stereo && N == 2) {
    N2--;
  }
  auto qb = (b + N2 * offset) / N2;
  qb = std::min(qb, b - pulse_cap - (4 << 3));
  qb = std::min(8 << 3, qb);
  const auto encoded_qn = celt_qn_table[static_cast<std::size_t>(std::max(0, qb))];
  return encoded_qn == 0 ? celt_max_theta_intervals : encoded_qn;
}

[[nodiscard]] static auto celt_isqrt32_runtime(opus_uint32 value) noexcept -> unsigned {
  unsigned root = 0;
  int shift = (std::bit_width(value) - 1) >> 1;
  for (auto bit = 1U << shift; shift >= 0; --shift, bit >>= 1) {
    const auto trial = ((static_cast<opus_uint32>(root) << 1) + bit) << shift;
    if (trial <= value) {
      root += bit;
      value -= trial;
    }
  }
  return root;
}

struct mono_fold_plan {
  unsigned protect_mask = 0;
  unsigned changed_mask = 0;
  unsigned needed_mask = 0;
  unsigned fold_mask = 0;
};

struct band_ctx {
  int encode, resynth, i, intensity, spread, tf_change, disable_inv, avoid_split_noise;
  bool avoid_pre_echo_split;
  bool rdo;
  opus_val32 rdo_angle, rdo_left, rdo_right;
  ec_ctx* ec;
  opus_int32 remaining_bits;
  const celt_ener* bandE;
  opus_uint32 seed;
  opus_int16* decode_pulse_scratch;
  bool refine_mono;
  mono_fold_plan* mono_plan;
  celt_rotation_cache* rotation_cache;
};

struct split_ctx {
  int inv, delta, itheta;
  opus_val32 mid, side;
};

static opus_val32 celt_gram_angle(opus_val32 left, opus_val32 right, opus_val32 cross) {
  const auto total = left + right;
  if (total == 0.f)
    return 0.f;
  return std::atan2(std::sqrt(std::max(0.f, total - 2.f * cross)), std::sqrt(std::max(0.f, total + 2.f * cross)));
}

[[nodiscard]] static auto celt_theta_gains(int angle) -> std::array<int, 2> {
  if (angle == 0)
    return {32767, 0};
  if (angle == 16384)
    return {0, 32767};
  return {bitexact_cos(static_cast<opus_int16>(angle)), bitexact_cos(static_cast<opus_int16>(16384 - angle))};
}

[[nodiscard]] static int celt_theta_delta(int N, const std::array<int, 2>& gains) {
  return (16384 + static_cast<opus_int32>(static_cast<opus_int16>((N - 1) << 7)) * static_cast<opus_int16>(bitexact_log2tan(gains[1], gains[0]))) >> 15;
}

static split_ctx compute_theta(band_ctx* ctx, celt_norm* X, celt_norm* Y, int N, int* b, int B, int B0, int LM, int stereo, int* fill) {
  const int encode = ctx->encode, i = ctx->i;
  auto* ec = ctx->ec;
  const auto code_range = [&](int fl, int fh, int ft) {
    if (encode) {
      ec_encode(ec, fl, fh, ft);
    } else {
      ec_dec_update(ec, fl, fh, ft);
    }
  };
  const int pulse_cap = logN400[i] + LM * (1 << 3);
  const int offset = (pulse_cap >> 1) - (stereo && N == 2 ? 16 : 4);
  const int qn = stereo && i >= ctx->intensity ? 1 : compute_qn(N, *b, offset, pulse_cap, stereo);
  int itheta = encode ? stereo_itheta(X, Y, stereo, N) >> 16 : 0;
  int inv = 0;
  const opus_int32 tell = ec_tell_frac(ec);
  if (qn != 1) {
    if (encode) {
      if (!stereo || !ctx->rdo) {
        itheta = (itheta * static_cast<opus_int32>(qn) + 8192) >> 14;
        if (!stereo && (ctx->avoid_split_noise || (ctx->avoid_pre_echo_split && B0 == 2)) && itheta > 0 && itheta < qn) {
          const int delta = celt_theta_delta(N, celt_theta_gains(celt_quantized_theta_runtime(itheta, qn)));
          if (delta > *b) {
            itheta = qn;
          } else if (delta < -*b && ctx->avoid_split_noise) {
            itheta = 0;
          }
        }
      } else {
        const int bias = itheta > 8192 ? 32767 / qn : -32767 / qn;
        const int down = std::min(qn - 1, std::max(0, static_cast<int>((itheta * static_cast<opus_int32>(qn) + bias) >> 14)));
        opus_val32 best_error = std::numeric_limits<opus_val32>::infinity();
        itheta = down;
        for (int up = 0; up < 2; ++up) {
          const auto gains = celt_theta_gains(celt_quantized_theta_runtime(down + up, qn));
          const opus_val32 sum = static_cast<opus_val32>(gains[0]) * gains[0] + static_cast<opus_val32>(gains[1]) * gains[1];
          const opus_val32 difference = static_cast<opus_val32>(gains[0]) * gains[0] - static_cast<opus_val32>(gains[1]) * gains[1];
          const opus_val32 error = celt_gram_angle(ctx->rdo_left * ctx->rdo_left * sum, ctx->rdo_right * ctx->rdo_right * sum, ctx->rdo_left * ctx->rdo_right * difference) - ctx->rdo_angle;
          if (error * error < best_error) {
            best_error = error * error;
            itheta = down + up;
          }
        }
      }
    }
    if (stereo && N > 2) {
      const int p0 = 3, x0 = qn / 2, base = p0 * (x0 + 1), ft = base + x0;
      if (!encode) {
        const int fs = ec_decode(ec, ft);
        itheta = fs < base ? fs / p0 : x0 + 1 + (fs - base);
      }
      const int fl = itheta <= x0 ? p0 * itheta : (itheta - 1 - x0) + base;
      code_range(fl, fl + (itheta <= x0 ? p0 : 1), ft);
    } else if (B0 > 1 || stereo) {
      itheta = ec_code<ec_enc_uint, ec_dec_uint>(ec, encode, itheta, qn + 1);
    } else {
      const int half = qn >> 1, ft = (half + 1) * (half + 1);
      if (!encode) {
        const int fm = ec_decode(ec, ft);
        itheta = fm < (half * (half + 1) >> 1) ? static_cast<int>((celt_isqrt32_runtime(8 * static_cast<opus_uint32>(fm) + 1) - 1) >> 1)
                                               : qn + 1 - static_cast<int>((celt_isqrt32_runtime(8 * static_cast<opus_uint32>(ft - fm - 1) + 1) + 1) >> 1);
      }
      const int fs = itheta <= half ? itheta + 1 : qn + 1 - itheta;
      const int fl = itheta <= half ? itheta * fs >> 1 : ft - (fs * (fs + 1) >> 1);
      code_range(fl, fl + fs, ft);
    }
    itheta = celt_quantized_theta_runtime(itheta, qn);
    if (encode && stereo) {
      if (itheta == 0) {
        intensity_stereo(X, Y, ctx->bandE, i, N);
      } else
        stereo_split(X, Y, N);
    }
  } else if (stereo) {
    if (encode) {
      inv = itheta > 8192 && !ctx->disable_inv;
      if (inv) {
        negate_n(Y, N);
      }
      intensity_stereo(X, Y, ctx->bandE, i, N);
    }
    if (*b > 2 << 3 && ctx->remaining_bits > 2 << 3) {
      inv = ec_code<ec_enc_bit_logp, ec_dec_bit_logp>(ec, encode, inv, 2U) && !ctx->disable_inv;
    } else
      inv = 0;
    itheta = 0;
  }
  const int qalloc = ec_tell_frac(ec) - tell;
  *b -= qalloc;
  ctx->remaining_bits -= qalloc;
  const auto gains = celt_theta_gains(itheta);
  int delta = itheta == 0 ? -16384 : 16384;
  if (itheta == 0) {
    *fill &= (1 << B) - 1;
  } else if (itheta == 16384) {
    *fill &= ((1 << B) - 1) << B;
  } else {
    delta = celt_theta_delta(N, gains);
    if (!stereo && B0 > 1) {
      delta = itheta > 8192 ? delta - (delta >> (4 - LM)) : std::min(0, delta + ((N << 3) >> (5 - LM)));
    }
  }
  return {inv, delta, itheta, (1.f / 32768) * gains[0], (1.f / 32768) * gains[1]};
}

struct quant_split_budget {
  int mid, side;
};

static auto quant_partition_budget(const split_ctx& split, int b) noexcept -> quant_split_budget {
  const int mid = std::max(0, std::min(b, (b - split.delta) / 2));
  return {mid, b - mid};
}

static int quant_rebalance_budget(int second, int first, int used, bool useful) noexcept {
  constexpr int reserve = 3 << 3;
  return second + (useful ? std::max(0, first - used - reserve) : 0);
}

static constexpr auto celt_pvq_table_row_count = 15U;
static constexpr std::array<opus_uint8, celt_pvq_table_row_count> celt_pvq_fast_row_max_columns{176, 176, 176, 176, 176, 176, 96, 54,
                                                                                                37, 28, 24, 19, 18, 16, 14};

[[nodiscard]] consteval auto make_celt_pvq_fast_row_offsets() noexcept {
  std::array<opus_uint16, celt_pvq_table_row_count + 1> offsets{};
  for (std::size_t row = 0; row < celt_pvq_table_row_count; ++row) {
    offsets[row + 1] = offsets[row] + celt_pvq_fast_row_max_columns[row] + 1U;
  }
  return offsets;
}

static constexpr auto celt_pvq_fast_row_offsets_storage = make_celt_pvq_fast_row_offsets();
static constexpr auto celt_pvq_u_fast_rows_storage = [] {
  std::array<opus_uint32, celt_pvq_fast_row_offsets_storage.back()> rows{};
  const auto get = [&](std::size_t row, std::size_t column) {
    if (row > column) {
      std::swap(row, column);
    }
    return rows[celt_pvq_fast_row_offsets_storage[row] + column];
  };
  for (std::size_t row_index = 0; row_index < celt_pvq_table_row_count; ++row_index) {
    const auto offset = celt_pvq_fast_row_offsets_storage[row_index];
    for (unsigned column = 0; column <= celt_pvq_fast_row_max_columns[row_index]; ++column) {
      rows[offset + column] = row_index == 0       ? static_cast<opus_uint32>(column == 0)
                              : column < row_index ? get(column, row_index)
                                                   : get(row_index - 1, column) + rows[offset + column - 1] + get(row_index - 1, column - 1);
    }
  }
  return rows;
}();

[[nodiscard]] static auto celt_pvq_row(unsigned row) noexcept -> const opus_uint32* {
  return celt_pvq_u_fast_rows_storage.data() + celt_pvq_fast_row_offsets_storage[row];
}

[[nodiscard]] static auto celt_pvq_u_entry(int row, int column) noexcept -> opus_uint32 {
  if (row > column) {
    std::swap(row, column);
  }
  return celt_pvq_row(static_cast<unsigned>(row))[column];
}

[[nodiscard]] static inline auto celt_pvq_v_entry(int dimensions, int pulses) noexcept -> opus_uint32 {
  return celt_pvq_u_entry(dimensions, pulses) + celt_pvq_u_entry(dimensions, pulses + 1);
}

static auto celt_pvq_unrank(int n, int k, opus_uint32 index, opus_int16* out) noexcept -> opus_val32 {
  opus_uint32 yy = 0;
  int position = 0;
  while (n > 2) {
    opus_uint32 p, q;
    const int k0 = k;
    int sign;
    if (k >= n) {
      const auto* row = celt_pvq_row(static_cast<unsigned>(n));
      p = row[k + 1];
      sign = -(index >= p);
      index -= p & sign;
#if defined(OPUSCPP_HAS_SIMD)
      // Row n stores U(n, j) for every j up to its limit (j < n mirrors U(j, n)), strictly increasing in j,
      // with row[0] = 0 <= index < row[k + 1]; its floor entry is exactly where both scalar walks stop.
      k = opuscpp_simd::monotone_floor8(row, k, index);
      p = row[k];
#else
      if (row[n] > index) {
        for (k = n; (p = celt_pvq_row(static_cast<unsigned>(--k))[n]) > index;) {}
      } else {
        for (p = row[k]; p > index; p = row[--k]) {}
      }
#endif
    } else {
      const int limit = std::max(2, k);
      const auto* lower = celt_pvq_row(static_cast<unsigned>(k)) + n;
      const auto* upper = celt_pvq_row(static_cast<unsigned>(k + 1)) + n;
      p = *lower;
      q = *upper;
      while (p <= index && index < q) {
        index -= p;
        out[position++] = 0;
        --n;
        if (n <= limit)
          break;
        p = *--lower;
        q = *--upper;
      }
      if (n <= limit)
        continue;
      sign = -(index >= q);
      index -= q & sign;
      while ((p = celt_pvq_row(static_cast<unsigned>(--k))[n]) > index) {}
    }
    index -= p;
    const auto value = static_cast<opus_int16>((k0 - k + sign) ^ sign);
    out[position++] = value;
    yy += static_cast<opus_uint32>(value * value);
    --n;
  }
  auto p = static_cast<opus_uint32>(2 * k + 1);
  const int sign0 = -(index >= p);
  index -= p & sign0;
  const int k0 = k;
  k = (index + 1) >> 1;
  if (k != 0) {
    index -= 2 * k - 1;
  }
  auto value = static_cast<opus_int16>((k0 - k + sign0) ^ sign0);
  out[position] = value;
  yy += static_cast<opus_uint32>(value * value);
  const int sign1 = -static_cast<int>(index);
  value = static_cast<opus_int16>((k + sign1) ^ sign1);
  out[position + 1] = value;
  return static_cast<opus_val32>(yy + static_cast<opus_uint32>(value * value));
}

static void exp_rotation1(celt_norm* X, int len, int stride, opus_val16 c, opus_val16 s) {
  const opus_val16 ms = -s;
  if (stride == 1) {
    if (len <= 1)
      return;
    celt_norm carry = X[0];
    for (int i = 0; i < len - 1; ++i) {
      const celt_norm x2 = X[i + 1];
      const celt_norm next = c * x2 + s * carry;
      X[i] = c * carry + ms * x2;
      carry = next;
    }
    X[len - 1] = carry;
    if (len > 2) {
      carry = X[len - 2];
      for (int i = len - 3; i >= 0; --i) {
        const celt_norm x1 = X[i];
        const celt_norm upper = c * carry + s * x1;
        const celt_norm next = c * x1 + ms * carry;
        X[i + 1] = upper;
        carry = next;
      }
      X[0] = carry;
    }
    return;
  }
  const auto rotate = [&](int i) {
    const celt_norm x1 = X[i];
    const celt_norm x2 = X[i + stride];
    X[i + stride] = c * x2 + s * x1;
    X[i] = c * x1 + ms * x2;
  };
  for (int i = 0; i < len - stride; ++i) {
    rotate(i);
  }
  for (int i = len - 2 * stride - 1; i >= 0; --i) {
    rotate(i);
  }
}

static void exp_rotation(celt_norm* X, int len, int dir, int stride, int K, int spread, celt_rotation_cache* cache = nullptr) {
  constexpr std::array<opus_uint8, 3> SPREAD_FACTOR{15, 10, 5};
  if (2 * K >= len || spread == 0) {
    return;
  }
  const std::uint64_t key = (static_cast<std::uint64_t>(len) << 32) | (static_cast<std::uint64_t>(K) << 8) |
                            (static_cast<std::uint64_t>(stride) << 2) | static_cast<std::uint64_t>(spread);
  celt_rotation_cache entry;
  if (cache != nullptr && cache->key == key) {
    entry = *cache;
  } else {
    const auto gain = static_cast<opus_val16>(static_cast<opus_val32>(len) / static_cast<opus_val32>(len + SPREAD_FACTOR[spread - 1] * K));
    const auto angle = (.5f * 3.1415926535897931) * static_cast<opus_val16>(.5f * gain * gain);
    entry = {key, static_cast<opus_val16>(std::cos(angle)), static_cast<opus_val16>(std::sin(angle)), 0};
    if (len >= 8 * stride) {
      entry.stride2 = 1;
      for (; (entry.stride2 * entry.stride2 + entry.stride2) * stride + (stride >> 2) < len; ++entry.stride2) {}
    }
    if (cache != nullptr)
      *cache = entry;
  }
  const opus_val16 c = entry.c, s = entry.s;
  len = celt_udiv(len, stride);
  for (int i = 0; i < stride; ++i) {
    auto* x = X + i * len;
    if (dir < 0) {
      if (entry.stride2) {
        exp_rotation1(x, len, entry.stride2, s, c);
      }
      exp_rotation1(x, len, 1, c, s);
    } else {
      exp_rotation1(x, len, 1, c, -s);
      if (entry.stride2) {
        exp_rotation1(x, len, entry.stride2, s, -c);
      }
    }
  }
}

static auto op_pvq_search_c(celt_norm* X, int K, int N, int B, int* iy, bool refine_mono, mono_fold_plan* plan, int band) -> opus_uint32 {
  std::array<celt_norm, celt_max_band_samples> y;
  for (int j = 0; j < N; ++j) {
    iy[j] = X[j] < 0;
    X[j] = std::abs(X[j]);
  }
  opus_val32 xy = 0;
  opus_val16 yy = 0;
  int pulsesLeft = K;
  if (K > (N >> 1)) {
    opus_val32 sum = 0;
    for (int idx = 0; idx < N; ++idx) {
      sum += X[idx];
    }
    if (!(sum > 1e-15f && sum < 64)) {
      X[0] = (1.f);
      zero_n_items(X + 1, static_cast<std::size_t>(N - 1));
      sum = (1.f);
    }
    const opus_val16 rcp = (K + 0.8f) * (1.f / sum);
    for (int j = 0; j < N; ++j) {
      const int pulse_int = static_cast<int>(rcp * X[j]);
      const auto pulse = static_cast<celt_norm>(pulse_int);
      iy[j] = (pulse_int << 1) | (iy[j] & 1);
      yy += static_cast<opus_val32>(pulse) * static_cast<opus_val32>(pulse);
      xy += static_cast<opus_val32>(X[j]) * static_cast<opus_val32>(pulse);
      y[j] = 2 * pulse;
      pulsesLeft -= pulse_int;
    }
  } else {
    zero_n_items(y.data(), static_cast<std::size_t>(N));
  }
  if (pulsesLeft > N + 3) {
    const auto tmp = static_cast<opus_val16>(pulsesLeft);
    yy += static_cast<opus_val32>(tmp) * static_cast<opus_val32>(tmp);
    yy += static_cast<opus_val32>(tmp) * static_cast<opus_val32>(y[0]);
    y[0] += 2 * pulsesLeft;
    iy[0] += 2 * pulsesLeft;
    pulsesLeft = 0;
  }
  for (int i = 0; i < pulsesLeft; ++i) {
    int best_id = 0;
    yy += 1;
#if defined(OPUSCPP_SIMD_AVX2) && defined(__GNUC__) && !defined(__FMA__) && !defined(__FAST_MATH__) && FLT_EVAL_METHOD == 0
    const auto numerator = [&](int j) {
      const auto score = xy + X[j];
      return score * score;
    };
#else
    std::array<opus_val32, celt_max_band_samples> candidate_num;
    for (int candidate = 0; candidate < N; ++candidate) {
      const opus_val32 rxy = xy + X[candidate];
      candidate_num[candidate] = rxy * rxy;
    }
    const auto numerator = [&](int j) {
      return candidate_num[j];
    };
#endif
    opus_val32 best_num = numerator(0), best_den = yy + y[0];
    const auto consider = [&](int index, float num, float den) {
      if (best_den * num > den * best_num) {
        best_num = num;
        best_den = den;
        best_id = index;
      }
    };
    int candidate = 1;
#if defined(OPUSCPP_SIMD_AVX2) && defined(__GNUC__) && !defined(__FMA__) && !defined(__FAST_MATH__) && FLT_EVAL_METHOD == 0
    const auto xy4 = _mm_set1_ps(xy);
    const auto yy4 = _mm_set1_ps(yy);
    for (; candidate + 4 <= N; candidate += 4) {
      const auto scores = _mm_add_ps(xy4, _mm_loadu_ps(X + candidate));
      const auto nums = _mm_mul_ps(scores, scores);
      const auto dens = _mm_add_ps(yy4, _mm_loadu_ps(y.data() + candidate));
      const auto lane = []<int I>(__m128 v) {
        return _mm_cvtss_f32(_mm_shuffle_ps(v, v, _MM_SHUFFLE(I, I, I, I)));
      };
      consider(candidate, lane.template operator()<0>(nums), lane.template operator()<0>(dens));
      consider(candidate + 1, lane.template operator()<1>(nums), lane.template operator()<1>(dens));
      consider(candidate + 2, lane.template operator()<2>(nums), lane.template operator()<2>(dens));
      consider(candidate + 3, lane.template operator()<3>(nums), lane.template operator()<3>(dens));
    }
#endif
    for (; candidate < N; ++candidate)
      consider(candidate, numerator(candidate), yy + y[candidate]);
    xy += X[best_id];
    yy = best_den;
    y[best_id] += 2;
    iy[best_id] += 2;
  }
  if (refine_mono) {
    const bool protect_blocks = plan == nullptr || (plan->protect_mask & (1U << band)) != 0;
    const int block_size = B <= 1 ? N : celt_udiv(N, B);
    const int blocks = B <= 1 ? 1 : B;
    std::array<int, 1 << (celt_max_lm + 1)> block_pulses;
    for (int block = 0; block < blocks && B > 1; ++block) {
      int count = 0;
      for (int index = block * block_size; index < std::min(N, (block + 1) * block_size); ++index)
        count += iy[index] >> 1;
      block_pulses[block] = count;
    }
    double dot = 0, norm = static_cast<double>(yy);
    for (int index = 0; index < N; ++index) {
      dot += static_cast<double>(X[index]) * (iy[index] >> 1);
    }
    double best_dot = dot, best_norm = norm;
    const auto improves = [&](double next_dot, double next_norm) {
      if (!(next_dot * next_dot * best_norm > best_dot * best_dot * next_norm))
        return false;
      best_dot = next_dot;
      best_norm = next_norm;
      return true;
    };
    const int groups = protect_blocks ? blocks : 1;
    std::array<int, 1 << (celt_max_lm + 1)> maximum, minimum;
    const bool projected_gradient = block_size > 0 && std::isfinite(dot) && std::isfinite(norm) && norm > 0;
    const auto group_begin = [&](int group) {
      return protect_blocks ? group * block_size : 0;
    };
    const auto group_end = [&](int group) {
      return protect_blocks ? std::min(N, group * block_size + block_size) : N;
    };
    for (int group = 0; group < groups; ++group) {
      const int begin = group_begin(group), end = group_end(group);
      int best = begin, least = -1;
      double best_gradient = norm * X[begin] - dot * (iy[begin] >> 1), least_gradient = best_gradient;
      for (int index = begin; index < end; ++index) {
        const double gradient = norm * X[index] - dot * (iy[index] >> 1);
        if (gradient > best_gradient) {
          best_gradient = gradient;
          best = index;
        }
        if ((iy[index] >> 1) > 0 && (least < 0 || gradient < least_gradient)) {
          least = index;
          least_gradient = gradient;
        }
      }
      maximum[group] = best;
      minimum[group] = least;
    }
    int donor = -1, receiver = -1;
    for (int from_group = 0; from_group < groups; ++from_group) {
      const int first = projected_gradient ? minimum[from_group] : group_begin(from_group);
      const int last = projected_gradient ? (first < 0 ? first : first + 1) : group_end(from_group);
      for (int from = first; from < last; ++from) {
        const int count = iy[from] >> 1;
        if (count == 0)
          continue;
        const double reduced_dot = dot - X[from];
        const double reduced_norm = norm - 2 * count + 1;
        for (int to_group = 0; to_group < groups; ++to_group) {
          const int to = maximum[to_group];
          if (from == to || (protect_blocks && B > 1 && from_group != to_group && (block_pulses[from_group] == 1 || block_pulses[to_group] == 0)))
            continue;
          if (improves(reduced_dot + X[to], reduced_norm + 2 * (iy[to] >> 1) + 1)) {
            donor = from;
            receiver = to;
          }
        }
      }
    }
    if (donor >= 0) {
      const int from = B > 1 ? celt_udiv(donor, block_size) : 0, to = B > 1 ? celt_udiv(receiver, block_size) : 0;
      int limit = iy[donor] >> 1, moved = 1;
      if (protect_blocks && from != to)
        limit = std::min(limit, block_pulses[from] - 1);
      const double delta = static_cast<double>(X[receiver]) - X[donor];
      const int count_delta = (iy[receiver] >> 1) - (iy[donor] >> 1);
      const double denominator = 2 * dot - delta * count_delta;
      const double stationary = denominator > 0 ? std::clamp((delta * norm - dot * count_delta) / denominator, 0., static_cast<double>(limit)) : static_cast<double>(limit);
      const int left = static_cast<int>(stationary);
      for (const int count : {left, std::min(limit, left + 1), limit}) {
        if (count != 0 && improves(dot + count * delta, norm + 2 * count * count_delta + 2 * count * count))
          moved = count;
      }
      if (plan != nullptr && B > 1)
        plan->changed_mask |= static_cast<unsigned>(from != to && (block_pulses[from] == moved || block_pulses[to] == 0)) << band;
      iy[donor] -= 2 * moved;
      iy[receiver] += 2 * moved;
    }
  }
  opus_uint32 index = 0;
  int k = 0;
  for (int j = N - 1; j >= 0; --j) {
    const int packed_pulse = iy[j];
    const int pulse = packed_pulse >> 1;
    if (j < N - 1) {
      index += celt_pvq_u_entry(N - j, k);
    }
    k += pulse;
    if (pulse != 0 && (packed_pulse & 1) != 0) {
      index += celt_pvq_u_entry(N - j, k + (j < N - 1));
    }
  }
  return index;
}

static void alg_quant(band_ctx* ctx, celt_norm* X, int N, int K, int B) {
  const bool rotate = 2 * K < N && ctx->spread != 0;
  if (rotate)
    exp_rotation(X, N, 1, B, K, ctx->spread, ctx->rotation_cache);
  std::array<int, celt_max_band_samples> iy;
  const auto index = op_pvq_search_c(X, K, N, B, iy.data(), ctx->refine_mono, ctx->mono_plan, ctx->i);
  ec_enc_uint(ctx->ec, index, celt_pvq_v_entry(N, K));
}

static unsigned alg_unquant(band_ctx* ctx, celt_norm* X, int N, int K, int B, opus_val32 gain) {
  auto* iy = ctx->decode_pulse_scratch;
  const opus_val32 g = (1.f / std::sqrt(celt_pvq_unrank(N, K, ec_dec_uint(ctx->ec, celt_pvq_v_entry(N, K)), iy))) * gain;
  for (int j = 0; j < N; ++j) {
    X[j] = static_cast<opus_val32>(iy[j]) * g;
  }
  const int N0 = celt_udiv(N, B);
  unsigned collapse_mask = B <= 1;
  for (int block = 0; block < B && B > 1; ++block) {
    unsigned any = 0;
    for (int j = block * N0; j < (block + 1) * N0; ++j) {
      any |= static_cast<unsigned>(iy[j]);
    }
    collapse_mask |= (any != 0) << block;
  }
  exp_rotation(X, N, -1, B, K, ctx->spread);
  return collapse_mask;
}

static void renormalise_vector(celt_norm* X, int N, opus_val32 gain) {
  const opus_val32 E = 1e-15f + celt_inner_prod_c(X, X, N);
  const opus_val16 g = (1.f / std::sqrt(E)) * gain;
  for (int i = 0; i < N; ++i) {
    X[i] = g * X[i];
  }
}

static unsigned quant_band_n1(band_ctx* ctx, celt_norm* X, celt_norm* Y, celt_norm* lowband_out) {
  celt_norm* x = X;
  for (int c = 0; c < 1 + (Y != nullptr); ++c) {
    int sign = 0;
    if (ctx->remaining_bits >= 1 << 3) {
      sign = ec_code<ec_enc_bits, ec_dec_bits>(ctx->ec, ctx->encode, int{ctx->encode && x[0] < 0}, 1U);
      ctx->remaining_bits -= 1 << 3;
    }
    if (ctx->resynth) {
      x[0] = sign ? -1.f : 1.f;
    }
    x = Y;
  }
  if (ctx->resynth && lowband_out) {
    lowband_out[0] = X[0];
  }
  return 1;
}

[[nodiscard]] static constexpr auto celt_pulse_index_for_bits(const unsigned char* cache, int bits) noexcept -> int {
  int lo = 0, hi = cache[0];
  for (int step = 0; step < 6; ++step) {
    const int mid = (lo + hi + 1) >> 1;
    (static_cast<int>(cache[mid]) >= bits ? hi : lo) = mid;
  }
  return bits - (lo == 0 ? -1 : static_cast<int>(cache[lo])) <= static_cast<int>(cache[hi]) - bits ? lo : hi;
}

[[nodiscard]] static inline auto celt_decode_pulse_index(const unsigned char* cache, int b) noexcept -> int;

static unsigned quant_partition(band_ctx* ctx, celt_norm* X, int N, int b, int B, celt_norm* lowband, int LM, opus_val32 gain, int fill, const unsigned char* cache) {
  const int B0 = B;
  unsigned cm = 0;
  if (LM != -1 && b > cache[cache[0]] + 12 && N > 2) {
    N >>= 1;
    celt_norm* Y = X + N;
    LM -= 1;
    const auto* child_cache = cache_bits50.data() + cache_index50[(LM + 1) * celt_default_nb_ebands + ctx->i];
    if (B == 1) {
      fill = (fill & 1) | (fill << 1);
    }
    B = (B + 1) >> 1;
    const auto split = compute_theta(ctx, X, Y, N, &b, B, B0, LM, 0, &fill);
    celt_norm* next_lowband2 = lowband != nullptr ? lowband + N : nullptr;
    const auto [mbits, sbits] = quant_partition_budget(split, b);
    const auto start_bits = ctx->remaining_bits;
    if (mbits >= sbits) {
      cm = quant_partition(ctx, X, N, mbits, B, lowband, LM, gain * split.mid, fill, child_cache);
      const int extra = quant_rebalance_budget(sbits, mbits, start_bits - ctx->remaining_bits, split.itheta != 0);
      return cm | (quant_partition(ctx, Y, N, extra, B, next_lowband2, LM, gain * split.side, fill >> B, child_cache) << (B0 >> 1));
    }
    cm = quant_partition(ctx, Y, N, sbits, B, next_lowband2, LM, gain * split.side, fill >> B, child_cache) << (B0 >> 1);
    const int extra = quant_rebalance_budget(mbits, sbits, start_bits - ctx->remaining_bits, split.itheta != 16384);
    return cm | quant_partition(ctx, X, N, extra, B, lowband, LM, gain * split.mid, fill, child_cache);
  }
  int q = ctx->encode ? celt_pulse_index_for_bits(cache, b - 1) : celt_decode_pulse_index(cache, b);
  while (q > 0 && cache[q] >= ctx->remaining_bits)
    --q;
  ctx->remaining_bits -= q == 0 ? 0 : cache[q] + 1;
  if (ctx->mono_plan != nullptr && q == 0 && gain != 0)
    ctx->mono_plan->needed_mask |= ctx->mono_plan->fold_mask;
  if (q != 0) {
    const int K = q < 8 ? q : (8 + (q & 7)) << ((q >> 3) - 1);
    if (ctx->encode) {
      alg_quant(ctx, X, N, K, B);
      return 0;
    }
    return alg_unquant(ctx, X, N, K, B, gain);
  }
  if (ctx->resynth) {
    const auto cm_mask = static_cast<unsigned>(1UL << B) - 1;
    fill &= cm_mask;
    if (!fill) {
      zero_n_items(X, static_cast<std::size_t>(N));
    } else {
      for (int j = 0; j < N; j++) {
        ctx->seed = celt_lcg_rand(ctx->seed);
        if (lowband == nullptr) {
          X[j] = static_cast<celt_norm>(static_cast<opus_int32>(ctx->seed) >> 20);
        } else {
          const opus_val16 tmp = 1.0f / 256;
          X[j] = lowband[j] + (ctx->seed & 0x8000 ? tmp : -tmp);
        }
      }
      cm = lowband == nullptr ? cm_mask : fill;
      renormalise_vector(X, N, gain);
    }
  }
  return cm;
}

static unsigned quant_band(band_ctx* ctx, celt_norm* X, int N, int b, int B, celt_norm* lowband, int LM, celt_norm* lowband_out, opus_val32 gain, celt_norm* lowband_scratch, int fill) {
  const int N0 = N, B0 = B, encode = ctx->encode;
  int N_B = celt_udiv(N, B), time_divide = 0, tf_change = ctx->tf_change;
  if (N == 1) {
    return quant_band_n1(ctx, X, nullptr, lowband_out);
  }
  const int recombine = std::max(0, tf_change);
  if (lowband_scratch && lowband && (recombine || ((N_B & 1) == 0 && tf_change < 0) || B0 > 1)) {
    copy_n_items(lowband, static_cast<std::size_t>(N), lowband_scratch);
    lowband = lowband_scratch;
  }
  for (int k = 0; k < recombine; k++) {
    if (encode) {
      haar1(X, N >> k, 1 << k);
    }
    if (lowband) {
      haar1(lowband, N >> k, 1 << k);
    }
    fill = bit_interleave_table[fill & 0xF] | bit_interleave_table[fill >> 4] << 2;
  }
  B >>= recombine;
  N_B <<= recombine;
  for (; (N_B & 1) == 0 && tf_change < 0; ++tf_change) {
    if (encode) {
      haar1(X, N_B, B);
    }
    if (lowband) {
      haar1(lowband, N_B, B);
    }
    fill |= fill << B;
    B <<= 1;
    N_B >>= 1;
    time_divide++;
  }
  const int B1 = B, N_B1 = N_B;
  if (B1 > 1) {
    if (encode) {
      remap_hadamard(X, N_B >> recombine, B1 << recombine, B0 == 1, false);
    }
    if (lowband) {
      remap_hadamard(lowband, N_B >> recombine, B1 << recombine, B0 == 1, false);
    }
  }
  const auto* cache = cache_bits50.data() + cache_index50[(LM + 1) * celt_default_nb_ebands + ctx->i];
  unsigned cm = quant_partition(ctx, X, N, b, B, lowband, LM, gain, fill, cache);
  if (ctx->resynth) {
    if (B1 > 1) {
      remap_hadamard(X, N_B1 >> recombine, B1 << recombine, B0 == 1, true);
    }
    N_B = N_B1;
    B = B1;
    for (int k = 0; k < time_divide; k++) {
      B >>= 1;
      N_B <<= 1;
      cm |= cm >> B;
      haar1(X, N_B, B);
    }
    for (int k = 0; k < recombine; k++) {
      cm = bit_deinterleave_table[cm];
      haar1(X, N0 >> k, 1 << k);
    }
    B <<= recombine;
    if (lowband_out) {
      const opus_val16 n = static_cast<float>(std::sqrt(N0));
      for (int j = 0; j < N0; j++) {
        lowband_out[j] = n * X[j];
      }
    }
    cm &= (1 << B) - 1;
  }
  return cm;
}

static unsigned quant_band_stereo(band_ctx* ctx, celt_norm* X, celt_norm* Y, int N, int b, int B, celt_norm* lowband, int LM, celt_norm* lowband_out, celt_norm* lowband_scratch, int fill) {
  ctx->refine_mono = ctx->encode && ctx->i < ctx->intensity;
  unsigned cm = 0;
  const int encode = ctx->encode;
  auto* ec = ctx->ec;
  if (N == 1) {
    return quant_band_n1(ctx, X, Y, lowband_out);
  }
  const int orig_fill = fill;
  if (encode && (ctx->bandE[ctx->i] < 1e-10f || ctx->bandE[celt_default_nb_ebands + ctx->i] < 1e-10f)) {
    if (ctx->bandE[ctx->i] > ctx->bandE[celt_default_nb_ebands + ctx->i]) {
      copy_n_items(X, static_cast<std::size_t>(N), Y);
    } else
      copy_n_items(Y, static_cast<std::size_t>(N), X);
  }
  const auto split = compute_theta(ctx, X, Y, N, &b, B, B, LM, 1, &fill);
  const auto mid = split.mid, side = split.side;
  if (N == 2) {
    int sign = 0;
    int mbits = b;
    int sbits = 0;
    if (split.itheta != 0 && split.itheta != 16384) {
      sbits = 1 << 3;
    }
    mbits -= sbits;
    const int c = split.itheta > 8192;
    ctx->remaining_bits -= sbits;
    celt_norm* x2 = c ? Y : X;
    celt_norm* y2 = c ? X : Y;
    if (sbits) {
      sign = ec_code<ec_enc_bits, ec_dec_bits>(ec, encode, int{encode && ((x2[0]) * (y2[1])) - ((x2[1]) * (y2[0])) < 0}, 1U);
    }
    sign = 1 - 2 * sign;
    cm = quant_band(ctx, x2, N, mbits, B, lowband, LM, lowband_out, 1.0f, lowband_scratch, orig_fill);
    if (ctx->resynth) {
      y2[0] = -sign * x2[1];
      y2[1] = sign * x2[0];
      X[0] = ((mid) * (X[0]));
      X[1] = ((mid) * (X[1]));
      Y[0] = ((side) * (Y[0]));
      Y[1] = ((side) * (Y[1]));
      auto tmp = X[0];
      X[0] = ((tmp) - (Y[0]));
      Y[0] = ((tmp) + (Y[0]));
      tmp = X[1];
      X[1] = ((tmp) - (Y[1]));
      Y[1] = ((tmp) + (Y[1]));
    }
  } else {
    const auto [mbits, sbits] = quant_partition_budget(split, b);
    const auto start_bits = ctx->remaining_bits;
    if (mbits >= sbits) {
      cm = quant_band(ctx, X, N, mbits, B, lowband, LM, lowband_out, 1.0f, lowband_scratch, fill);
      const int extra = quant_rebalance_budget(sbits, mbits, start_bits - ctx->remaining_bits, split.itheta != 0);
      cm |= quant_band(ctx, Y, N, extra, B, nullptr, LM, nullptr, side, nullptr, fill >> B);
    } else {
      cm = quant_band(ctx, Y, N, sbits, B, nullptr, LM, nullptr, side, nullptr, fill >> B);
      const int extra = quant_rebalance_budget(mbits, sbits, start_bits - ctx->remaining_bits, split.itheta != 16384);
      cm |= quant_band(ctx, X, N, extra, B, lowband, LM, lowband_out, 1.0f, lowband_scratch, fill);
    }
  }
  if (ctx->resynth) {
    if (N != 2) {
      stereo_merge(X, Y, mid, N);
    }
    if (split.inv) {
      negate_n(Y, N);
    }
  }
  return cm;
}

static constexpr auto celt_band_for_bin = [] consteval {
  std::array<unsigned char, eband5ms.back()> bands{};
  for (std::size_t band = 0; band + 1 < eband5ms.size(); ++band) {
    for (int bin = eband5ms[band]; bin < eband5ms[band + 1]; ++bin) {
      bands[bin] = static_cast<unsigned char>(band);
    }
  }
  return bands;
}();

struct celt_fold_range {
  int begin;
  int first_band;
  int end_band;
};

[[nodiscard]] static constexpr auto celt_lookup_fold_range(int start, int band, int fold_offset) noexcept -> celt_fold_range {
  const int width = eband5ms[band + 1] - eband5ms[band];
  const int begin = std::max<int>(eband5ms[start], eband5ms[fold_offset] - width);
  return {begin, celt_band_for_bin[begin], std::min(band, celt_band_for_bin[begin + width - 1] + 1)};
}

static void special_hybrid_folding(celt_norm* norm, celt_norm* norm2, int start, int M, int dual_stereo) {
  const int n1 = M * (eband5ms[start + 1] - eband5ms[start]);
  const int n2 = M * (eband5ms[start + 2] - eband5ms[start + 1]);
  copy_n_items(&norm[2 * n1 - n2], static_cast<std::size_t>(n2 - n1), &norm[n1]);
  if (dual_stereo) {
    copy_n_items(&norm2[2 * n1 - n2], static_cast<std::size_t>(n2 - n1), &norm2[n1]);
  }
}

static void compute_channel_weights(celt_ener Ex, celt_ener Ey, opus_val16* w) {
  const celt_ener minE = std::min(Ex, Ey);
  Ex += minE / 3.f;
  Ey += minE / 3.f;
  w[0] = Ex;
  w[1] = Ey;
}

static opus_uint32 celt_rank_donor(const int* iy) {
  constexpr int N = 8;
  opus_uint32 index = 0;
  int k = 0;
  for (int j = N - 1; j >= 0; --j) {
    if (j < N - 1)
      index += celt_pvq_u_entry(N - j, k);
    k += std::abs(iy[j]);
    if (iy[j] < 0)
      index += celt_pvq_u_entry(N - j, k + (j < N - 1));
  }
  return index;
}

struct celt_donor_candidate {
  opus_uint32 idx = 0;
  double x_hat[8] = {};
  double dot = 0.0;
  double ratio = 0.0;
  double early = 1.0;
};

static void celt_donor_shortlist(const celt_norm* x_orig, int band_i, int spread,
                                 celt_rotation_cache* rot_cache, const double U[8][8],
                                 celt_donor_candidate out[6], int* out_n, opus_uint32* out_base_idx) {
  constexpr int N = 8, K = 3, B = 1;
  const bool rotate = (2 * K < N) && (spread != 0);
  auto fwd_transform = [&](const float in[8], float out_z[8]) {
    for (int j = 0; j < 8; ++j)
      out_z[j] = in[j];
    for (int k = 0; k < 3; ++k)
      haar1(out_z, 8 >> k, 1 << k);
    if (rotate)
      exp_rotation(out_z, N, 1, B, K, spread, rot_cache);
  };
  auto eval_iy = [&](const int iy[8], const float z_orig[8], celt_donor_candidate& c, double base_dot) -> bool {
    double norm2 = 0.0, zdot = 0.0;
    std::array<int, K> occupied{};
    int count = 0;
    for (int j = 0; j < N; ++j) {
      norm2 += static_cast<double>(iy[j] * iy[j]);
      zdot += static_cast<double>(z_orig[j]) * static_cast<double>(iy[j]);
      if (iy[j] != 0)
        occupied[count++] = j;
    }
    if (norm2 <= 0.0)
      return false;
    const double inv_n = 1.0 / std::sqrt(norm2);
    c.dot = zdot * inv_n;
    c.ratio = (base_dot > 1e-12) ? (c.dot / base_dot) : 0.0;
    for (int j = 0; j < 8; ++j) {
      double s = 0.0;
      for (int i = 0; i < count; ++i) {
        const int q = occupied[i];
        s += static_cast<double>(iy[q]) * U[q][j];
      }
      c.x_hat[j] = s * inv_n;
    }
    c.early = c.x_hat[0] * c.x_hat[0] + c.x_hat[1] * c.x_hat[1];
    return true;
  };

  auto unpack_signed = [&](opus_uint32 idx, int slots[8]) {
    std::array<opus_int16, 8> y{};
    celt_pvq_unrank(N, K, idx, y.data());
    for (int j = 0; j < N; ++j)
      slots[j] = y[j];
  };

  float x_in[8], z_orig[8];
  for (int j = 0; j < 8; ++j)
    x_in[j] = x_orig[j];
  fwd_transform(x_in, z_orig);

  int base_iy[8] = {};
  float z_work[8];
  for (int j = 0; j < 8; ++j)
    z_work[j] = z_orig[j];
  const opus_uint32 base_idx = op_pvq_search_c(z_work, K, N, B, base_iy, false, nullptr, band_i);
  *out_base_idx = base_idx;
  unpack_signed(base_idx, base_iy);

  celt_donor_candidate base{};
  base.idx = base_idx;
  eval_iy(base_iy, z_orig, base, 1.0);
  const double base_dot = base.dot;
  base.ratio = 1.0;
  int n = 0;
  if (base_dot <= 1e-12) {
    *out_n = 0;
    return;
  }
  out[n++] = base;

  auto try_add = [&](const celt_donor_candidate& c, int cap_n) {
    if (n >= cap_n || c.dot <= 0.0 || c.ratio < 0.90)
      return;
    for (int m = 0; m < n; ++m) {
      if (out[m].idx == c.idx)
        return;
    }
    out[n++] = c;
  };

  const float alphas[2] = {1.0f, 4.0f};
  for (float alpha : alphas) {
    float xt[8], zt[8];
    for (int j = 0; j < 8; ++j)
      xt[j] = (j < 2) ? (x_in[j] / (1.0f + alpha)) : x_in[j];
    fwd_transform(xt, zt);
    int tiy[8] = {};
    const opus_uint32 tidx = op_pvq_search_c(zt, K, N, B, tiy, false, nullptr, band_i);
    unpack_signed(tidx, tiy);
    celt_donor_candidate tc{};
    tc.idx = tidx;
    if (eval_iy(tiy, z_orig, tc, base_dot))
      try_add(tc, 3);
  }

  celt_donor_candidate nb_best[3]{};
  int nb_n = 0;
  for (int p = 0; p < 8; ++p) {
    if (base_iy[p] == 0)
      continue;
    const int dp = (base_iy[p] > 0) ? -1 : 1;
    for (int q = 0; q < 8; ++q) {
      for (int dq = -1; dq <= 1; dq += 2) {
        if (p == q && dp + dq == 0)
          continue;
        int niy[8];
        int l1 = 0;
        for (int j = 0; j < 8; ++j)
          niy[j] = base_iy[j];
        niy[p] += dp;
        niy[q] += dq;
        for (int j = 0; j < 8; ++j)
          l1 += std::abs(niy[j]);
        if (l1 != K)
          continue;
        celt_donor_candidate nc{};
        if (!eval_iy(niy, z_orig, nc, base_dot))
          continue;
        if (nc.dot <= 0.0 || nc.ratio < 0.90)
          continue;
        const auto nidx = celt_rank_donor(niy);
        nc.idx = nidx;
        bool dup = false;
        for (int m = 0; m < n; ++m)
          dup = dup || (out[m].idx == nidx);
        for (int m = 0; m < nb_n; ++m)
          dup = dup || (nb_best[m].idx == nidx);
        if (dup)
          continue;
        if (nb_n < 3) {
          nb_best[nb_n++] = nc;
        } else {
          int worst = 0;
          for (int m = 1; m < 3; ++m) {
            if (nb_best[m].early > nb_best[worst].early)
              worst = m;
          }
          if (nc.early < nb_best[worst].early)
            nb_best[worst] = nc;
        }
      }
    }
  }
  for (int m = 0; m < nb_n; ++m)
    try_add(nb_best[m], 6);
  *out_n = n;
}

[[nodiscard]] static bool celt_encode_donor_pair(band_ctx& ctx, const celt_norm* left, const celt_norm* right,
                                                 int quota, int LM, double eL, double eR, double leverage) {
  constexpr int size = 8, count = 3;
  const auto* cache = cache_bits50.data() + cache_index50[(LM + 1) * celt_default_nb_ebands + ctx.i];
  if (quota > cache[cache[0]] + 12 || celt_pulse_index_for_bits(cache, quota - 1) != count)
    return false;
  const int cost = cache[count] + 1;
  if (ctx.remaining_bits < 2 * cost)
    return false;

  double inverse[size][size];
  for (int q = 0; q < size; ++q) {
    float column[size]{};
    column[q] = 1.0f;
    if (ctx.spread != 0)
      exp_rotation(column, size, -1, 1, count, ctx.spread);
    for (int k = 0; k < 3; ++k)
      haar1(column, size >> k, 1 << k);
    std::copy_n(column, size, inverse[q]);
  }

  celt_rotation_cache rotation_cache;
  celt_donor_candidate cL[6], cR[6];
  int nL = 0, nR = 0;
  opus_uint32 original_left, original_right;
  celt_donor_shortlist(left, ctx.i, ctx.spread, &rotation_cache, inverse, cL, &nL, &original_left);
  celt_donor_shortlist(right, ctx.i, ctx.spread, &rotation_cache, inverse, cR, &nR, &original_right);
  if (nL == 0 || nR == 0)
    return false;
  const double donor_power = eL * eL + eR * eR;
  const auto* X = left;
  const auto* Y = right;
  const double wL = eL * eL / donor_power;
  const double wR = eR * eR / donor_power;
  const auto source_early = [](const celt_norm* x) {
    double power = 0.0, early = 0.0;
    for (int k = 0; k < 8; ++k) {
      const double sq = static_cast<double>(x[k]) * x[k];
      power += sq;
      if (k < 2)
        early += sq;
    }
    return power > 1e-12 ? early / power : 0.25;
  };
  const double src_early_L = source_early(X);
  const double src_early_R = source_early(Y);
  const auto mid_energy = [](const celt_donor_candidate& a, const celt_donor_candidate& b) {
    double power = 0.0, early = 0.0;
    for (int k = 0; k < 8; ++k) {
      const double m = .5 * (a.x_hat[k] + b.x_hat[k]);
      const double sq = m * m;
      power += sq;
      if (k < 2)
        early += sq;
    }
    return std::pair{power, power > 1e-12 ? early / power : 1.0};
  };
  const auto [base_mid_power, q_base] = mid_energy(cL[0], cR[0]);
  const double mid_power_floor = std::max(.05, .25 * base_mid_power);
  const double exc_base_L = std::max(0.0, cL[0].early - src_early_L);
  const double exc_base_R = std::max(0.0, cR[0].early - src_early_R);
  int best_a = 0, best_b = 0;
  double best_net = 0.0;
  for (int a = 0; a < nL && base_mid_power >= .05; ++a) {
    if (wL >= .5 && src_early_L < .25 &&
        std::max(0.0, cL[a].early - src_early_L) > exc_base_L + 1e-6)
      continue;
    for (int b_i = 0; b_i < nR; ++b_i) {
      if (wR >= .5 && src_early_R < .25 &&
          std::max(0.0, cR[b_i].early - src_early_R) > exc_base_R + 1e-6)
        continue;
      const auto [candidate_mid_power, q] = mid_energy(cL[a], cR[b_i]);
      if (candidate_mid_power < mid_power_floor || q >= q_base - 1e-6)
        continue;
      const double benefit = leverage * (q_base - q);
      const double distortion = std::max(0.0, 2.0 *
                                                  (wL * (cL[0].dot - cL[a].dot) + wR * (cR[0].dot - cR[b_i].dot)));
      const double net = benefit - distortion;
      if (net > best_net) {
        best_net = net;
        best_a = a;
        best_b = b_i;
      }
    }
  }
  if (best_net <= 0.0)
    return false;
  const opus_uint32 book_size = celt_pvq_v_entry(size, count);
  ctx.remaining_bits -= 2 * cost;
  ec_enc_uint(ctx.ec, cL[best_a].idx, book_size);
  ec_enc_uint(ctx.ec, cR[best_b].idx, book_size);
  return true;
}

[[nodiscard]] static double celt_donor_leverage(int i, int b, int start, int end, int codedBands, int update_lowband,
                                                int M, const celt_norm* X_, const celt_norm* Y_,
                                                const celt_ener* bandE, const int* pulses, const celt_glog* coded_log_energy) {
  constexpr int nbEBands = celt_default_nb_ebands;
  constexpr int N = 8;
  const int norm_offset = M * eband5ms[start];
  int pred_fold = 0;
  int pred_upd = update_lowband;
  for (int j = i; j < codedBands; ++j) {
    const int nj = M * (eband5ms[j + 1] - eband5ms[j]);
    if ((M * eband5ms[j] - nj >= norm_offset || j == start + 1) && (pred_upd || pred_fold == 0))
      pred_fold = j;
    pred_upd = (j == i ? b : pulses[j]) > (nj << 3);
  }
  double receiver_pressure = 0.0;
  for (int r = codedBands; r < end && r < nbEBands; ++r) {
    const int nr = M * (eband5ms[r + 1] - eband5ms[r]);
    if ((M * eband5ms[r] - nr >= norm_offset || r == start + 1) && (pred_upd || pred_fold == 0))
      pred_fold = r;
    pred_upd = 0;
    if (pred_fold == 0)
      continue;
    const auto [r_begin, r_first, r_end] = celt_lookup_fold_range(start, r, pred_fold);
    (void)r_begin;
    if (i < r_first || i >= r_end)
      continue;
    const bool r_L_dom = bandE[r] >= bandE[nbEBands + r];
    if (coded_log_energy != nullptr &&
        static_cast<double>(r_L_dom ? coded_log_energy[r] : coded_log_energy[nbEBands + r]) <= 0.0)
      continue;
    const celt_norm* rx = (r_L_dom ? X_ : Y_) + M * eband5ms[r];
    double sl[8] = {};
    double tot = 0.0;
    for (int s = 0; s < nr; ++s) {
      const double e2 = static_cast<double>(rx[s]) * static_cast<double>(rx[s]);
      sl[s & 7] += e2;
      tot += e2;
    }
    if (tot <= 1e-12)
      continue;
    const double lead2 = (sl[0] + sl[1]) / tot;
    double max_sl = 0.0;
    for (int s = 0; s < 8; ++s)
      max_sl = std::max(max_sl, sl[s] / tot);
    if (lead2 <= 0.08 && max_sl >= 0.25) {
      const double e = bandE[(r_L_dom ? 0 : nbEBands) + r];
      receiver_pressure += (static_cast<double>(N) / nr) * (.25 - lead2) * e * e;
    }
  }

  const double eL = bandE[i];
  const double eR = bandE[nbEBands + i];
  const double donor_power = eL * eL + eR * eR;
  const double leverage = donor_power > 1e-12 ? receiver_pressure / donor_power : 0.0;
  return leverage;
}

struct celt_fold_attack {
  std::array<float, 24> original;
  unsigned quiet = 0;
  int paired_band = -1;
};

static void celt_align_fold_pulse(const band_ctx& ctx, celt_norm* left, celt_norm* right, int n, int quota, unsigned quiet, bool last_source) {
  constexpr int bands = celt_default_nb_ebands;
  constexpr int blocks = 8;
  constexpr int top_width = blocks * (eband5ms[bands] - eband5ms[bands - 1]);
  const auto* cache = cache_bits50.data() + cache_index50[4 * bands + ctx.i];
  if (celt_pulse_index_for_bits(cache, quota - 1) != 1 || ctx.remaining_bits < 2 * (cache[1] + 1))
    return;
  const bool align_tail = last_source && n == 2 * blocks && ctx.tf_change != 0;
  const int required = align_tail ? top_width : 4 * top_width;
  for (int c : {0, bands}) {
    const float top = ctx.bandE[c + bands - 1];
    const float source = ctx.bandE[c + ctx.i];
    if (!(top * top * n > required * source * source))
      return;
  }
  if (ctx.bandE[ctx.i] > ctx.bandE[bands + ctx.i])
    std::swap(left, right);
  const auto masked = [quiet](int j) {
    return quiet & (1u << ((j % blocks) / 2));
  };
  float weak = 0.f, strong = 0.f;
  for (int j = 0; j < n; ++j) {
    if (!masked(j)) {
      weak += left[j] * left[j];
      strong += right[j] * right[j];
    }
  }
  if (weak > 1e-12f && weak < .5f && strong > .5f) {
    if (align_tail) {
      std::copy_n(right, 2 * blocks, left);
      return;
    }
    if (ctx.tf_change == 1) {
      float peak = 0.f;
      int pair = 0;
      for (int t = 0; t < blocks; t += 2) {
        if (masked(t))
          continue;
        const float energy = right[t] * right[t] + right[t + 1] * right[t + 1] +
                             right[t + blocks] * right[t + blocks] + right[t + blocks + 1] * right[t + blocks + 1];
        if (energy > peak) {
          peak = energy;
          pair = t;
        }
      }
      const auto projection = [&](int j) {
        return left[j] + left[j + 1];
      };
      const int j = std::abs(projection(pair)) >= std::abs(projection(pair + blocks)) ? pair : pair + blocks;
      const float sum = projection(j);
      if (std::abs(sum) > 1e-6f) {
        std::fill_n(left, 2 * blocks, 0.f);
        left[j] = left[j + 1] = std::copysign(.7071067811865475f, sum);
        return;
      }
    }
    const float scale = 1.f / std::sqrt(weak);
    for (int j = 0; j < n; ++j)
      left[j] = masked(j) ? 0.f : scale * left[j];
  }
}

static bool celt_encode_fold_pair(band_ctx& ctx, const celt_norm* left, const celt_norm* right, int quota, const celt_fold_attack& attack, bool top_coded, bool fold_anchor) {
  constexpr int bands = celt_default_nb_ebands;
  const int band = ctx.i;
  const auto power = [&](int i) {
    return ctx.bandE[i] * ctx.bandE[i];
  };
  const float top = power(bands - 1) + power(2 * bands - 1);
  const float l = power(band), r = power(band + bands), total = l + r;
  if (!(total > 1e-12f && 4.f * total < top))
    return false;
  const auto* cache = cache_bits50.data() + cache_index50[4 * bands + band];
  const int q = celt_pulse_index_for_bits(cache, quota - 1);
  if (!q || (q == 1 && (ctx.tf_change != 1 || ctx.spread)) ||
      quota > cache[cache[0]] + 12 || ctx.remaining_bits < 2 * (cache[q] + 1))
    return false;

  const int count = q < 8 ? q : (8 + (q & 7)) << ((q >> 3) - 1);
  const int blocks = ctx.tf_change == 1 ? 4 : 8;
  const int weak = l > r;
  const auto write_indices = [&](opus_uint32 x, opus_uint32 y) {
    ctx.remaining_bits -= 2 * (cache[q] + 1);
    const auto size = celt_pvq_v_entry(8, count);
    ec_enc_uint(ctx.ec, x, size);
    ec_enc_uint(ctx.ec, y, size);
    return true;
  };
  if (attack.paired_band == band && count == 2 && ctx.tf_change == 0) {
    const auto* major = weak ? left : right;
    const auto* minor = weak ? right : left;
    const auto active = [&](int j) {
      return !(attack.quiet & (1u << (j / 2)));
    };
    int low = -1, high = -1;
    for (int j = 0; j < 8; ++j) {
      if (!active(j))
        continue;
      if (major[j] < (low < 0 ? 0.f : major[low]))
        low = j;
      if (major[j] > (high < 0 ? 0.f : major[high]))
        high = j;
    }
    int first = -1, second = -1;
    float peak = 0.f, runner = 0.f;
    for (int j = 0; j < 8; ++j) {
      if (!active(j) || j == low || j == high || minor[j] == 0.f)
        continue;
      const float energy = major[j] * major[j] + minor[j] * minor[j];
      if (energy > peak) {
        runner = std::exchange(peak, energy);
        second = std::exchange(first, j);
      } else if (energy > runner) {
        runner = energy;
        second = j;
      }
    }
    if (low >= 0 && high >= 0 && second >= 0) {
      std::array<int, 8> pair[2]{};
      pair[1 - weak][low] = -1;
      pair[1 - weak][high] = 1;
      for (int j : {first, second})
        pair[weak][j] = minor[j] < 0.f ? -1 : 1;
      return write_indices(celt_rank_donor(pair[0].data()), celt_rank_donor(pair[1].data()));
    }
  }
  const auto transform = [&](const float* src) {
    std::array<float, 8> v;
    std::copy_n(src, 8, v.begin());
    if (blocks == 4)
      haar1(v.data(), 8, 1);
    if (count < 4 && ctx.spread)
      exp_rotation(v.data(), 8, 1, blocks, count, ctx.spread, ctx.rotation_cache);
    return v;
  };
  std::array<int, 8> pulses[2];
  opus_uint32 index[2];
  for (int c = 0; c < 2; ++c) {
    auto v = transform(c ? right : left);
    index[c] = op_pvq_search_c(v.data(), count, 8, blocks, pulses[c].data(), false, nullptr, band);
    for (int& z : pulses[c])
      z = (z & 1) ? -(z >> 1) : z >> 1;
  }

  const auto quiet = [&](int j) {
    return (attack.quiet & (1u << (j / 2))) != 0;
  };
  const auto source = transform(band < 5 ? (weak ? right : left) : attack.original.data() + 8 * (band - 5));
  const auto& strong = pulses[1 - weak];
  auto& y = pulses[weak];
  const auto inverse_norm = [](const auto& v) {
    float norm = 0;
    for (int z : v)
      norm += static_cast<float>(z * z);
    return 1.f / std::sqrt(norm);
  };
  const float gain = inverse_norm(strong);
  const float center = band + .5f;
  constexpr int width = eband5ms[bands] - eband5ms[bands - 1];
  const float pressure = (.1f * top / width) * std::min(1.f, center * center / 20.f);
  const auto error = [&](const auto& v, float scale) {
    float dot = 0;
    for (int j = 0; j < 8; ++j)
      dot += v[j] * source[j];
    return 2.f * std::min(l, r) * (1.f - dot * scale);
  };
  const auto penalty = [&](const auto& v, float scale) {
    float early = 0, mid = 0;
    for (int j = 0; j < 8; ++j) {
      const float z = gain * strong[j] + scale * v[j];
      mid += z * z;
      if (quiet(j))
        early += z * z;
    }
    return pressure * (early / std::max(mid, .1f));
  };
  const float scale = inverse_norm(y);
  const float initial = error(y, scale);
  const float limit = initial + .1f * total;
  float best = initial + penalty(y, scale);
  int previous = -1;
  for (int pass = 0; count > 1 && pass < 3; ++pass) {
    int changed = -1, first = 0, second = 0;
    for (int j = 0; j < 8; j += 2) {
      const int sum = std::abs(y[j]) + std::abs(y[j + 1]);
      if (!sum || j == previous)
        continue;
      auto trial = y;
      for (int u = -sum; u <= sum; ++u) {
        const int magnitude = sum - std::abs(u);
        if (blocks == 8 && ((u == 0) != (y[j] == 0) || (magnitude == 0) != (y[j + 1] == 0)))
          continue;
        trial[j] = u;
        for (int v = magnitude; v >= -magnitude; v -= std::max(1, 2 * magnitude)) {
          if (u == y[j] && v == y[j + 1])
            continue;
          trial[j + 1] = v;
          const float norm = inverse_norm(trial);
          const float loss = error(trial, norm);
          if (loss > limit || loss >= best)
            continue;
          const float score = loss + penalty(trial, norm);
          if (score < best) {
            best = score;
            changed = j;
            first = u;
            second = v;
          }
        }
      }
    }
    if (changed < 0)
      break;
    y[changed] = first;
    y[changed + 1] = second;
    previous = changed;
  }
  if (count == 1) {
    int onset = -1;
    for (int j = 0; j < 8; ++j) {
      if (quiet(j))
        continue;
      if (y[j]) {
        onset = -1;
        break;
      }
      if (strong[j])
        onset = j;
    }
    if (onset >= 0) {
      y.fill(0);
      y[onset ^ 1] = -strong[onset];
      index[weak] = celt_rank_donor(y.data());
      if (top_coded && fold_anchor && 4.f * std::min(l, r) >= std::max(l, r) && pressure > total)
        index[1 - weak] = index[weak];
    }
  } else {
    if (blocks == 4 && gain > inverse_norm(y)) {
      auto reflected = strong;
      int missing = 0;
      bool active = false, spare = false;
      for (int j = 0; j < 8; ++j) {
        if (quiet(j)) {
          reflected[j] = -strong[j];
          missing += std::abs(strong[j] + y[j]);
        } else {
          active |= strong[j] != 0;
          spare |= std::abs(y[j]) > 1;
        }
      }
      if (missing == 1 && active && spare && error(reflected, gain) < best) {
        y = reflected;
        previous = 0;
      }
    }
    if (top_coded && blocks == 4 && pressure > std::min(l, r)) {
      int leak = -1, dest = -1, shared = 0;
      bool conflict = false;
      float peak = 0.f;
      for (int j = 0; j < 8; ++j) {
        if (quiet(j)) {
          conflict |= strong[j] != 0;
          if (y[j] != 0) {
            conflict |= leak >= 0 || std::abs(y[j]) > 1;
            leak = j;
          }
        } else {
          shared += strong[j] * y[j] > 0;
          conflict |= strong[j] * y[j] < 0;
          if (!y[j] && std::abs(strong[j]) == 1 && strong[j ^ 1] * y[j ^ 1] == 1 && source[j] * strong[j] > peak) {
            peak = source[j] * strong[j];
            dest = j;
          }
        }
      }
      if (!conflict && shared >= 2 && leak >= 0 && dest >= 0) {
        y[leak] = 0;
        y[dest] = strong[dest];
        previous = dest;
      }
    }
    if (previous >= 0)
      index[weak] = celt_rank_donor(y.data());
  }
  return write_indices(index[0], index[1]);
}

static void quant_all_bands(int encode, int start, int end, celt_norm* X_, celt_norm* Y_, unsigned char* collapse_masks, const celt_ener* bandE, int* pulses, int shortBlocks, int spread, int dual_stereo, int intensity, int* tf_res, opus_int32 total_bits, opus_int32 balance, ec_ctx* ec, int LM, int codedBands, opus_uint32* seed, int disable_inv, const celt_glog* coded_log_energy = nullptr, mono_fold_plan* mono_plan = nullptr, const celt_fold_attack* attack = nullptr) {
  constexpr int nbEBands = celt_default_nb_ebands;
  const int C = Y_ != nullptr ? 2 : 1;
  const int theta_rdo = encode && Y_ != nullptr && !dual_stereo;
  const bool resynth = !encode;
  const int M = 1 << LM;
  const int B = shortBlocks ? M : 1;
  const int norm_offset = M * eband5ms[start];
  const int norm_size = M * eband5ms[nbEBands - 1] - norm_offset;
  std::array<celt_norm, celt_max_norm_samples> norm_storage;
  celt_norm* const norm = norm_storage.data();
  celt_norm* const norm2 = norm + norm_size;
  std::array<celt_norm, celt_max_band_samples> lowband_scratch_storage;
  celt_norm* lowband_scratch = lowband_scratch_storage.data();
  std::array<opus_int16, celt_max_band_samples> decode_pulse_scratch;
  celt_rotation_cache rotation_cache;
  band_ctx ctx{};
  ctx.bandE = bandE;
  ctx.ec = ec;
  ctx.encode = encode;
  ctx.intensity = intensity;
  if (resynth)
    ctx.seed = *seed;
  ctx.spread = spread;
  ctx.disable_inv = disable_inv;
  ctx.resynth = resynth;
  ctx.refine_mono = encode && Y_ == nullptr;
  ctx.mono_plan = mono_plan;
  ctx.decode_pulse_scratch = decode_pulse_scratch.data();
  ctx.avoid_split_noise = B > 1;
  ctx.rotation_cache = encode ? &rotation_cache : nullptr;
  int fold_offset = 0, update_lowband = 1;
  bool deep_fold = false;
  const int process_end = encode ? std::min(end, codedBands) : end;
  const auto changed_fold_sources = [&](int band) -> unsigned {
    if (fold_offset == 0 || (spread == 3 && B <= 1 && tf_res[band] >= 0))
      return 0;
    const auto [begin, first_band, end_band] = celt_lookup_fold_range(start, band, fold_offset);
    const bool hybrid_source = eband5ms[start + 2] - eband5ms[start + 1] > eband5ms[start + 1] - eband5ms[start] && begin < eband5ms[start + 2];
    return mono_plan->changed_mask & (((1U << end_band) - (1U << first_band)) | (static_cast<unsigned>(hybrid_source) << start));
  };
  for (int i = start; i < process_end; i++) {
    int effective_lowband = -1;
    unsigned x_cm, y_cm;
    ctx.i = i;
    const int last = i == end - 1;
    celt_norm* const X = X_ + M * eband5ms[i];
    celt_norm* const Y = Y_ != nullptr ? Y_ + M * eband5ms[i] : nullptr;
    const int N = M * eband5ms[i + 1] - M * eband5ms[i];
    const opus_int32 tell = ec_tell_frac(ec);
    if (i != start) {
      balance -= tell;
    }
    const opus_int32 remaining_bits = total_bits - tell - 1;
    ctx.remaining_bits = remaining_bits;
    int b = 0;
    if (i <= codedBands - 1) {
      const opus_int32 curr_balance = balance / std::min(3, codedBands - i);
      b = std::max(0, std::min(16383, std::min(remaining_bits + 1, pulses[i] + curr_balance)));
    }
    const bool foldable = M * eband5ms[i] - N >= M * eband5ms[start] || i == start + 1;
    deep_fold = deep_fold || (encode && foldable && update_lowband);
    if ((resynth || mono_plan != nullptr) && foldable && (update_lowband || fold_offset == 0))
      fold_offset = i;
    if (mono_plan != nullptr)
      mono_plan->fold_mask = changed_fold_sources(i);
    if (resynth && i == start + 1) {
      special_hybrid_folding(norm, norm2, start, M, dual_stereo);
    }
    const int tf_change = tf_res[i];
    ctx.tf_change = tf_change;
    if (last) {
      lowband_scratch = nullptr;
    }
    if (resynth && fold_offset != 0 && (spread != 3 || B > 1 || tf_change < 0)) {
      const auto [begin, fold_start, fold_end] = celt_lookup_fold_range(start, i, fold_offset);
      effective_lowband = M * begin - norm_offset;
      x_cm = y_cm = 0;
      for (int fold_i = fold_start; fold_i < fold_end; ++fold_i) {
        x_cm |= collapse_masks[fold_i * C];
        y_cm |= collapse_masks[fold_i * C + C - 1];
      }
    } else
      x_cm = y_cm = (1 << B) - 1;
    if (dual_stereo && i == intensity) {
      dual_stereo = 0;
      if (resynth)
        for (int j = 0; j < M * eband5ms[i] - norm_offset; j++) {
          norm[j] = (.5f * (norm[j] + norm2[j]));
        }
    }
    celt_norm* const lowband = effective_lowband != -1 ? norm + effective_lowband : nullptr;
    celt_norm* const lowband2 = effective_lowband != -1 ? norm2 + effective_lowband : nullptr;
    celt_norm* const lowband_out = last ? nullptr : norm + M * eband5ms[i] - norm_offset;
    celt_norm* const lowband_out2 = last ? nullptr : norm2 + M * eband5ms[i] - norm_offset;
    ctx.avoid_pre_echo_split = encode && B > 1 && Y != nullptr && !dual_stereo && i >= intensity && !deep_fold;
    if (dual_stereo) {
      bool donor_encoded = false;
      if (encode && B == 8 && LM == 3 && start == 0 && codedBands < end && N == 8 && tf_change == 3 && i < intensity) {
        const auto* cache = cache_bits50.data() + cache_index50[(LM + 1) * nbEBands + i];
        const int quota = b / 2;
        if (quota <= cache[cache[0]] + 12 && celt_pulse_index_for_bits(cache, quota - 1) == 3 &&
            ctx.remaining_bits >= 2 * (cache[3] + 1)) {
          const double leverage = celt_donor_leverage(i, b, start, end, codedBands, update_lowband, M, X_, Y_,
                                                      bandE, pulses, coded_log_energy);
          if (leverage > 0.0)
            donor_encoded = celt_encode_donor_pair(ctx, X, Y, quota, LM, bandE[i], bandE[nbEBands + i], leverage);
        }
      }
      if (!donor_encoded && attack && i < 8 && tf_change <= 1)
        donor_encoded = celt_encode_fold_pair(ctx, X, Y, b / 2, *attack, codedBands == end, b > (N << 3) && pulses[i + 1] <= (N << 3));
      if (attack && N > 8 && codedBands < end) {
        const bool last_dual = i + 1 == intensity;
        const bool single_pair = last_dual && tf_change == 1 && N == 16 && !spread && std::popcount(attack->quiet) == 3;
        if (tf_change <= 0 || single_pair || (tf_change == 1 && N == 16 && i == attack->paired_band))
          celt_align_fold_pulse(ctx, X, Y, N, b / 2, attack->quiet, single_pair || (last_dual && codedBands == intensity));
      }
      if (!donor_encoded) {
        x_cm = quant_band(&ctx, X, N, b / 2, B, lowband, LM, lowband_out, 1.0f, lowband_scratch, x_cm);
        y_cm = quant_band(&ctx, Y, N, b / 2, B, lowband2, LM, lowband_out2, 1.0f, lowband_scratch, y_cm);
      }
    } else if (Y != nullptr) {
      ctx.rdo = theta_rdo && i < intensity && B == 1;
      if (ctx.rdo) {
        const auto decoded_gain = [&](int channel) {
          const int index = channel * nbEBands + i;
          return coded_log_energy != nullptr ? exp2f(std::min(32.f, coded_log_energy[index] + static_cast<opus_val32>(eMeans[i]))) : bandE[index];
        };
        const opus_val32 left_gain = decoded_gain(0), right_gain = decoded_gain(1);
        const opus_val32 scale = 1.f / std::max({bandE[i], bandE[nbEBands + i], left_gain, right_gain});
        opus_val32 left = 0, right = 0, cross = 0;
        for (int j = 0; j < N; ++j) {
          const opus_val32 l = scale * bandE[i] * X[j], r = scale * bandE[nbEBands + i] * Y[j];
          left += l * l;
          right += r * r;
          cross += l * r;
        }
        ctx.rdo_angle = celt_gram_angle(left, right, cross);
        ctx.rdo_left = scale * left_gain;
        ctx.rdo_right = scale * right_gain;
      }
      x_cm = y_cm = quant_band_stereo(&ctx, X, Y, N, b, B, lowband, LM, lowband_out, lowband_scratch, x_cm | y_cm);
    } else {
      x_cm = y_cm = quant_band(&ctx, X, N, b, B, lowband, LM, lowband_out, 1.0f, lowband_scratch, x_cm | y_cm);
    }
    if (resynth) {
      collapse_masks[i * C] = static_cast<unsigned char>(x_cm);
      collapse_masks[i * C + C - 1] = static_cast<unsigned char>(y_cm);
    }
    balance += pulses[i] + tell;
    update_lowband = b > (N << 3);
    ctx.avoid_split_noise = 0;
  }
  if (mono_plan != nullptr) {
    for (int band = process_end; band < end; ++band) {
      const int width = M * (eband5ms[band + 1] - eband5ms[band]);
      if ((M * eband5ms[band] - width >= norm_offset || band == start + 1) && (update_lowband || fold_offset == 0))
        fold_offset = band;
      mono_plan->needed_mask |= changed_fold_sources(band);
      update_lowband = 0;
    }
  }
  if (resynth)
    *seed = ctx.seed;
}

static void comb_filter_const_c(opus_val32* y, opus_val32* x, int T, int N, celt_coef g10, celt_coef g11, celt_coef g12) {
  for (int i = 0; i < N; ++i) {
    const opus_val32 delayed_0 = x[i - T];
    const opus_val32 delayed_1 = x[i - T + 1] + x[i - T - 1];
    const opus_val32 delayed_2 = x[i - T + 2] + x[i - T - 2];
    y[i] = x[i] + g10 * delayed_0 + g11 * delayed_1 + g12 * delayed_2;
  }
}

#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
[[nodiscard]] static inline auto comb_filter_sample(opus_val32 center, const opus_val32* delayed, celt_coef g10,
                                                    celt_coef g11, celt_coef g12) noexcept -> opus_val32 {
  const opus_val32 delayed_0 = delayed[0];
  const opus_val32 delayed_1 = delayed[1] + delayed[-1];
  const opus_val32 delayed_2 = delayed[2] + delayed[-2];
  return center + g10 * delayed_0 + g11 * delayed_1 + g12 * delayed_2;
}

static void comb_filter_const_tiled(opus_val32* y, opus_val32* x, int T, int N, celt_coef g10, celt_coef g11, celt_coef g12) {
  int i = 0;
  constexpr int width = 8;
  if (T >= 18 && N >= width) {
    const auto before = std::less<const opus_val32*>{};
    const bool disjoint = !before(y, x + N) || !before(x - T - 2, y + N);
    if ((x == y || disjoint) && std::isfinite(g10) && std::isfinite(g11) && std::isfinite(g12)) {
      const auto* delayed = x - T - 2;
      const bool joined = T <= N + 2;
      const int delayed_length = joined ? N + T + 2 : N + 4;
      if (opuscpp_simd::finite_samples(delayed, delayed_length) &&
          (joined || opuscpp_simd::finite_samples(x, N))) {
        const auto* history = x - T;
        for (; i + width <= N; i += width) {
          std::array<opus_val32, width> samples;
          for (int lane = 0; lane < width; ++lane)
            samples[lane] = comb_filter_sample(x[i + lane], history + i + lane, g10, g11, g12);
          std::ranges::copy(samples, y + i);
        }
      }
    }
  }
  if (i < N)
    comb_filter_const_c(y + i, x + i, T, N - i, g10, g11, g12);
}

#endif

static void comb_filter(opus_val32* y, opus_val32* x, int T0, int T1, int N, opus_val16 g0, opus_val16 g1, int tapset0, int tapset1, int overlap) {
  int i;
  celt_coef g00, g01, g02, g10, g11, g12;
  if (g0 == 0 && g1 == 0) {
    if (x != y) {
      move_n_items(x, static_cast<std::size_t>(N), y);
    }
    return;
  }
  T0 = std::max(T0, 15);
  T1 = std::max(T1, 15);
  g00 = ((g0) * (comb_filter_tapset_gains[tapset0][0]));
  g01 = ((g0) * (comb_filter_tapset_gains[tapset0][1]));
  g02 = ((g0) * (comb_filter_tapset_gains[tapset0][2]));
  g10 = ((g1) * (comb_filter_tapset_gains[tapset1][0]));
  g11 = ((g1) * (comb_filter_tapset_gains[tapset1][1]));
  g12 = ((g1) * (comb_filter_tapset_gains[tapset1][2]));
  if (g0 == g1 && T0 == T1 && tapset0 == tapset1) {
    overlap = 0;
  }
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
  i = 0;
  constexpr int width = 8;
  if (overlap >= width && T0 >= 18 && T1 >= 18) {
    const auto [near, far] = std::minmax(T0, T1);
    const auto before = std::less<const opus_val32*>{};
    const bool disjoint = !before(y, x + overlap) || !before(x - far - 2, y + overlap);
    if ((x == y || disjoint) && std::isfinite(g0) && std::isfinite(g1)) {
      const int distance = far - near;
      const auto* oldest = x - far - 2;
      const bool finite_history = distance <= overlap + 4
                                      ? opuscpp_simd::finite_samples(oldest, overlap + 4 + distance)
                                      : opuscpp_simd::finite_samples(oldest, overlap + 4) &&
                                            opuscpp_simd::finite_samples(x - near - 2, overlap + 4);
      if (finite_history && opuscpp_simd::finite_samples(x, overlap)) {
        for (; i + width <= overlap; i += width) {
          std::array<opus_val32, width> samples;
          for (int lane = 0; lane < width; ++lane) {
            const int j = i + lane;
            const celt_coef f = celt_tables.comb_fade[j][0];
            const celt_coef complement = celt_tables.comb_fade[j][1];
            const opus_val32 old_period = g00 * x[j - T0] + g01 * (x[j - T0 + 1] + x[j - T0 - 1]) + g02 * (x[j - T0 + 2] + x[j - T0 - 2]);
            const opus_val32 new_period = g10 * x[j - T1] + g11 * (x[j - T1 + 1] + x[j - T1 - 1]) + g12 * (x[j - T1 + 2] + x[j - T1 - 2]);
            samples[lane] = x[j] + complement * old_period + f * new_period;
          }
          std::ranges::copy(samples, y + i);
        }
      }
    }
  }
  for (; i < overlap; i++) {
#else
  for (i = 0; i < overlap; i++) {
#endif
    const celt_coef f = celt_tables.comb_fade[i][0];
    const celt_coef complement = celt_tables.comb_fade[i][1];
    const opus_val32 old_period = g00 * x[i - T0] + g01 * (x[i - T0 + 1] + x[i - T0 - 1]) + g02 * (x[i - T0 + 2] + x[i - T0 - 2]);
    const opus_val32 new_period = g10 * x[i - T1] + g11 * (x[i - T1 + 1] + x[i - T1 - 1]) + g12 * (x[i - T1 + 2] + x[i - T1 - 2]);
    y[i] = x[i] + complement * old_period + f * new_period;
  }
  if (g1 == 0) {
    if (x != y) {
      move_n_items(x + overlap, static_cast<std::size_t>(N - overlap), y + overlap);
    }
    return;
  }
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
  comb_filter_const_tiled(y + i, x + i, T1, N - i, g10, g11, g12);
#else
  comb_filter_const_c(y + i, x + i, T1, N - i, g10, g11, g12);
#endif
}

static constexpr std::array<std::array<signed char, 8>, 4> tf_select_table =
    numeric_blob_matrix<signed char, 8>(R"blob(00FF00FF00FF00FF00FF00FE010001FF00FE00FD020001FF00FE00FD030001FF)blob");
[[nodiscard]] static auto celt_caps_for(int LM, int C) noexcept -> const std::array<int, celt_default_nb_ebands>&;

[[nodiscard]] static int celt_input_spreading_decision(const celt_norm* X,
                                                       int start, int end, int C, int N, int LM, const celt_input_spreading_counts& precomputed) noexcept {
  const int M = 1 << LM;
  auto [score, bands, valid] = precomputed.valid ? precomputed : celt_input_spreading_counts{};
  if (!valid) {
    for (int c = 0; c < C; ++c) {
      for (int band = start; band < end; ++band) {
        const int size = M * (eband5ms[band + 1] - eband5ms[band]);
        if (size <= 8)
          continue;
        const auto* x = X + c * N + M * eband5ms[band];
        score += celt_spreading_band_score(size, [x](int j) {
          return x[j];
        });
        ++bands;
      }
    }
  }
  if (bands == 0)
    return 2;
  const int normalized_score = (score << 8) / bands;
  return normalized_score < 80 ? 3 : normalized_score < 256 ? 2
                                 : normalized_score < 384   ? 1
                                                            : 0;
}

[[nodiscard]] constexpr auto celt_hybrid_target(opus_int32 base_target, int LM, int silk_offset, opus_val16 tf_estimate) noexcept -> opus_int32 {
  auto target = base_target;
  if (silk_offset < 100) {
    target += 12 << 3 >> (3 - LM);
  }
  if (silk_offset > 100) {
    target -= 18 << 3 >> (3 - LM);
  }
  target += static_cast<opus_int32>((tf_estimate - 0.25f) * static_cast<opus_val16>(50 << 3));
  if (tf_estimate > 0.7f) {
    target = std::max(target, 50 << 3);
  }
  return target;
}

#if defined(OPUSCPP_ENABLE_TEST_HOOKS)
int opuscpp_test_hybrid_target(int base_target, int LM, int silk_offset, float tf_estimate) noexcept {
  return celt_hybrid_target(base_target, LM, silk_offset, static_cast<opus_val16>(tf_estimate));
}
#endif

static void celt_commit_band_state(celt_glog* old_band, celt_glog* old_log, celt_glog* old_log2, int channels, int start, int end, bool is_transient, bool mirror_mono) {
  constexpr int nbEBands = celt_default_nb_ebands;
  const auto count = static_cast<std::size_t>(channels * nbEBands);
  if (mirror_mono) {
    copy_n_items(old_band, static_cast<std::size_t>(nbEBands), old_band + nbEBands);
  }
  if (!is_transient) {
    copy_n_items(old_log, count, old_log2);
    copy_n_items(old_band, count, old_log);
  } else {
    for (auto index = std::size_t{}; index < count; ++index)
      old_log[index] = std::min(old_log[index], old_band[index]);
  }
  for (int channel = 0; channel < channels; ++channel) {
    auto* band = old_band + channel * nbEBands;
    auto* log = old_log + channel * nbEBands;
    auto* log2 = old_log2 + channel * nbEBands;
    auto clear_range = [&](int offset, std::size_t length) {
      std::fill_n(band + offset, length, 0.f);
      std::fill_n(log + offset, length, -(28.f));
      std::fill_n(log2 + offset, length, -(28.f));
    };
    if (start > 0) {
      clear_range(0, static_cast<std::size_t>(start));
    }
    if (end < nbEBands) {
      clear_range(end, static_cast<std::size_t>(nbEBands - end));
    }
  }
}

template <bool Encode>
static auto process_celt_dynalloc(ec_ctx* coder, std::span<int> offsets, std::span<const int> cap, int start, int end, int C, int LM, opus_int32 total_bits, int& total_boost) -> opus_int32 {
  int dynalloc_logp = 6;
  total_bits <<= 3;
  total_boost = 0;
  auto tell = ec_tell_frac(coder);
  for (int i = start; i < end; ++i) {
    int boost = 0, dynalloc_loop_logp = dynalloc_logp, j = 0;
    const int width = C * (eband5ms[i + 1] - eband5ms[i]) << LM;
    const int quanta = std::min(width << 3, std::max(6 << 3, width));
    for (; static_cast<opus_int32>(tell + (dynalloc_loop_logp << 3)) < total_bits - total_boost && boost < cap[i]; ++j) {
      const int flag = ec_code<ec_enc_bit_logp, ec_dec_bit_logp>(coder, Encode, int{Encode && j < offsets[i]}, dynalloc_loop_logp);
      tell = ec_tell_frac(coder);
      if (!flag) {
        break;
      }
      boost += quanta;
      total_boost += quanta;
      dynalloc_loop_logp = 1;
    }
    if (j) {
      dynalloc_logp = std::max(2, dynalloc_logp - 1);
    }
    offsets[i] = boost;
  }
  return tell;
}

template <class State>
  requires(std::same_as<State, CeltEncoderInternal> || std::same_as<State, CeltDecoderInternal>)
[[nodiscard]] static inline auto celt_storage(State* st) noexcept -> celt_sig* {
  static_assert(sizeof(State) % alignof(celt_sig) == 0);
  return reinterpret_cast<celt_sig*>(reinterpret_cast<std::byte*>(st) + sizeof(State));
}

[[nodiscard]] static constexpr auto celt_encoder_storage_count(int channels) noexcept -> std::size_t {
  return static_cast<std::size_t>(channels) * (celt_default_overlap + celt_max_pitch_period + 2 * celt_default_nb_ebands);
}

struct celt_encoder_views {
  celt_sig* prefilter_mem{};
  celt_glog *oldBandE{}, *energyError{};
};

[[nodiscard]] static inline auto make_celt_encoder_views(CeltEncoderInternal* st) noexcept -> celt_encoder_views {
  const int channels = st->channels;
  auto* const prefilter_mem = celt_storage(st) + channels * celt_default_overlap;
  auto* const oldBandE = reinterpret_cast<celt_glog*>(prefilter_mem + channels * celt_max_pitch_period);
  return {prefilter_mem, oldBandE, oldBandE + channels * celt_default_nb_ebands};
}

[[nodiscard]] static auto celt_frame_lm(const int frame_size) noexcept -> int {
  const auto scale = static_cast<unsigned>(frame_size / celt_short_mdct_size);
  return frame_size % celt_short_mdct_size == 0 && std::has_single_bit(scale) && scale <= (1U << celt_max_lm) ? std::countr_zero(scale)
                                                                                                              : -1;
}

static void compute_mdcts(int shortBlocks, celt_sig* in, celt_sig* out, int C, int CC, int LM, int upsample, float* forward_scratch) {
  const int overlap = celt_default_overlap;
  int N, B, shift, i, b, c;
  if (shortBlocks) {
    B = shortBlocks;
    N = celt_short_mdct_size;
    shift = celt_max_lm;
  } else {
    B = 1;
    N = celt_short_mdct_size << LM;
    shift = celt_max_lm - LM;
  }
  const int bn = B * N;
  const bool same_input = C == 1 && CC == 2 && std::memcmp(in, in + bn + overlap, static_cast<std::size_t>(bn + overlap) * sizeof(celt_sig)) == 0;
  for (c = 0; c < (same_input ? 1 : CC); ++c)
    for (b = 0; b < B; b++) {
      clt_mdct_forward_c(in + c * (B * N + overlap) + b * N, &out[b + c * N * B], shift,
                         B, forward_scratch);
    }
  if (same_input)
    copy_n_items(out, static_cast<std::size_t>(bn), out + bn);
  if (CC == 2 && C == 1) {
    for (i = 0; i < bn; i++) {
      out[i] = .5f * out[i] + .5f * out[bn + i];
    }
  }
  if (upsample != 1) {
    for (c = 0; c < C; ++c) {
      const int bound = B * N / upsample;
      auto* band = out + c * B * N;
      for (int j = 0; j < bound; ++j) {
        band[j] *= upsample;
      }
      zero_n_items(&out[c * B * N + bound], static_cast<std::size_t>(B * N - bound));
    }
  }
}

static double l1_metric(const celt_norm* tmp, int N, int LM, opus_val16 bias, const celt_norm* side = nullptr, opus_val32 L1 = 0, opus_val32 side_L1 = 0) {
  if (side == nullptr) {
    for (int i = 0; i < N; ++i)
      L1 += std::fabs(tmp[i]);
    L1 += LM * bias * L1;
    return L1;
  }
  for (int i = 0; i < N; ++i) {
    L1 += std::fabs(tmp[i]);
    side_L1 += std::fabs(side[i]);
  }
  L1 += LM * bias * L1;
  side_L1 += LM * bias * side_L1;
  return L1 == 0 || side_L1 == 0 ? static_cast<double>(L1) + side_L1 : static_cast<double>(L1) * side_L1;
}

static inline std::array<opus_val32, 2> haar_pair(celt_norm* output, const celt_norm* input, int first_index, int second_index) {
  const opus_val32 first = .70710678f * input[first_index];
  const opus_val32 second = .70710678f * input[second_index];
  const opus_val32 sum = first + second;
  const opus_val32 difference = first - second;
  output[first_index] = sum;
  output[second_index] = difference;
  return {sum, difference};
}

static double haar_l1_metric(celt_norm* output, const celt_norm* input, int N0, int stride, int LM, opus_val16 bias,
                             celt_norm* side_output = nullptr, const celt_norm* side_input = nullptr) {
  opus_val32 L1 = 0, side_L1 = 0;
  const int pairs = N0 >> 1;
  const int summed = stride == 1 ? 2 * pairs : 0;
  if (stride == 1) {
    for (int pair = 0; pair < pairs; ++pair) {
      const int base = 2 * pair;
      const auto [sum, difference] = haar_pair(output, input, base, base + 1);
      L1 += std::fabs(sum);
      L1 += std::fabs(difference);
      if (side_input != nullptr) {
        const auto [side_sum, side_difference] = haar_pair(side_output, side_input, base, base + 1);
        side_L1 += std::fabs(side_sum);
        side_L1 += std::fabs(side_difference);
      }
    }
  } else {
    for (int pair = 0; pair < pairs; ++pair) {
      const int base = 2 * stride * pair;
      for (int offset = 0; offset < stride; ++offset) {
        haar_pair(output, input, base + offset, base + stride + offset);
        if (side_input != nullptr)
          haar_pair(side_output, side_input, base + offset, base + stride + offset);
      }
    }
  }
  for (int index = 2 * pairs * stride; index < N0 * stride; ++index) {
    output[index] = input[index];
    if (side_input != nullptr)
      side_output[index] = side_input[index];
  }
  return l1_metric(output + summed, N0 * stride - summed, LM, bias, side_input != nullptr ? side_output + summed : nullptr, L1, side_L1);
}

static int tf_analysis(int len, int isTransient, int* tf_res, const celt_norm* X, int N0, int LM, opus_val16 tf_estimate, int tf_chan, int coupled_end, const celt_ener* bandE, int intensity_start) {
  const opus_val16 bias = .04f * std::max(-.25f, .5f - tf_estimate);
  std::array<int, celt_default_nb_ebands> path0, path1;
  std::array<celt_norm, celt_max_band_samples> tmp, tmp_1, tmp_side, tmp_side_1;
  std::array<std::array<double, 4>, celt_default_nb_ebands> legal_cost;
  struct basis_plan {
    std::array<signed char, 4> state_level;
    unsigned char legal_levels, last_legal_level;
  };
  static constexpr auto plans = [] {
    std::array<std::array<basis_plan, 4>, 4> rows{};
    for (int lm = 0; lm <= celt_max_lm; ++lm) {
      for (int transient = 0; transient < 2; ++transient) {
        for (int odd_width = 0; odd_width < 2; ++odd_width) {
          auto& plan = rows[lm][2 * transient + odd_width];
          for (int state = 0; state < (transient ? 4 : 2); ++state) {
            const int tf = tf_select_table[lm][4 * transient + state];
            const int level = transient ? (tf < 0 && odd_width ? 0 : tf)
                                        : std::min(-tf, lm + (odd_width == 0));
            plan.state_level[state] = static_cast<signed char>(level);
            plan.legal_levels |= static_cast<unsigned char>(1U << (level + 1));
            plan.last_legal_level = std::max(plan.last_legal_level, static_cast<unsigned char>(std::max(level, 0)));
          }
        }
      }
    }
    return rows;
  }();
  const int legal_states = isTransient ? 4 : 2;
  int tf_select = 0;
  for (int i = 0; i < len; i++) {
    int k, N;
    double L1;
    N = (eband5ms[i + 1] - eband5ms[i]) << LM;
    const bool coupled = i < coupled_end;
    const auto& [state_level, legal_levels, last_legal_level] =
        plans[LM][2 * isTransient + ((N >> LM) & 1)];
    const auto record_legal_cost = [&](int level, double value) {
      if ((legal_levels & (1u << (level + 1))) == 0)
        return;
      const double cost = value > 0 ? N * std::log2(value) : 0;
      for (int state = 0; state < legal_states; ++state) {
        if (state_level[state] == level)
          legal_cost[i][state] = cost;
      }
    };
    const bool intensity = !coupled && intensity_start >= 0 && i >= intensity_start;
    copy_n_items(&X[(coupled || intensity ? 0 : tf_chan * N0) + (eband5ms[i] << LM)], static_cast<std::size_t>(N), tmp.data());
    if (coupled || intensity)
      copy_n_items(&X[N0 + (eband5ms[i] << LM)], static_cast<std::size_t>(N), tmp_side.data());
    if (coupled) {
      {
        std::array<opus_val16, 2> weights;
        compute_channel_weights(bandE[i], bandE[celt_default_nb_ebands + i], weights.data());
        const auto left_gain = std::sqrt(weights[0]), right_gain = std::sqrt(weights[1]);
        for (int j = 0; j < N; ++j) {
          tmp[j] *= left_gain;
          tmp_side[j] *= right_gain;
        }
      }
      stereo_split(tmp.data(), tmp_side.data(), N);
    } else if (intensity) {
      if ((stereo_itheta(tmp.data(), tmp_side.data(), 1, N) >> 16) > 8192)
        negate_n(tmp_side.data(), N);
      intensity_stereo(tmp.data(), tmp_side.data(), bandE, i, N);
    }
    L1 = l1_metric(tmp.data(), N, isTransient ? LM : 0, bias, coupled ? tmp_side.data() : nullptr);
    record_legal_cost(0, L1);
    if (isTransient && (legal_levels & 1u) != 0) {
      L1 = haar_l1_metric(tmp_1.data(), tmp.data(), N >> LM, 1 << LM, LM + 1, bias, tmp_side_1.data(), coupled ? tmp_side.data() : nullptr);
      record_legal_cost(-1, L1);
    }
    const int haar_levels = last_legal_level;
    for (k = 0; k < haar_levels; k++) {
      const int B = isTransient ? (LM - k - 1) : k + 1;
      if ((legal_levels & (1u << (k + 2))) != 0) {
        L1 = haar_l1_metric(tmp.data(), tmp.data(), N >> k, 1 << k, B, bias, tmp_side.data(), coupled ? tmp_side.data() : nullptr);
        record_legal_cost(k + 1, L1);
      } else {
        haar1(tmp.data(), N >> k, 1 << k);
        if (coupled)
          haar1(tmp_side.data(), N >> k, 1 << k);
      }
    }
  }
  {
    std::array<int, celt_default_nb_ebands> best_path;
    double best_cost = std::numeric_limits<double>::max();
    const int first_logp = isTransient ? 2 : 4;
    const int later_logp = isTransient ? 4 : 5;
    const double first_stay = -std::log2(isTransient ? .75 : .9375);
    const double later_stay = -std::log2(isTransient ? .9375 : .96875);
    for (int sel = 0; sel < (isTransient ? 2 : 1); ++sel) {
      double cost0 = legal_cost[0][2 * sel] + first_stay;
      double cost1 = legal_cost[0][2 * sel + 1] + first_logp;
      for (int i = 1; i < len; ++i) {
        const double from00 = cost0 + later_stay, from10 = cost1 + later_logp;
        const double from01 = cost0 + later_logp, from11 = cost1 + later_stay;
        path0[i] = from00 < from10 ? 0 : 1;
        path1[i] = from01 < from11 ? 0 : 1;
        cost0 = std::min(from00, from10) + legal_cost[i][2 * sel];
        cost1 = std::min(from01, from11) + legal_cost[i][2 * sel + 1];
      }
      tf_res[len - 1] = cost0 < cost1 ? 0 : 1;
      for (int i = len - 2; i >= 0; --i)
        tf_res[i] = tf_res[i + 1] == 1 ? path1[i + 1] : path0[i + 1];
      const int changed = std::any_of(tf_res, tf_res + len, [](int value) {
        return value != 0;
      });
      const int selector_cost = tf_select_table[LM][4 * isTransient + changed] != tf_select_table[LM][4 * isTransient + 2 + changed];
      const double cost = std::min(cost0, cost1) + selector_cost;
      if (cost < best_cost) {
        best_cost = cost;
        tf_select = sel;
        std::copy_n(tf_res, len, best_path.begin());
      }
    }
    std::copy_n(best_path.begin(), len, tf_res);
    return tf_select;
  }
}

template <bool Encode> static inline void process_tf_changes(int start, int end, int isTransient, int* tf_res, int LM, int tf_select, ec_ctx* coder) {
  opus_uint32 budget = coder->storage * 8;
  opus_uint32 tell = ec_tell(coder);
  int curr = 0, tf_changed = 0;
  int logp = isTransient ? 2 : 4;
  const int tf_select_rsv = LM > 0 && tell + logp + 1 <= budget;
  budget -= tf_select_rsv;
  for (int i = start; i < end; ++i) {
    if (tell + logp <= budget) {
      curr ^= ec_code<ec_enc_bit_logp, ec_dec_bit_logp>(coder, Encode, Encode ? tf_res[i] ^ curr : 0, logp);
      tell = ec_tell(coder);
      tf_changed |= curr;
    }
    tf_res[i] = curr;
    logp = isTransient ? 4 : 5;
  }
  if (tf_select_rsv && tf_select_table[LM][4 * isTransient + 0 + tf_changed] != tf_select_table[LM][4 * isTransient + 2 + tf_changed]) {
    tf_select = ec_code<ec_enc_bit_logp, ec_dec_bit_logp>(coder, Encode, tf_select, 1U);
  } else {
    tf_select = 0;
  }
  for (int i = start; i < end; ++i) {
    tf_res[i] = tf_select_table[LM][4 * isTransient + 2 * tf_select + tf_res[i]];
  }
}

static inline opus_val16 alloc_trim_analysis_value(const celt_norm* X, const celt_glog* bandLogE, int end, int LM, int C, int N0, opus_val16* stereo_saving, int intensity, opus_int32 equiv_rate, opus_val16 tf_estimate) {
  opus_val32 diff = 0;
  opus_val16 trim = (5.f);
  if (equiv_rate < 64000) {
    trim = (4.f);
  } else if (equiv_rate < 80000) {
    opus_int32 frac = (equiv_rate - 64000) >> 10;
    trim = (4.f) + (1.f / 16.f) * frac;
  }
  if (C == 2) {
    opus_val16 sum = 0, minXC;
    for (int i = 0; i < 8; i++) {
      const int band_start = eband5ms[i] << LM;
      opus_val32 partial = celt_inner_prod_c(&X[band_start], &X[N0 + band_start], (eband5ms[i + 1] - eband5ms[i]) << LM);
      sum = ((sum) + (((partial))));
    }
    sum = (((1.f / 8)) * (sum));
    sum = std::min(1.0f, std::fabs(sum));
    minXC = sum;
    for (int i = 8; i < intensity; i++) {
      const int band_start = eband5ms[i] << LM;
      opus_val32 partial = celt_inner_prod_c(&X[band_start], &X[N0 + band_start], (eband5ms[i + 1] - eband5ms[i]) << LM);
      minXC = std::min(minXC, std::fabs(partial));
    }
    const opus_val16 logXC = (static_cast<float>(1.442695040888963387 * std::log((1.001f) - (static_cast<opus_val32>(sum) * static_cast<opus_val32>(sum)))));
    const opus_val16 min_logXC =
        static_cast<float>(1.442695040888963387 * std::log((1.001f) - (static_cast<opus_val32>(minXC) * static_cast<opus_val32>(minXC))));
    const opus_val16 logXC2 = std::max(.5f * logXC, min_logXC);
    trim += std::max(-4.f, .75f * logXC);
    *stereo_saving = std::min(*stereo_saving + .25f, -.5f * logXC2);
  }
  for (int c = 0; c < C; ++c) {
    const int band_offset = c * celt_default_nb_ebands;
    int weight = 2 - end;
    for (int i = 0; i < end - 1; i++, weight += 2) {
      diff += (bandLogE[band_offset + i]) * static_cast<opus_int32>(weight);
    }
  }
  diff /= C * (end - 1);
  const opus_val16 trim_adjust = (diff + (1.f)) / 6;
  trim -= std::max(-(2.f), std::min(2.f, trim_adjust));
  trim -= 2.f * tf_estimate;
  if (equiv_rate >= 64000) {
    trim += (1.f);
  }
  return trim;
}

static int stereo_analysis_tf(const celt_norm* X, int LM, int N0, int intensity, int transient, const int* tf_res) {
  const int bands = std::min(celt_stereo_analysis_bands, intensity);
  if (bands == 0)
    return 0;
  opus_val32 sumLR = 1e-15f, sumMS = 1e-15f;
  std::array<celt_norm, celt_max_band_samples> left, right;
  for (int i = 0; i < bands; ++i) {
    const int begin = eband5ms[i] << LM;
    const int N = (eband5ms[i + 1] - eband5ms[i]) << LM;
    copy_n_items(X + begin, static_cast<std::size_t>(N), left.data());
    copy_n_items(X + N0 + begin, static_cast<std::size_t>(N), right.data());
    int B = transient ? 1 << LM : 1;
    int N_B = N / B;
    const int recombine = std::max(0, tf_res[i]);
    for (int k = 0; k < recombine; ++k) {
      haar1(left.data(), N >> k, 1 << k);
      haar1(right.data(), N >> k, 1 << k);
    }
    B >>= recombine;
    N_B <<= recombine;
    for (int tf_change = tf_res[i]; (N_B & 1) == 0 && tf_change < 0; ++tf_change) {
      haar1(left.data(), N_B, B);
      haar1(right.data(), N_B, B);
      B <<= 1;
      N_B >>= 1;
    }
    for (int j = 0; j < N; ++j) {
      sumLR += std::fabs(left[j]) + std::fabs(right[j]);
      sumMS += std::fabs(left[j] + right[j]) + std::fabs(left[j] - right[j]);
    }
  }
  sumMS *= .707107f;
  const int thetas = bands - (LM <= 1 ? std::min(8, bands) : 0);
  const int band_width = eband5ms[bands] << (LM + 1);
  return (band_width + thetas) * sumMS > band_width * sumLR;
}

struct stereo_tf_basis_choice {
  std::uint64_t key = std::numeric_limits<std::uint64_t>::max();
  int choice = 0;
};

static int stereo_analysis_tf(const celt_norm* X, int LM, int N0, int intensity, int transient, const int* tf_res,
                              stereo_tf_basis_choice& cached) {
  constexpr unsigned level_bits = std::bit_width(static_cast<unsigned>(2 * celt_max_lm));
  static_assert(celt_stereo_analysis_bands * level_bits < std::numeric_limits<std::uint64_t>::digits);
  static_assert([] {
    for (const auto& row : tf_select_table)
      for (auto level : row)
        if (level < -celt_max_lm || level > celt_max_lm)
          return false;
    return true;
  }());
  std::uint64_t key = 0;
  const int bands = std::min(celt_stereo_analysis_bands, intensity);
  for (int i = 0; i < bands; ++i)
    key = (key << level_bits) | static_cast<std::uint64_t>(tf_res[i] + celt_max_lm);
  if (cached.key != key) {
    cached.choice = stereo_analysis_tf(X, LM, N0, intensity, transient, tf_res);
    cached.key = key;
  }
  return cached.choice;
}

static celt_glog median_of_5(const celt_glog* x) {
  auto t0 = std::min(x[0], x[1]);
  auto t1 = std::max(x[0], x[1]);
  auto t3 = std::min(x[3], x[4]);
  auto t4 = std::max(x[3], x[4]);
  if (t0 > t3) {
    t3 = t0;
    std::swap(t1, t4);
  }
  if (x[2] > t1) {
    return t1 < t3 ? std::min(x[2], t3) : std::min(t4, t1);
  }
  return x[2] < t3 ? std::min(t1, t3) : std::min(x[2], t4);
}

static celt_glog median_of_3(const celt_glog* x) {
  const auto low = std::min(x[0], x[1]);
  const auto high = std::max(x[0], x[1]);
  return high < x[2] ? high : (low < x[2] ? x[2] : low);
}

static constexpr std::array<std::array<float, celt_default_nb_ebands>, celt_default_nb_ebands> celt_roex_demand_weights{{{{1.f, 0.091578194f, 0.0030191637f, 7.9874761e-05f, 1.913098e-06f, 4.3284226e-08f, 9.4378364e-10f, 2.005176e-11f, 5.9986795e-14f, 2.4722946e-17f, 9.8366242e-21f, 3.8174386e-24f, 2.8225693e-29f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f}},
                                                                                                                         {{0.091578194f, 1.f, 0.091578194f, 0.0030191637f, 7.9874761e-05f, 1.913098e-06f, 4.3284226e-08f, 9.4378364e-10f, 2.9008631e-12f, 1.2242618e-15f, 4.9493902e-19f, 1.9429457e-22f, 1.4542497e-27f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f}},
                                                                                                                         {{0.0030191637f, 0.091578194f, 1.f, 0.091578194f, 0.0030191637f, 7.9874761e-05f, 1.913098e-06f, 4.3284226e-08f, 1.379454e-10f, 5.9986795e-14f, 2.4722946e-17f, 9.8366242e-21f, 7.4659086e-26f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f}},
                                                                                                                         {{7.9874761e-05f, 0.0030191637f, 0.091578194f, 1.f, 0.091578194f, 0.0030191637f, 7.9874761e-05f, 1.913098e-06f, 6.4157766e-09f, 2.9008631e-12f, 1.2242618e-15f, 4.9493902e-19f, 3.8174386e-24f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f}},
                                                                                                                         {{1.913098e-06f, 7.9874761e-05f, 0.0030191637f, 0.091578194f, 1.f, 0.091578194f, 0.0030191637f, 7.9874761e-05f, 2.8936962e-07f, 1.379454e-10f, 5.9986795e-14f, 2.4722946e-17f, 1.9429457e-22f, 2.8225693e-29f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f}},
                                                                                                                         {{4.3284226e-08f, 1.913098e-06f, 7.9874761e-05f, 0.0030191637f, 0.091578194f, 1.f, 0.091578194f, 0.0030191637f, 1.2472931e-05f, 6.4157766e-09f, 2.9008631e-12f, 1.2242618e-15f, 9.8366242e-21f, 1.4542497e-27f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f}},
                                                                                                                         {{9.4378364e-10f, 4.3284226e-08f, 1.913098e-06f, 7.9874761e-05f, 0.0030191637f, 0.091578194f, 1.f, 0.091578194f, 0.00049939923f, 2.8936962e-07f, 1.379454e-10f, 5.9986795e-14f, 4.9493902e-19f, 7.4659086e-26f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f}},
                                                                                                                         {{2.005176e-11f, 9.4378364e-10f, 4.3284226e-08f, 1.913098e-06f, 7.9874761e-05f, 0.0030191637f, 0.091578194f, 1.f, 0.017351265f, 1.2472931e-05f, 6.4157766e-09f, 2.9008631e-12f, 2.4722946e-17f, 3.8174386e-24f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f}},
                                                                                                                         {{7.4518879e-07f, 4.8944371e-06f, 3.1644612e-05f, 0.00020042041f, 0.001234098f, 0.0072950557f, 0.040427682f, 0.19914827f, 1.f, 0.091578194f, 0.0030191637f, 7.9874761e-05f, 2.8936962e-07f, 1.379454e-10f, 5.9986795e-14f, 3.5015095e-18f, 2.7251089e-23f, 2.8225693e-29f, 0.f, 0.f, 0.f}},
                                                                                                                         {{1.6681633e-08f, 1.1205593e-07f, 7.4518879e-07f, 4.8944371e-06f, 3.1644612e-05f, 0.00020042041f, 0.001234098f, 0.0072950557f, 0.091578194f, 1.f, 0.091578194f, 0.0030191637f, 1.2472931e-05f, 6.4157766e-09f, 2.9008631e-12f, 1.7418252e-16f, 1.3834479e-21f, 1.4542497e-27f, 0.f, 0.f, 0.f}},
                                                                                                                         {{3.6108654e-10f, 2.4628511e-09f, 1.6681633e-08f, 1.1205593e-07f, 7.4518879e-07f, 4.8944371e-06f, 3.1644612e-05f, 0.00020042041f, 0.0030191637f, 0.091578194f, 1.f, 0.091578194f, 0.00049939923f, 2.8936962e-07f, 1.379454e-10f, 8.5822345e-15f, 6.983304e-20f, 7.4659086e-26f, 0.f, 0.f, 0.f}},
                                                                                                                         {{7.6309969e-12f, 5.2626807e-11f, 3.6108654e-10f, 2.4628511e-09f, 1.6681633e-08f, 1.1205593e-07f, 7.4518879e-07f, 4.8944371e-06f, 7.9874761e-05f, 0.0030191637f, 0.091578194f, 1.f, 0.017351265f, 1.2472931e-05f, 6.4157766e-09f, 4.1791746e-13f, 3.5015095e-18f, 3.8174386e-24f, 0.f, 0.f, 0.f}},
                                                                                                                         {{4.6453484e-07f, 1.1944806e-06f, 3.0613957e-06f, 7.8173888e-06f, 1.9878907e-05f, 5.0309818e-05f, 0.00012662617f, 0.00031666917f, 0.001234098f, 0.0072950557f, 0.040427682f, 0.19914827f, 1.f, 0.091578194f, 0.0030191637f, 3.1644612e-05f, 1.1205593e-07f, 1.379454e-10f, 8.5822345e-15f, 3.6896466e-21f, 1.0529901e-29f}},
                                                                                                                         {{1.0347875e-08f, 2.6878287e-08f, 6.966449e-08f, 1.8013027e-07f, 4.6453484e-07f, 1.1944806e-06f, 3.0613957e-06f, 7.8173888e-06f, 3.1644612e-05f, 0.00020042041f, 0.001234098f, 0.0072950557f, 0.091578194f, 1.f, 0.091578194f, 0.001234098f, 4.8944371e-06f, 6.4157766e-09f, 4.1791746e-13f, 1.8595189e-19f, 5.4297349e-28f}},
                                                                                                                         {{2.2322179e-10f, 5.8388239e-10f, 1.5249154e-09f, 3.9759601e-09f, 1.0347875e-08f, 2.6878287e-08f, 6.966449e-08f, 1.8013027e-07f, 7.4518879e-07f, 4.8944371e-06f, 3.1644612e-05f, 0.00020042041f, 0.0030191637f, 0.091578194f, 1.f, 0.040427682f, 0.00020042041f, 2.8936962e-07f, 2.005176e-11f, 9.3065766e-18f, 2.7901504e-26f}},
                                                                                                                         {{3.1506797e-08f, 5.9449147e-08f, 1.1205593e-07f, 2.1097998e-07f, 3.9676278e-07f, 7.4518879e-07f, 1.3976729e-06f, 2.6175915e-06f, 6.6884302e-06f, 2.3214221e-05f, 7.9874761e-05f, 0.00027193951f, 0.0016649118f, 0.017351265f, 0.1545873f, 1.f, 0.091578194f, 0.0016649118f, 3.5800803e-06f, 2.6204686e-10f, 6.3930152e-16f}},
                                                                                                                         {{6.852672e-10f, 1.2995941e-09f, 2.4628511e-09f, 4.6637295e-09f, 8.8241703e-09f, 1.6681633e-08f, 3.1506797e-08f, 5.9449147e-08f, 1.537802e-07f, 5.4383908e-07f, 1.913098e-06f, 6.6884302e-06f, 4.3112099e-05f, 0.00049939923f, 0.0054449332f, 0.091578194f, 1.f, 0.053286854f, 0.0001475966f, 1.2134017e-08f, 3.1384881e-14f}},
                                                                                                                         {{8.1484765e-09f, 1.3139301e-08f, 2.1176236e-08f, 3.4111096e-08f, 5.4916403e-08f, 8.8360111e-08f, 1.4208413e-07f, 2.2832656e-07f, 4.6453484e-07f, 1.1944806e-06f, 3.0613957e-06f, 7.8173888e-06f, 3.1644612e-05f, 0.00020042041f, 0.001234098f, 0.011275794f, 0.13588823f, 1.f, 0.040427682f, 5.0309818e-05f, 3.9759601e-09f}},
                                                                                                                         {{3.3885113e-07f, 4.6453484e-07f, 6.3662933e-07f, 8.7218527e-07f, 1.1944806e-06f, 1.635279e-06f, 2.2379008e-06f, 3.0613957e-06f, 4.8944371e-06f, 9.1358509e-06f, 1.7020547e-05f, 3.1644612e-05f, 7.9874761e-05f, 0.00027193951f, 0.00091374555f, 0.0040575237f, 0.023062516f, 0.1545873f, 1.f, 0.040427682f, 0.0001086159f}},
                                                                                                                         {{3.9735916e-06f, 4.8944371e-06f, 6.0275177e-06f, 7.4214381e-06f, 9.1358509e-06f, 1.1243945e-05f, 1.3835488e-05f, 1.7020547e-05f, 2.3214221e-05f, 3.5082795e-05f, 5.296504e-05f, 7.9874761e-05f, 0.0001475966f, 0.00033314257f, 0.00074740508f, 0.002031425f, 0.006618568f, 0.025343254f, 0.1545873f, 1.f, 0.063937533f}},
                                                                                                                         {{1.7561926e-06f, 2.0839623e-06f, 2.47262e-06f, 2.9334155e-06f, 3.4796641e-06f, 4.1271234e-06f, 4.8944371e-06f, 5.8036601e-06f, 7.4919139e-06f, 1.0525395e-05f, 1.4778651e-05f, 2.073813e-05f, 3.4431171e-05f, 6.7527225e-05f, 0.00013203285f, 0.00030379339f, 0.00081893274f, 0.0025680898f, 0.012688205f, 0.12215882f, 1.f}}}};

static celt_glog celt_roex_demand_reduction(int start, int end, int band, const celt_ener* source_energy) {
  double excitation = 0.;
  for (int source = start; source < end; ++source) {
    const double amplitude = source_energy[source];
    if (!(amplitude > 0.) || !std::isfinite(amplitude)) {
      return 0.f;
    }
    excitation += celt_roex_demand_weights[band][source] * (amplitude * amplitude);
  }
  const double amplitude = source_energy[band];
  return static_cast<celt_glog>(.5 * std::log2(excitation / (amplitude * amplitude)));
}

#if defined(_MSC_VER)
#define OPUSCPP_COLD_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define OPUSCPP_COLD_NOINLINE __attribute__((noinline))
#else
#define OPUSCPP_COLD_NOINLINE
#endif

struct IntraAdjPairInput {
  int r_start;
  int N;
  int analyzed_intensity;
  bool shared_stereo;
  const celt_ener* bandE;
  const celt_norm* X;
};

static void quant_coarse_energy_rd(int start, int end, const celt_glog* eBands, celt_glog* oldEBands, opus_uint32 budget, celt_glog* error, ec_enc* enc, int C, int LM, int nbAvailableBytes, int force_intra, opus_val32* delayedIntra, int two_pass, int loss_rate, const bool* empty_channel, const int* fine_quant, std::span<std::byte, 1275> intra_bytes, bool allow_coarse_rd, const IntraAdjPairInput* adj_pair = nullptr);

static inline celt_glog dynalloc_analysis(const CeltEncoderInternal* st, const celt_glog* bandLogE, celt_glog* bandLogE2, const celt_glog* oldBandE, int* offsets, int isTransient, int LM, int effectiveBytes, opus_int32* tot_boost_, const celt_ener* source_energy = nullptr, bool common_follower_source = false, const celt_norm* shapes = nullptr) {
  constexpr int nbEBands = celt_default_nb_ebands;
  const int start = st->start;
  const int end = st->end;
  const int C = st->stream_channels;
  int i, c;
  opus_int32 tot_boost = 0;
  std::array<celt_glog, celt_max_channels * celt_default_nb_ebands> follower;
  std::array<celt_glog, celt_default_nb_ebands> noise_floor;
  zero_n_items(offsets, static_cast<std::size_t>(nbEBands));
  celt_glog maxDepth = -(31.9f);
  const bool analyze_followers = effectiveBytes >= (30 + 5 * LM) || st->lowrate_refinement;
  for (i = 0; i < end; i++) {
    noise_floor[i] = celt_noise_floor_base[i] + (9 - st->lsb_depth);
    maxDepth = std::max(maxDepth, bandLogE[i] - noise_floor[i]);
  }
  for (i = 0; C == 2 && !common_follower_source && i < end; i++) {
    maxDepth = std::max(maxDepth, bandLogE[nbEBands + i] - noise_floor[i]);
  }
  if (analyze_followers) {
    for (c = 0; c < C; ++c) {
      if (c == 1 && common_follower_source) {
        copy_n_items(follower.data(), static_cast<std::size_t>(end), follower.data() + nbEBands);
        continue;
      }
      int last = 0;
      celt_glog offset, tmp;
      celt_glog* f;
      auto* bandLogE3 = &bandLogE2[c * nbEBands];
      if (LM == 0) {
        for (i = 0; i < std::min(8, end); i++) {
          bandLogE3[i] = std::max(bandLogE2[c * nbEBands + i], oldBandE[c * nbEBands + i]);
        }
      }
      f = follower.data() + c * nbEBands;
      f[0] = bandLogE3[0];
      for (i = 1; i < end; i++) {
        if (bandLogE3[i] > bandLogE3[i - 1] + (.5f)) {
          last = i;
        }
        f[i] = std::min(f[i - 1] + 1.5f, bandLogE3[i]);
      }
      for (i = last - 1; i >= 0; i--) {
        f[i] = std::min(f[i], std::min(f[i + 1] + (2.f), bandLogE3[i]));
      }
      offset = (1.f);
      for (i = 2; i < end - 2; i++) {
        f[i] = std::max(f[i], median_of_5(&bandLogE3[i - 2]) - offset);
      }
      tmp = median_of_3(&bandLogE3[0]) - offset;
      f[0] = std::max(f[0], tmp);
      f[1] = std::max(f[1], tmp);
      tmp = median_of_3(&bandLogE3[end - 3]) - offset;
      f[end - 2] = std::max(f[end - 2], tmp);
      f[end - 1] = std::max(f[end - 1], tmp);
      for (i = 0; i < end; i++) {
        f[i] = std::max(f[i], noise_floor[i]);
      }
    }
    const bool constrained_steady = (!st->vbr || st->constrained_vbr) && !isTransient;
    const bool stereo_low_boost = st->channels == 2 && st->bitrate >= 40000 && st->constrained_vbr && !isTransient && effectiveBytes > 60;
    const int low_boost_end = stereo_low_boost ? 4 : effectiveBytes > 320 ? 1
                                                                          : 0;
    const auto low_boost = stereo_low_boost ? std::min<celt_glog>(4.f, 2e-2f * (effectiveBytes - 60)) : std::min<celt_glog>(1.5f, 1e-3f * (effectiveBytes - 320));
    const celt_glog boost_rounding = C == 2 && start == 0 ? .5f : 0.f;
    for (i = start; i < end; i++) {
      if (C == 2) {
        follower[nbEBands + i] = ((follower[nbEBands + i]) > (follower[i] - (4.f)) ? (follower[nbEBands + i]) : (follower[i] - (4.f)));
        follower[i] = ((follower[i]) > (follower[nbEBands + i] - (4.f)) ? (follower[i]) : (follower[nbEBands + i] - (4.f)));
        const celt_glog left_demand = std::max(0.f, bandLogE[i] - follower[i]);
        const celt_glog right_demand = std::max(0.f, bandLogE[nbEBands + i] - follower[nbEBands + i]);
        follower[i] = .5f * (left_demand + right_demand);
      } else {
        follower[i] = std::max(0.f, bandLogE[i] - follower[i]);
      }
      if (constrained_steady) {
        if (i >= 12) {
          follower[i] *= .25f;
        } else if (i >= 8) {
          follower[i] *= .5f;
        }
      } else if (i < 8) {
        follower[i] *= 2;
      } else if (i >= 12) {
        follower[i] *= .5f;
      }
      if (i < low_boost_end)
        follower[i] += low_boost;
      if (C == 1) {
        if (source_energy != nullptr)
          follower[i] = std::max(0.f, follower[i] - celt_roex_demand_reduction(start, end, i, source_energy));
        if (st->channels == 1 && i > start && i + 1 < end) {
          const int left_center = eband5ms[i - 1] + eband5ms[i];
          const int center = eband5ms[i] + eband5ms[i + 1];
          const int right_center = eband5ms[i + 1] + eband5ms[i + 2];
          const celt_glog bracket =
              ((right_center - center) * bandLogE[i - 1] + (center - left_center) * bandLogE[i + 1]) /
              (right_center - left_center);
          follower[i] = std::max(follower[i], std::max(0.f, bandLogE[i] - bracket));
        }
      }
      follower[i] = std::min(follower[i], 4.0f);
      const int width = C * (eband5ms[i + 1] - eband5ms[i]) << LM;
      const int quanta = std::min(width << 3, std::max(6 << 3, width));
      const int boost = width < 6 ? static_cast<int>(follower[i] + boost_rounding) : width > 48 ? static_cast<int>(follower[i] * 8 + boost_rounding)
                                                                                                : static_cast<int>(follower[i] * width / 6 + boost_rounding);
      if ((!st->vbr || (st->constrained_vbr && !isTransient)) && (tot_boost + boost * quanta) >> 3 >> 3 > 2 * effectiveBytes / 3) {
        offsets[i] = std::max(0, ((2 * effectiveBytes / 3) << 3 << 3) - tot_boost) / quanta;
        tot_boost += offsets[i] * quanta;
        break;
      }
      offsets[i] = boost;
      tot_boost += boost * quanta;
    }
  }
  if (C == 2 && start == 0 && source_energy != nullptr && effectiveBytes * 8 < (eband5ms[end] << LM) && st->prefilter_gain > .6f && (!st->vbr || st->vbr_count >= 20) && !isTransient && shapes != nullptr && tot_boost > 0) {
    const auto quantum = [&](int band) {
      const int width = C * (eband5ms[band + 1] - eband5ms[band]) << LM;
      return std::min(width << 3, std::max(6 << 3, width));
    };
    const auto power = [&](int band) {
      const auto left = source_energy[band], right = source_energy[nbEBands + band];
      return std::min(left * left, right * right);
    };
    std::array<float, celt_default_nb_ebands> peaks;
    peaks.fill(-1.f);
    const auto peak = [&](int band) {
      if (peaks[band] < 0.f) {
        const int start_bin = eband5ms[band] << LM;
        const int end_bin = eband5ms[band + 1] << LM;
        const int stride = celt_short_mdct_size << LM;
        float left = 0.f, right = 0.f;
        for (int bin = start_bin; bin < end_bin; ++bin) {
          left = std::max(left, std::abs(shapes[bin]));
          right = std::max(right, std::abs(shapes[bin + stride]));
        }
        const auto weaker = std::min(left, right);
        peaks[band] = weaker * weaker;
      }
      return peaks[band];
    };
    const auto demand = [&](int band) {
      const auto local = power(band);
      const auto leak = .20f * (band > start ? power(band - 1) : 0.f) +
                        .08f * (band + 1 < end ? power(band + 1) : 0.f);
      return peak(band) * std::max(0.f, local - leak) / (1 + offsets[band]);
    };
    int take = -1, give = -1;
    float improvement = 0.f;
    for (int b = start + 1; b < end; ++b) {
      if (offsets[b] <= 0 || offsets[b - 1] <= 1 || quantum(b) != quantum(b - 1))
        continue;
      const auto receive = demand(b), donate = demand(b - 1);
      const auto change = receive - 2.f * donate;
      if (change > improvement) {
        take = b - 1;
        give = b;
        improvement = change;
      }
    }
    if (give >= 0) {
      --offsets[take];
      ++offsets[give];
    }
  }
  *tot_boost_ = tot_boost;
  return maxDepth;
}

static int tone_lpc(const opus_val16* x, int len, int delay, opus_val32* lpc) {
  opus_val32 r00 = 0, r01 = 0, r11 = 0, r02 = 0, r12 = 0, r22 = 0;
  if (len <= 2 * delay) {
    return 1;
  }
  for (int i = 0; i < len - 2 * delay; i++) {
    r00 += (static_cast<opus_val32>(x[i]) * static_cast<opus_val32>(x[i]));
    r01 += (static_cast<opus_val32>(x[i]) * static_cast<opus_val32>(x[i + delay]));
    r02 += (static_cast<opus_val32>(x[i]) * static_cast<opus_val32>(x[i + 2 * delay]));
  }
  opus_val32 edge11 = 0, edge22 = 0, edge12 = 0;
  for (int i = 0; i < delay; i++) {
    const opus_val32 early0 = x[i], early1 = x[i + delay];
    const opus_val32 late0 = x[len + i - 2 * delay], late1 = x[len + i - delay];
    edge11 += late0 * late0 - early0 * early0;
    edge22 += late1 * late1 - early1 * early1;
    edge12 += late0 * late1 - early0 * early1;
  }
  r11 = r00 + edge11;
  r22 = r11 + edge22;
  r12 = r01 + edge12;
  r00 += r22;
  r01 += r12;
  r11 *= 2;
  r02 *= 2;
  r12 = r01;
  const opus_val32 den = r00 * r11 - r01 * r01;
  if (den < .001f * r00 * r11) {
    return 1;
  }
  const opus_val32 num1 = r02 * r11 - r01 * r12;
  if (num1 >= den) {
    lpc[1] = (1.f);
  } else if (num1 <= -den)
    lpc[1] = -(1.f);
  else
    lpc[1] = (static_cast<float>(num1) / (den));
  const opus_val32 num0 = r00 * r12 - r02 * r01;
  if ((.5f * (num0)) >= den) {
    lpc[0] = (1.999999f);
  } else if ((.5f * (num0)) <= -den)
    lpc[0] = -(1.999999f);
  else
    lpc[0] = (static_cast<float>(num0) / (den));
  return 0;
}

static inline opus_val16 tone_detect(const celt_sig* x, int N, opus_val32* toneishness, opus_int32 Fs) {
  int delay = 1;
  std::array<opus_val32, 2> lpc;
  int fail = tone_lpc(x, N, delay, lpc.data());
  for (; delay <= Fs / 3000 && (fail || (lpc[0] > (1.f) && lpc[1] < 0));) {
    delay *= 2;
    fail = tone_lpc(x, N, delay, lpc.data());
  }
  if (!fail && ((lpc[0]) * (lpc[0])) + (((3.999999)) * (lpc[1])) < 0) {
    *toneishness = -lpc[1];
    return acos(.5f * lpc[0]) / delay;
  }
  *toneishness = 0;
  return -1;
}

static void prepare_pitch_window_power(const opus_val16* x, int len, opus_val32 value, pitch_window_power& power) {
  constexpr int period = celt_max_pitch_period / 2;
  power.lookup[0] = value;
  for (int i = 1; i <= period; ++i) {
    value = value + (static_cast<opus_val32>(x[-i]) * static_cast<opus_val32>(x[-i])) -
            (static_cast<opus_val32>(x[len - i]) * static_cast<opus_val32>(x[len - i]));
    power.lookup[i] = std::max(0.f, value);
  }
  power.terminal = value;
}

template <bool SharedPower>
static void find_best_pitch_impl(const opus_val32* xcorr, const opus_val16* y, int len, int max_pitch, int* best_pitch, const pitch_window_power* power, std::span<const std::pair<int, int>> intervals = {}) {
  opus_val32 Syy = 1;
  opus_val16 best_num0 = -1, best_num1 = -1;
  opus_val32 best_den0 = 0, best_den1 = 0;
  int best_pitch0 = 0, best_pitch1 = 1;
  if constexpr (!SharedPower) {
    for (int j = 0; j < len; j++) {
      Syy = ((Syy) + (((static_cast<opus_val32>(y[j]) * static_cast<opus_val32>(y[j])))));
    }
  }
  const int interval_count = SharedPower ? static_cast<int>(intervals.size()) : 1;
  for (int range = 0; range < interval_count; ++range) {
    const int begin = SharedPower ? intervals[range].first : 0;
    const int end = SharedPower ? intervals[range].second : max_pitch;
    for (int i = begin; i < end; ++i) {
      if (xcorr[i] > 0) {
        if constexpr (SharedPower)
          Syy = 1.f + power->lookup[celt_max_pitch_period / 2 - i];
        opus_val32 xcorr16 = ((xcorr[i]));
        xcorr16 *= 1e-12f;
        const opus_val16 num = ((xcorr16) * (xcorr16));
        if (((num)*best_den1) > (best_num1 * Syy)) {
          if (((num)*best_den0) > (best_num0 * Syy)) {
            best_num1 = best_num0;
            best_den1 = best_den0;
            best_pitch1 = best_pitch0;
            best_num0 = num;
            best_den0 = Syy;
            best_pitch0 = i;
          } else {
            best_num1 = num;
            best_den1 = Syy;
            best_pitch1 = i;
          }
        }
      }
      if constexpr (!SharedPower) {
        Syy += ((static_cast<opus_val32>(y[i + len]) * static_cast<opus_val32>(y[i + len]))) -
               ((static_cast<opus_val32>(y[i]) * static_cast<opus_val32>(y[i])));
        Syy = std::max(1.f, Syy);
      }
    }
  }
  best_pitch[0] = best_pitch0;
  best_pitch[1] = best_pitch1;
}

static void find_best_pitch(const opus_val32* xcorr, const opus_val16* y, int len, int max_pitch, int* best_pitch) {
  find_best_pitch_impl<false>(xcorr, y, len, max_pitch, best_pitch, nullptr);
}

static void celt_pitch_xcorr_c(const opus_val16* x, const opus_val16* y, opus_val32* xcorr, int len, int max_pitch) {
  int i;
  for (i = 0; i < max_pitch - 3; i += 4) {
    std::array<opus_val32, 4> sum{};
    xcorr_kernel_c(x, y + i, sum, len);
    xcorr[i] = sum[0];
    xcorr[i + 1] = sum[1];
    xcorr[i + 2] = sum[2];
    xcorr[i + 3] = sum[3];
  }
  for (; i < max_pitch; i++) {
    opus_val32 sum = celt_inner_prod_c(x, y + i, len);
    xcorr[i] = sum;
  }
}

static inline void celt_pitch_xcorr(const opus_val16* x, const opus_val16* y, opus_val32* xcorr, int len, int max_pitch) {
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
  constexpr int minimum_vector_lags = 5;
  if (len > 0 && max_pitch >= minimum_vector_lags &&
      (x == y || opuscpp_simd::finite_samples(x, len)) &&
      opuscpp_simd::finite_samples(y, len + max_pitch - 1)) {
    int i = 0;
    for (; i < max_pitch - 7; i += 8)
      opuscpp_simd::pitch_xcorr<>(x, y + i, xcorr + i, len);
    if (max_pitch - i >= minimum_vector_lags) {
      opuscpp_simd::pitch_xcorr<true>(x, y + i, xcorr + i, len, max_pitch - i);
      return;
    }
    if (i < max_pitch)
      celt_pitch_xcorr_c(x, y + i, xcorr + i, len, max_pitch - i);
    return;
  }
#endif
  celt_pitch_xcorr_c(x, y, xcorr, len, max_pitch);
}

static bool pitch_coarse_fft480(std::span<const opus_val16, 240> x, std::span<const opus_val16, 484> y,
                                std::span<opus_val32, celt_max_pitch_period / 2> correlation);

static int pitch_parabolic_offset(const opus_val32 a, const opus_val32 b, const opus_val32 c) {
  if ((c - a) > (((.7f)) * (b - a)))
    return 1;
  if ((a - c) > (((.7f)) * (b - c)))
    return -1;
  return 0;
}

static int pitch_search(const opus_val16* y, int current_offset, int len, int max_pitch, pitch_window_power* power = nullptr, pitch_fine_correlations* fine = nullptr) {
  const auto* x_lp = y + current_offset;
  const int coarse_offset = current_offset >> 1;
  const int coarse_length = len >> 2;
  const int coarse_count = max_pitch >> 2;
  const int packed_count = std::max(coarse_offset + coarse_length, (len + max_pitch) >> 2);
  std::array<opus_val16, celt_max_pitch_period / 2> coarse;
  for (int j = 0; j < packed_count; ++j)
    coarse[j] = y[2 * j];
  const auto* x_coarse = coarse.data() + coarse_offset;
  std::array<int, 2> best_pitch;
  std::array<opus_val32, celt_max_pitch_period / 2> xcorr;
  if (len != 960 || max_pitch != 979 ||
      !pitch_coarse_fft480(std::span<const opus_val16, 240>{x_coarse, 240}, std::span<const opus_val16, 484>{coarse.data(), 484}, xcorr))
    celt_pitch_xcorr(x_coarse, coarse.data(), xcorr.data(), coarse_length, coarse_count);
  find_best_pitch(xcorr.data(), coarse.data(), coarse_length, coarse_count, best_pitch.data());
  const int fine_count = max_pitch >> 1;
  std::fill_n(xcorr.begin(), fine_count, 0.0f);
  std::array<std::pair<int, int>, 2> fine_intervals;
  for (int candidate = 0; candidate < 2; ++candidate) {
    const int center = 2 * best_pitch[candidate];
    fine_intervals[candidate] = {std::max(0, center - 2), std::min(fine_count, center + 3)};
  }
  if (fine_intervals[1].first < fine_intervals[0].first)
    std::swap(fine_intervals[0], fine_intervals[1]);
  if (fine_intervals[1].first <= fine_intervals[0].second) {
    fine_intervals[0].second = std::max(fine_intervals[0].second, fine_intervals[1].second);
    fine_intervals[1] = {0, 0};
  }
  if (fine != nullptr) {
    fine->intervals = fine_intervals;
    const int count = fine_intervals[0].second - fine_intervals[0].first + fine_intervals[1].second - fine_intervals[1].first;
    fine->active = FLT_EVAL_METHOD == 0 && std::numeric_limits<float>::is_iec559 && std::numeric_limits<float>::digits == 24 &&
                   len > 0 && len <= celt_max_frame_samples && current_offset == celt_max_pitch_period / 2 &&
                   count >= 0 && count <= static_cast<int>(fine->raw.size());
  }
  int raw_offset = 0;
  for (const auto [begin, end] : fine_intervals) {
    if (begin >= end)
      continue;
    celt_pitch_xcorr(x_lp, y + begin, xcorr.data() + begin, len >> 1, end - begin);
    for (int i = begin; i < end; ++i) {
      if (fine != nullptr && fine->active) {
        fine->raw[raw_offset++] = xcorr[i];
        if ((std::bit_cast<opus_uint32>(xcorr[i]) & 0x7f800000U) == 0x7f800000U)
          fine->active = false;
      }
      xcorr[i] = std::max(-1.f, xcorr[i]);
    }
  }
  if (power != nullptr)
    power->active = false;
  if (power != nullptr && FLT_EVAL_METHOD == 0 && std::numeric_limits<float>::is_iec559 && std::numeric_limits<float>::digits == 24 &&
      len > 0 && len <= celt_max_frame_samples && (max_pitch >> 1) <= celt_max_pitch_period / 2 &&
      current_offset == celt_max_pitch_period / 2 && std::fegetround() == FE_TONEAREST) {
    prepare_pitch_window_power(x_lp, len >> 1, celt_inner_prod_c(x_lp, x_lp, len >> 1), *power);
    power->active = true;
    find_best_pitch_impl<true>(xcorr.data(), y, len >> 1, max_pitch >> 1, best_pitch.data(), power, fine_intervals);
  } else {
    find_best_pitch(xcorr.data(), y, len >> 1, max_pitch >> 1, best_pitch.data());
  }
  int offset = 0;
  if (best_pitch[0] > 0 && best_pitch[0] < (max_pitch >> 1) - 1)
    offset = pitch_parabolic_offset(xcorr[best_pitch[0] - 1], xcorr[best_pitch[0]], xcorr[best_pitch[0] + 1]);
  return 2 * best_pitch[0] - offset;
}

struct celt_prefilter_result {
  int pitch_index{15};
  opus_val16 gain{};
};

static auto celt_encode_prefilter(CeltEncoderInternal* st, celt_sig* in, celt_sig* prefilter_mem, ec_enc* enc, int N, int nbAvailableBytes, opus_int32 total_bits, opus_int32 tell, int silence, opus_val16 tone_freq, opus_val32 toneishness, opus_val16 tf_estimate, const std::array<opus_val32, celt_max_channels>& input_abs_sum, celt_sig* prefilter_scratch) -> celt_prefilter_result {
  const int CC = st->channels;
  constexpr auto max_period = celt_max_pitch_period, min_period = celt_min_pitch_period;
  const int overlap = celt_default_overlap;
  const int can_signal = st->start == 0 && tell + 16 <= total_bits;
  const int enabled = nbAvailableBytes > 12 * st->stream_channels && can_signal && !silence && !st->prediction_disabled;
  const std::array<celt_sig*, celt_max_channels> pre{prefilter_scratch, prefilter_scratch + N + max_period};
  std::array<celt_sig*, celt_max_channels> history, samples;
  for (int c = 0; c < CC; ++c) {
    history[c] = prefilter_mem + c * max_period;
    samples[c] = in + c * (N + overlap) + overlap;
  }
  int pitch_index = 15, pf_on = 0, qg = 0;
  opus_val16 gain1 = 0;
  if (!(st->prefilter_gain == 0 && (!enabled || (st->complexity < 5 && toneishness <= (.99f))))) {
    if constexpr (FLT_EVAL_METHOD != 0) {
      for (int c = 0; c < CC; ++c) {
        copy_n_items(history[c], static_cast<std::size_t>(max_period), pre[c]);
        copy_n_items(samples[c], static_cast<std::size_t>(N), pre[c] + max_period);
      }
    }
    if (enabled && toneishness > (.99f)) {
      int multiple = 1;
      if ((tone_freq) >= (3.1416f)) {
        tone_freq = (3.141593f) - tone_freq;
      }
      for (; (tone_freq) >= multiple * (0.39f); ++multiple) {}
      if ((tone_freq) > (0.006148f)) {
        pitch_index = static_cast<int>(std::floor(.5 + 2.f * 3.141592653 * multiple / (tone_freq)));
      }
      gain1 = (.75f);
    } else if (enabled && st->complexity >= 5) {
      std::array<opus_val16, (celt_max_pitch_period + celt_max_frame_samples) / 2> pitch_storage;
      auto* pitch_buf = pitch_storage.data();
      pitch_downsample(FLT_EVAL_METHOD != 0 ? pre.data() : history.data(), CC, pitch_buf, (max_period + N) >> 1, samples.data(), max_period >> 1);
      pitch_window_power shared_power;
      pitch_fine_correlations fine_correlations;
      pitch_index = max_period - pitch_search(pitch_buf, max_period / 2, N, max_period - 3 * min_period, &shared_power, &fine_correlations);
      gain1 = refine_pitch(pitch_buf, N, &pitch_index, st->prefilter_period, st->prefilter_gain, shared_power, fine_correlations);
      gain1 = (((.7f)) * (gain1));
      if (st->loss_rate > 2)
        gain1 *= .5f;
      if (st->loss_rate > 4)
        gain1 *= .5f;
      if (st->loss_rate > 8)
        gain1 = 0;
    }
    pitch_index = std::min(pitch_index, max_period - 2);
    opus_val16 pf_threshold = (.2f);
    if (std::abs(pitch_index - st->prefilter_period) * 10 > pitch_index) {
      pf_threshold += (.2f);
      if (tf_estimate > (.98f))
        gain1 = 0;
    }
    if (nbAvailableBytes < 25) {
      pf_threshold += (.1f);
    }
    if (nbAvailableBytes < 35) {
      pf_threshold += (.1f);
    }
    if (st->prefilter_gain > (.4f)) {
      pf_threshold -= (.1f);
    }
    if (st->prefilter_gain > (.55f)) {
      pf_threshold -= (.1f);
    }
    pf_threshold = std::max(pf_threshold, .2f);
    if (gain1 < pf_threshold) {
      gain1 = 0;
    } else {
      if (CC != 2 && std::abs(gain1 - st->prefilter_gain) < .1f) {
        gain1 = st->prefilter_gain;
      }
      qg = static_cast<int>(std::floor(.5f + gain1 * 32 / 3)) - 1;
      qg = std::clamp(qg, 0, 7);
      gain1 = (0.09375f) * (qg + 1);
      pf_on = 1;
    }
    st->prefilter_period = std::max<opus_uint16>(st->prefilter_period, 15);
  }
  const bool filtered = !(st->prefilter_gain == 0.f && gain1 == 0.f);
  if (filtered) {
    std::array<opus_val32, celt_max_channels> output_abs_sum{};
    bool cancel_pitch = false;
    for (int c = 0; c < CC; ++c) {
      if constexpr (FLT_EVAL_METHOD == 0) {
        copy_n_items(history[c], static_cast<std::size_t>(max_period), pre[c]);
        copy_n_items(samples[c], static_cast<std::size_t>(N), pre[c] + max_period);
      }
      comb_filter(samples[c], pre[c] + max_period, st->prefilter_period, pitch_index, N, -st->prefilter_gain, -gain1, 0,
                  0, overlap);
      for (int i = 0; i < N; ++i) {
        output_abs_sum[c] += std::abs(samples[c][i]);
      }
    }
    if (CC == 2) {
      std::array<opus_val16, 2> thresh;
      thresh[0] = .25f * gain1 * input_abs_sum[0] + .01f * input_abs_sum[1];
      thresh[1] = .25f * gain1 * input_abs_sum[1] + .01f * input_abs_sum[0];
      if (output_abs_sum[0] - input_abs_sum[0] > thresh[0] || output_abs_sum[1] - input_abs_sum[1] > thresh[1]) {
        cancel_pitch = true;
      }
      if (input_abs_sum[0] - output_abs_sum[0] < thresh[0] && input_abs_sum[1] - output_abs_sum[1] < thresh[1]) {
        cancel_pitch = true;
      }
    } else if (output_abs_sum[0] > input_abs_sum[0]) {
      cancel_pitch = true;
    }
    if (cancel_pitch) {
      for (int c = 0; c < CC; ++c)
        comb_filter(samples[c], pre[c] + max_period, st->prefilter_period, pitch_index, N, -st->prefilter_gain, 0,
                    0, 0, overlap);
      gain1 = 0;
      pf_on = 0;
      qg = 0;
    }
  }
  static_assert(celt_max_frame_samples < celt_max_pitch_period);
  for (int c = 0; c < CC; ++c) {
    auto* overlap_mem = celt_storage(st) + c * overlap;
    copy_n_items(overlap_mem, static_cast<std::size_t>(overlap), samples[c] - overlap);
    copy_n_items(samples[c] + N - overlap, static_cast<std::size_t>(overlap), overlap_mem);
    move_n_items(history[c] + N, static_cast<std::size_t>(max_period - N), history[c]);
    copy_n_items(filtered ? pre[c] + max_period : samples[c], static_cast<std::size_t>(N), history[c] + max_period - N);
  }
  if (can_signal || pf_on != 0)
    ec_enc_bit_logp(enc, pf_on != 0, 1);
  if (pf_on != 0) {
    const int pitch_code = pitch_index + 1;
    const int octave = std::bit_width(static_cast<opus_uint32>(pitch_code)) - 5;
    ec_enc_uint(enc, octave, 6);
    ec_enc_bits(enc, pitch_code - (16 << octave), 4 + octave);
    ec_enc_bits(enc, qg, 3);
    ec_enc_icdf(enc, 0, shared_three_step_icdf.data(), 2);
  }
  return {pitch_index, gain1};
}

static inline int compute_vbr(opus_int32 base_target, int LM, opus_int32 bitrate, int lastCodedBands, int C, int intensity, int constrained_vbr, opus_val16 stereo_saving, int tot_boost, celt_glog maxDepth, celt_glog temporal_vbr, bool content_vbr, opus_val16 tf_estimate) {
  const int nbEBands = celt_default_nb_ebands;
  const int coded_bands = lastCodedBands ? lastCodedBands : nbEBands;
  opus_int32 target = base_target;
  int coded_bins = eband5ms[coded_bands] << LM;
  if (C == 2) {
    const int coded_stereo_bands = std::min(intensity, coded_bands);
    coded_bins += eband5ms[coded_stereo_bands] << LM;
    const int coded_stereo_dof = (eband5ms[coded_stereo_bands] << LM) - coded_stereo_bands;
    const opus_val16 max_frac = 0.8f * static_cast<opus_val32>(coded_stereo_dof) / static_cast<opus_val16>(coded_bins);
    stereo_saving = std::min(stereo_saving, 1.0f);
    const auto saving = (stereo_saving - .1f) * static_cast<opus_val32>(coded_stereo_dof << 3);
    target -= static_cast<opus_int32>(std::min(saving, max_frac * target));
  }
  target += tot_boost - (19 << LM);
  target += static_cast<opus_int32>((tf_estimate - .044f) * target);
  {
    const int bins = eband5ms[nbEBands - 2] << LM;
    opus_int32 floor_depth = static_cast<opus_int32>((C * bins << 3) * maxDepth);
    floor_depth = std::max(floor_depth, target >> 2);
    target = std::min(target, floor_depth);
  }
  if (constrained_vbr) {
    target = base_target + static_cast<opus_int32>((.67f + .07f * content_vbr) * (target - base_target));
  }
  if (tf_estimate < .2f) {
    const auto rate_margin = std::clamp<opus_int32>(96000 - bitrate, 0, 32000);
    const opus_val16 amount = .0000031f * rate_margin;
    const opus_val16 tvbr_factor = temporal_vbr * amount;
    target += static_cast<opus_int32>(tvbr_factor * target);
  }
  target = std::min(2 * base_target, target);
  return target;
}

struct celt_input_metrics {
  std::array<opus_val32, celt_max_channels> abs_sum{};
  int silence;
};

[[nodiscard]] static int celt_transient_analysis(const opus_val32* in, opus_val32* envelope, int len, int C, float* tf_estimate, int* tf_chan,
                                                 bool allow_weak_transients, bool* weak_transient, opus_val16 tone_freq, opus_val32 toneishness,
                                                 int* transient_mask = nullptr) {
  static constexpr auto inv_table = std::to_array<unsigned char>({255, 255, 156, 110, 86, 70, 59, 51, 45, 40, 37, 33, 31, 28, 26, 25,
                                                                  23, 22, 21, 20, 19, 18, 17, 16, 16, 15, 15, 14, 13, 13, 12, 12,
                                                                  12, 12, 11, 11, 11, 10, 10, 10, 9, 9, 9, 9, 9, 9, 8, 8,
                                                                  8, 8, 8, 7, 7, 7, 7, 7, 7, 6, 6, 6, 6, 6, 6, 6,
                                                                  6, 6, 6, 6, 6, 6, 6, 6, 6, 5, 5, 5, 5, 5, 5, 5,
                                                                  5, 5, 5, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                                                  4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 3, 3,
                                                                  3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 2});
  static_assert(inv_table.size() == 128);
  int is_transient;
  opus_int32 mask_metric = 0;
  const int len2 = len / 2;
  const float forward_decay = allow_weak_transients ? .03125f : .0625f;
  *weak_transient = false;
  const auto account_channel = [&](float mean, float maxE, const float* values, int stride, int c) {
    mean = std::sqrt(mean * maxE * .5f * len2);
    const opus_val32 norm = static_cast<opus_val32>(len2) / (1e-15f + mean);
    opus_int32 unmask = 0;
    for (int i = 12; i < len2 - 5; i += 4) {
      const int id = static_cast<int>(std::min(127.f, 64 * norm * (values[stride * i] + 1e-15f)));
      unmask += inv_table[id];
    }
    unmask = 64 * unmask * 4 / (6 * (len2 - 17));
    if (unmask > mask_metric) {
      *tf_chan = c;
      mask_metric = unmask;
    }
  };
  const auto highpass = [](auto& memory0, auto& memory1, auto x) {
    const auto y = memory0 + x;
    const auto previous = memory0;
    memory0 = memory0 - x + .5f * memory1;
    memory1 = x - previous;
    return y;
  };
  bool equivalent = C == 2;
  int serial_channels = C;
#if defined(OPUSCPP_SIMD_NEON) && defined(__clang__) && FLT_EVAL_METHOD == 0
  if (C == 2 && len % 4 == 0) {
    const auto signless = vdupq_n_u32(0x7fffffff);
    const auto limit = vdupq_n_u32(std::bit_cast<opus_uint32>(1e12f));
    auto diff = vdupq_n_u32(0);
    auto too_large = diff;
    for (int i = 0; i < len; i += 4) {
      const auto left = vreinterpretq_u32_f32(vld1q_f32(in + i));
      const auto right = vreinterpretq_u32_f32(vld1q_f32(in + len + i));
      diff = vorrq_u32(diff, veorq_u32(left, right));
      const auto peak = vmaxq_u32(vandq_u32(left, signless), vandq_u32(right, signless));
      too_large = vorrq_u32(too_large, vcgtq_u32(peak, limit));
    }
    if (vmaxvq_u32(diff) == 0) {
      serial_channels = 1;
      equivalent = false;
    } else if (vmaxvq_u32(too_large) == 0) {
      auto filter0 = vdup_n_f32(0.f), filter1 = filter0, mean = filter0, memory = filter0;
      for (int i = 0; i < len2; ++i) {
        auto y0 = highpass(filter0, filter1, float32x2_t{in[2 * i], in[len + 2 * i]});
        auto y1 = highpass(filter0, filter1, float32x2_t{in[2 * i + 1], in[len + 2 * i + 1]});
        if (i < 6) {
          y0 = vdup_n_f32(0.f);
          y1 = y0;
        }
        const auto energy = y0 * y0 + y1 * y1;
        mean += energy;
        memory = energy + (1.f - forward_decay) * memory;
        vst1_f32(envelope + 2 * i, forward_decay * memory);
      }
      memory = vdup_n_f32(0.f);
      auto largest = memory;
      for (int i = len2 - 1; i >= 0; --i) {
        memory = vld1_f32(envelope + 2 * i) + .875f * memory;
        const auto value = .125f * memory;
        vst1_f32(envelope + 2 * i, value);
        largest = vbsl_f32(vcgt_f32(value, largest), value, largest);
      }
      account_channel(vget_lane_f32(mean, 0), vget_lane_f32(largest, 0), envelope, 2, 0);
      account_channel(vget_lane_f32(mean, 1), vget_lane_f32(largest, 1), envelope + 1, 2, 1);
      serial_channels = 0;
    }
  }
#endif
  for (int c = 0; c < serial_channels; ++c) {
    if (c == 1 && equivalent)
      break;
    opus_val32 filter_mem0 = 0, filter_mem1 = 0;
    opus_val32 mean = 0, mem0 = 0;
    for (int i = 0; i < len2; ++i) {
      const opus_val32 x0 = in[2 * i + c * len];
      opus_val32 y0 = highpass(filter_mem0, filter_mem1, x0);
      const opus_val32 x1 = in[2 * i + 1 + c * len];
      opus_val32 y1 = highpass(filter_mem0, filter_mem1, x1);
      if (equivalent)
        equivalent = std::bit_cast<opus_uint32>(x0) == std::bit_cast<opus_uint32>(in[2 * i + len]) &&
                     std::bit_cast<opus_uint32>(x1) == std::bit_cast<opus_uint32>(in[2 * i + 1 + len]);
      if (i < 6) {
        y0 = 0;
        y1 = 0;
      }
      const opus_val32 x2 = y0 * y0 + y1 * y1;
      mean += x2;
      mem0 = x2 + (1.f - forward_decay) * mem0;
      envelope[i] = forward_decay * mem0;
    }
    mem0 = 0;
    float maxE = 0;
    for (int i = len2 - 1; i >= 0; --i) {
      mem0 = envelope[i] + 0.875f * mem0;
      envelope[i] = 0.125f * mem0;
      maxE = std::max(maxE, 0.125f * mem0);
    }
    account_channel(mean, maxE, envelope, 1, c);
  }
  is_transient = mask_metric > 200;
  if (toneishness > .98f && tone_freq < .026f) {
    is_transient = 0;
    mask_metric = 0;
  }
  if (allow_weak_transients && is_transient && mask_metric < 600) {
    is_transient = 0;
    *weak_transient = true;
  }
  const float tf_max = std::max(0.f, std::sqrt(27.f * mask_metric) - 42.f);
  *tf_estimate = static_cast<float>(std::sqrt(std::max(0., 0.0069f * std::min(163.f, tf_max) - 0.139)));
  if (transient_mask != nullptr)
    *transient_mask = mask_metric;
  return is_transient;
}

static bool celt_predictable_upper_envelope(const celt_sig* spectrum, int start, int end, int scale) {
  constexpr int order = 4;
  constexpr float minimum_gain = 1.2f;
  double total = 0;
  for (int i = scale * eband5ms[start]; i < scale * eband5ms[end]; ++i)
    total += static_cast<double>(spectrum[i]) * spectrum[i];
  if (!(total > 1e-12))
    return false;
  std::array<double, order + 1> correlation{};
  const double weight_floor = total / (4 * (end - start));
  for (int band = start; band < end; ++band) {
    const int low = scale * eband5ms[band], high = scale * eband5ms[band + 1];
    std::array<double, order + 1> local{};
    const int first_full = std::min(low + order, high);
    for (int i = low; i < first_full; ++i)
      for (int lag = 0; lag <= i - low; ++lag)
        local[lag] += static_cast<double>(spectrum[i]) * spectrum[i - lag];
    for (int i = first_full; i < high; ++i) {
      const double x = spectrum[i];
      local[0] += x * spectrum[i];
      local[1] += x * spectrum[i - 1];
      local[2] += x * spectrum[i - 2];
      local[3] += x * spectrum[i - 3];
      local[4] += x * spectrum[i - 4];
    }
    const double inverse = 1.0 / std::max(local[0], weight_floor);
    for (int lag = 0; lag <= order; ++lag)
      correlation[lag] += inverse * local[lag];
  }
  const double floor = .0001 * correlation[0];
  correlation[0] *= 1.0001;
  double residual = correlation[0];
  std::array<double, order> coefficients{};
  for (int k = 0; k < order; ++k) {
    double cross = correlation[k + 1];
    for (int j = 0; j < k; ++j)
      cross += coefficients[j] * correlation[k - j];
    const double reflection = -cross / residual;
    const auto previous = coefficients;
    for (int j = 0; j < k; ++j)
      coefficients[j] = previous[j] + reflection * previous[k - 1 - j];
    coefficients[k] = reflection;
    residual = std::max(residual * (1 - reflection * reflection), floor);
  }
  return static_cast<float>(correlation[0] / residual) >= minimum_gain;
}

static float celt_upper_band_rise(const celt_sig* spectrum, const celt_glog* history,
                                  int start, int end, int scale, float previous_scale) {
  float rise = 0;
  for (int band = start; band < end; ++band) {
    const auto* x = spectrum + scale * eband5ms[band];
    const int n = scale * (eband5ms[band + 1] - eband5ms[band]);
    const float current = 0.5f * std::log2(1e-27f + celt_inner_prod_c(x, x, n)) - eMeans[band];
    rise += std::max(0.f, current - std::max(history[band] - previous_scale, -12.f));
  }
  return rise / (end - start);
}

static double celt_upper_band_density(const celt_sig* spectrum, int start, int end,
                                      int scale, int channels, int frame_samples) {
  double density = 0;
  for (int ch = 0; ch < channels; ++ch) {
    for (int band = start; band < end; ++band) {
      double l1 = 0, l2 = 0;
      for (int i = scale * eband5ms[band]; i < scale * eband5ms[band + 1]; ++i) {
        const double x = spectrum[ch * frame_samples + i];
        l1 += std::abs(x);
        l2 += x * x;
      }
      if (l2 > 1e-12)
        density += l1 / std::sqrt(l2);
    }
  }
  return density;
}

[[nodiscard]] static inline auto celt_preemphasise_input(CeltEncoderInternal* st, const opus_res* pcm, celt_sig* in, celt_sig* prefilter_mem, int N) -> celt_input_metrics {
  const int channels = st->channels;
  constexpr int overlap = celt_default_overlap;
  const auto preemphasise = [](const opus_res* pcmp, celt_sig* inp, int N, int CC, int upsample, celt_sig* mem, bool clip) -> opus_val32 {
    opus_val32 abs_sum = 0;
    celt_sig m = *mem;
    const auto emphasise = [&](int i, celt_sig x) {
      inp[i] = x - m;
      abs_sum += std::abs(inp[i]);
      m = celt_preemphasis[0] * x;
    };
    if (upsample == 1 && !clip) {
      for (int i = 0; i < N; ++i)
        emphasise(i, 32768.f * pcmp[CC * i]);
    } else {
      if (upsample != 1)
        zero_n_items(inp, static_cast<std::size_t>(N));
      for (int i = 0; i < N / upsample; ++i) {
        const celt_sig x = 32768.f * pcmp[CC * i];
        inp[i * upsample] = clip ? std::clamp(x, -65536.f, 65536.f) : x;
      }
      for (int i = 0; i < N; ++i)
        emphasise(i, inp[i]);
    }
    *mem = m;
    return abs_sum;
  };
  celt_input_metrics metrics;
  opus_val32 sample_max = std::max<opus_val32>(st->overlap_max, celt_maxabs16(pcm, channels * (N - overlap) / st->upsample));
  st->overlap_max = celt_maxabs16(pcm + channels * (N - overlap) / st->upsample, channels * overlap / st->upsample);
  sample_max = std::max(sample_max, st->overlap_max);
  metrics.silence = sample_max <= static_cast<opus_val16>(1) / (1 << st->lsb_depth);
  const bool need_clip = sample_max > 65536.f;
  for (int c = 0; c < channels; ++c) {
    metrics.abs_sum[static_cast<std::size_t>(c)] =
        preemphasise(pcm + c, in + c * (N + overlap) + overlap, N, channels, st->upsample, st->preemph_memE + c, need_clip);
    copy_n_items(&prefilter_mem[(1 + c) * celt_max_pitch_period - overlap], static_cast<std::size_t>(overlap), in + c * (N + overlap));
  }
  return metrics;
}

[[nodiscard]] static inline auto celt_update_temporal_vbr(CeltEncoderInternal* st, const celt_glog* bandLogE, celt_glog offset) noexcept -> celt_glog {
  celt_glog follow = -(10.0f);
  opus_val32 frame_avg = 0;
  for (int i = st->start; i < st->end; ++i) {
    follow = std::max(follow - (1.0f), bandLogE[i] - offset);
    if (st->stream_channels == 2) {
      follow = std::max(follow, bandLogE[i + celt_default_nb_ebands] - offset);
    }
    frame_avg += follow;
  }
  frame_avg /= (st->end - st->start);
  auto temporal_vbr = frame_avg - st->spec_avg;
  temporal_vbr = std::clamp(temporal_vbr, -(1.5f), (3.f));
  st->spec_avg += (.02f) * temporal_vbr;
  return temporal_vbr;
}

template <typename Operation> static inline void for_each_celt_band(const CeltEncoderInternal* st, Operation operation) noexcept {
  for (int c = 0; c < st->stream_channels; ++c) {
    const int band_offset = c * celt_default_nb_ebands;
    for (int i = st->start; i < st->end; ++i) {
      operation(band_offset + i);
    }
  }
}

[[nodiscard]] static int celt_signal_bw_min_bandwidth(opus_int32 equiv_rate, int C) noexcept {
  return equiv_rate < 32000 * C ? 13 : equiv_rate < 48000 * C ? 16
                                   : equiv_rate < 60000 * C   ? 18
                                   : equiv_rate < 80000 * C   ? 19
                                                              : 20;
}

[[nodiscard]] static int celt_estimate_signal_bandwidth_source(const celt_glog* bandLogE, int end, int C, int lsb_depth,
                                                               celt_glog short_offset, const celt_glog* retained) noexcept {
  for (int i = end - 1; i >= signal_bw_retained_first_band; --i) {
    const celt_glog thr = celt_noise_floor_base[static_cast<std::size_t>(i)] + static_cast<celt_glog>(9 - lsb_depth);
    if (retained != nullptr && retained[i - signal_bw_retained_first_band] > thr + signal_bw_retained_margin)
      return i;
    for (int c = 0; c < C; ++c) {
      if (bandLogE[c * celt_default_nb_ebands + i] - short_offset > thr)
        return i;
    }
  }
  return -1;
}

static void celt_update_signal_bw_retained(CeltEncoderInternal* st, const celt_glog* bandLogE, int end, int C, int LM,
                                           celt_glog frame_short) {
  const celt_glog frame_decay = static_cast<celt_glog>(signal_bw_retained_decay_20ms * ((1 << LM) / 8.f));
  for (int r = 0; r < signal_bw_retained_bands; ++r)
    st->signal_bw_retained[r] -= frame_decay;
  for (int b = signal_bw_retained_first_band; b < end; ++b) {
    celt_glog band_e = bandLogE[b];
    if (C == 2)
      band_e = std::max(band_e, bandLogE[celt_default_nb_ebands + b]);
    const int r = b - signal_bw_retained_first_band;
    st->signal_bw_retained[r] = std::max(band_e - frame_short, st->signal_bw_retained[r]);
  }
}

static void celt_shape_fold_sources(celt_norm* X, int N, const celt_ener* bandE, int codedBands, const int* pulses, celt_fold_attack& plan) {
  constexpr int upper = celt_default_nb_ebands - 1;
  constexpr int blocks = 8;
  constexpr int narrow_end = 8;
  static_assert(eband5ms[narrow_end] == narrow_end);
  for (int b = narrow_end + 1; b < std::min(upper, codedBands); ++b) {
    if (pulses[b] > (blocks * (eband5ms[b + 1] - eband5ms[b]) << 3))
      return;
  }
  const auto power = [&](int b) {
    const float l = bandE[b];
    const float r = bandE[b + celt_default_nb_ebands];
    return l * l + r * r;
  };
  const float top = power(upper);
  const float shoulder = std::max({power(5), power(6), power(7)});
  if (!(top > 4.f * shoulder))
    return;

  float total = 0.f, middle = 0.f;
  for (int b = 0; b <= upper; ++b) {
    const float e = power(b);
    total += e;
    if (b >= narrow_end && b < 15)
      middle += e;
  }
  if (64.f * top < total)
    return;
  std::array<float, blocks> envelope{};
  for (int c = 0; c < 2; ++c) {
    const float gain = bandE[upper + c * celt_default_nb_ebands];
    const auto* hi = X + c * N;
    for (int j = blocks * eband5ms[upper]; j < blocks * eband5ms[upper + 1]; ++j)
      envelope[j % blocks] += (gain * gain) * (hi[j] * hi[j]);
  }
  const bool attack = 32.f * (envelope[0] + envelope[1]) < top && 16.f * std::max(shoulder, middle * .25f) < top &&
                      16.f * top >= total;
  const bool decay = envelope[4] + envelope[5] + envelope[6] + envelope[7] == 0.f;
  if (decay && *std::min_element(pulses, pulses + narrow_end) > (blocks << 3))
    return;
  if (!attack && !decay)
    return;
  const float peak = *std::max_element(envelope.begin(), envelope.end());
  if (!(peak > 0.f))
    return;
  if (!decay) {
    for (int j = 0; j < blocks; j += 2)
      if (16.f * (envelope[j] + envelope[j + 1]) < peak)
        plan.quiet |= 1u << (j / 2);
    for (int b = 5; b < narrow_end; ++b) {
      const int weak = bandE[b] > bandE[b + celt_default_nb_ebands];
      std::copy_n(X + weak * N + blocks * b, blocks, plan.original.begin() + blocks * (b - 5));
    }
  }
  for (auto& e : envelope)
    e = decay ? (e < .01f * peak ? .625f : 1.f) : .25f + .75f * std::sqrt(e / peak);
  for (int c = 0; c < 2; ++c) {
    for (int b = decay ? 0 : 5; b < std::min(narrow_end, codedBands); ++b) {
      auto* x = X + c * N + blocks * b;
      float norm = 0.f;
      for (int j = 0; j < blocks; ++j) {
        x[j] *= envelope[j];
        norm += x[j] * x[j];
      }
      if (norm > 1e-12f) {
        const float scale = 1.f / std::sqrt(norm);
        for (int j = 0; j < blocks; ++j)
          x[j] *= scale;
      }
    }
  }
}

constexpr std::array<celt_glog, 9> celt_coarse_fine_power_rounding{0.3390359525563188f, 0.45751874963942196f, 0.48922334841819398f, 0.497295774761502f, 0.49932331008195074f, 0.49983078784567636f, 0.49995769448057997f, 0.49998942346507441f, 0.49999735585657634f};

static int celt_encode_with_ec(CeltEncoderInternal* st, const opus_res* pcm, int frame_size, unsigned char* compressed, int nbCompressedBytes, ec_enc* enc, bool protect_transients, int funded_bytes, int funded_frac, bool caller_limited) {
  const int funded_rounding_frac = funded_bytes * 64 - funded_frac;
  if (funded_bytes != 0)
    enc->nbits_total -= static_cast<opus_uint32>(funded_bytes * 8);
  nbCompressedBytes -= funded_bytes;
  const auto shrink_budget = [funded_bytes](ec_enc* coder, int logical_bytes) {
    ec_enc_shrink(coder, logical_bytes + funded_bytes);
  };
  const bool signal_bw_main = enc != nullptr;
  frame_size *= st->upsample;
  constexpr int nbEBands = celt_default_nb_ebands;
  constexpr int overlap = celt_default_overlap;
  const int start = st->start;
  const int end = st->end;
  int signal_bandwidth = end - 1;
  const bool hybrid = start != 0;
  const int LM = celt_frame_lm(frame_size);
  const int M = 1 << LM;
  const int N = M * celt_short_mdct_size;
  const int frame_rate = celt_sample_rate / frame_size;
  const int CC = st->channels;
  const int C = st->stream_channels;
  auto [prefilter_mem, oldBandE, energyError] = make_celt_encoder_views(st);
  if (CC == 2 && C == 1)
    for (int band = 0; band < nbEBands; ++band)
      oldBandE[band] = std::max(oldBandE[band], oldBandE[band + nbEBands]);
  opus_int32 tell, tell0_frac, vbr_rate = 0, equiv_rate, total_bits, tot_boost;
  int nbAvailableBytes, effectiveBytes;
  opus_val32 toneishness = 0, temporal_vbr, maxDepth;
  opus_val16 tone_frequency;
  celt_prefilter_result prefilter{};
  int silence, isTransient = 0, transient_enabled, shortBlocks, spectral_channels;
  opus_val16 tf_estimate = 0;
  int tf_chan = 0;
  int transient_mask = 0;
  bool weak_transient = false;
  bool common_source;
  bool enable_tf_analysis;
  bool preserve_hybrid_tf_time_support;
  ec_enc local_encoder;
  std::array<celt_sig, celt_max_channels*(celt_max_frame_samples + celt_default_overlap)> input_storage;
  auto* in = input_storage.data();
  constexpr int frequency_capacity = celt_max_channels * (celt_max_frame_samples + celt_max_pitch_period);
  static_assert(celt_max_frame_samples + overlap <= frequency_capacity);
  std::array<celt_sig, frequency_capacity> frequency_storage;
  auto* freq = frequency_storage.data();
  celt_ener* bandE = in;
  celt_glog* bandLogE = bandE + nbEBands * CC;
  celt_glog* bandLogE2 = bandLogE + nbEBands * CC;
  celt_input_spreading_counts input_spread_counts;
  std::array<std::array<int, celt_default_nb_ebands>, 5> band_workspace;
  auto& [offsets, tf_res, fine_quant, pulses, fine_priority] = band_workspace;
  const auto& cap = celt_caps_for(LM, C);

  {
    tell = enc == nullptr ? 1 : ec_tell(enc);
    tell0_frac = enc == nullptr ? 1 : ec_tell_frac(enc);
    const int nbFilledBytes = enc == nullptr ? 0 : (tell + 4) >> 3;
    nbCompressedBytes = std::min(nbCompressedBytes, 1275);
    if (st->vbr && st->bitrate != -1) {
      vbr_rate = st->bitrate / frame_rate << 3;
    } else if (st->bitrate != -1) {
      nbCompressedBytes = std::max(2, std::min(nbCompressedBytes, (static_cast<opus_int32>(st->bitrate * frame_size + (tell > 1 ? tell * celt_sample_rate : 0)) + 4 * celt_sample_rate) / (8 * celt_sample_rate)));
      if (enc != nullptr)
        shrink_budget(enc, nbCompressedBytes);
    }
    nbAvailableBytes = nbCompressedBytes - nbFilledBytes;
    effectiveBytes = st->vbr && st->bitrate != -1 ? vbr_rate >> (3 + 3) : nbAvailableBytes;
    const opus_int32 rate_overhead = (40 * C + 20) * (frame_rate - 50);
    equiv_rate = (static_cast<opus_int32>(nbCompressedBytes) * 8 * 50 << (3 - LM)) - rate_overhead;
    if (st->bitrate != -1)
      equiv_rate = std::min(equiv_rate, st->bitrate - rate_overhead);
    if (enc == nullptr) {
      ec_enc_init(&local_encoder, compressed, nbCompressedBytes);
      enc = &local_encoder;
    }
    if (vbr_rate > 0 && st->constrained_vbr) {
      const opus_int32 max_allowed = std::min(std::max(tell == 1 ? 2 : 0, (2 * vbr_rate - st->vbr_reservoir) >> (3 + 3)), nbAvailableBytes);
      if (max_allowed < nbAvailableBytes) {
        nbCompressedBytes = nbFilledBytes + max_allowed;
        nbAvailableBytes = max_allowed;
        shrink_budget(enc, nbCompressedBytes);
      }
    }
    const auto input_metrics = celt_preemphasise_input(st, pcm, in, prefilter_mem, N);
    silence = input_metrics.silence;
    if (tell == 1)
      ec_enc_bit_logp(enc, silence, 15);
    else
      silence = 0;
    if (silence) {
      if (vbr_rate > 0) {
        effectiveBytes = nbCompressedBytes = std::min(nbCompressedBytes, nbFilledBytes + 2);
        nbAvailableBytes = 2;
        shrink_budget(enc, nbCompressedBytes);
      }
      tell = nbCompressedBytes * 8;
      enc->nbits_total += tell - ec_tell(enc);
    }
    total_bits = nbCompressedBytes * 8;
    const int prepared_samples = N + overlap;
    tone_frequency = -1;
    if (!silence) {
      const celt_sig* tone_input = in;
      if (CC == 2) {
        for (int i = 0; i < prepared_samples; ++i)
          freq[i] = 0.5f * (in[i] + in[prepared_samples + i]);
        tone_input = freq;
      }
      tone_frequency = tone_detect(tone_input, prepared_samples, &toneishness, celt_sample_rate);
    }
    if (!silence && LM > 0 && st->complexity >= 1) {
      const bool allow_weak_transients = hybrid && effectiveBytes < 15 && st->silk_info.signalType != 2;
      isTransient = celt_transient_analysis(in, freq, prepared_samples, CC, &tf_estimate, &tf_chan, allow_weak_transients, &weak_transient, tone_frequency,
                                            toneishness, &transient_mask);
    }
    const bool prefilter_history_valid = st->prefilter_history_valid;
    prefilter = celt_encode_prefilter(st, in, prefilter_mem, enc, N, nbAvailableBytes, total_bits, tell, silence, tone_frequency,
                                      toneishness, tf_estimate, input_metrics.abs_sum, freq);
    st->prefilter_history_valid = true;
    common_source = C == 2 && CC == 2 &&
                    std::memcmp(in, in + N + overlap, static_cast<std::size_t>(N + overlap) * sizeof(celt_sig)) == 0;
    spectral_channels = common_source ? 1 : C;
    const int input_channels = common_source ? 1 : CC;
    constexpr int forward_scratch_offset = celt_max_channels * (celt_max_frame_samples + 2 * celt_default_nb_ebands);
    static_assert(forward_scratch_offset + celt_max_frame_samples <= frequency_capacity);
    auto* forward_scratch = freq + forward_scratch_offset;
    transient_enabled = LM > 0 && ec_tell(enc) + 3 <= total_bits;
    if (!transient_enabled)
      isTransient = 0;
    bool have_long_spectrum = false;
    const int history_end = std::min(end, static_cast<int>(st->lastCodedBands));
    if (signal_bw_main && hybrid && transient_enabled && !silence && !isTransient && !weak_transient &&
        effectiveBytes >= 15 && transient_mask > 60 && history_end > start) {
      have_long_spectrum = CC == C && spectral_channels == 1;
      if (have_long_spectrum)
        compute_mdcts(0, in, freq, spectral_channels, input_channels, LM, st->upsample, forward_scratch);
      const int saved_errno = errno;
      std::fenv_t environment;
      if (hold_codec_environment(environment)) {
        if (!have_long_spectrum)
          compute_mdcts(0, in, freq, spectral_channels, input_channels, LM, st->upsample, forward_scratch);
        const float previous_scale = st->consec_transient ? 0.5f * LM : 0.f;
        bool rising = false;
        for (int ch = 0; ch < spectral_channels; ++ch)
          rising = rising || celt_upper_band_rise(freq + ch * N, oldBandE + ch * nbEBands, start, history_end, M,
                                                  previous_scale) >= 1.f;
        bool predictable = false;
        if (rising)
          for (int ch = 0; ch < spectral_channels; ++ch)
            predictable = predictable || celt_predictable_upper_envelope(freq + ch * N, start, end, M);
        if (predictable) {
          const double long_density = celt_upper_band_density(freq, start, history_end, M, spectral_channels, N);
          auto* short_spectrum = have_long_spectrum ? freq + N : freq;
          compute_mdcts(M, in, short_spectrum, spectral_channels, input_channels, LM, st->upsample, forward_scratch);
          isTransient = celt_upper_band_density(short_spectrum, start, history_end, M, spectral_channels, N) < long_density;
        }
        if (std::fesetenv(&environment) != 0)
          isTransient = 0;
      }
      errno = saved_errno;
    }
    shortBlocks = isTransient ? 1 << LM : 0;
    preserve_hybrid_tf_time_support = [&] {
      if (!prefilter_history_valid || !hybrid || shortBlocks == 0 || effectiveBytes >= 15 || st->silk_info.signalType == 2)
        return false;
      bool later_support = false;
      for (int c = 0; c < CC; ++c) {
        const auto channel = std::span<const celt_sig>(in + c * (N + overlap), static_cast<std::size_t>(N + overlap));
        if (!std::ranges::all_of(channel.first(static_cast<std::size_t>(2 * overlap)), [](celt_sig value) {
              return value == 0.f;
            }))
          return false;
        later_support = later_support || std::ranges::any_of(channel.subspan(static_cast<std::size_t>(2 * overlap)), [](celt_sig value) {
                          return value != 0.f;
                        });
      }
      return later_support;
    }();
    const bool second_mdct = shortBlocks != 0 && st->complexity >= 8 &&
                             (effectiveBytes >= (30 + 5 * LM) || st->lowrate_refinement);
    auto* second_mdct_bandE = freq + N * CC;
    auto* second_mdct_bandLogE = second_mdct_bandE + nbEBands * CC;
    if (second_mdct) {
      if (!have_long_spectrum)
        compute_mdcts(0, in, freq, spectral_channels, input_channels, LM, st->upsample, forward_scratch);
      compute_band_energies_and_normalise(freq, second_mdct_bandE, second_mdct_bandLogE, start, end, spectral_channels, LM, nullptr, nullptr, false, false);
    }
    auto* energy_prefix = forward_scratch + celt_max_frame_samples;
    static_assert(forward_scratch_offset + celt_max_frame_samples + 2 * celt_default_nb_ebands <= frequency_capacity);
    const bool fused_energy = shortBlocks == 0 && C == 2 && CC == 2 && LM == 3 && st->upsample == 1 && !common_source && FLT_EVAL_METHOD == 0 && std::fegetround() == FE_TONEAREST;
    if (fused_energy) {
      for (int c = 0; c < 2; ++c)
        clt_mdct_forward_energy_prefix(in + c * (N + overlap), freq + c * N, forward_scratch, energy_prefix + c * nbEBands, end);
    } else if (C == 1 && CC == 2 && shortBlocks == 0 && LM == 3 && st->upsample == 1 && FLT_EVAL_METHOD == 0 && std::fegetround() == FE_TONEAREST) {
      for (int i = 0; i < N + overlap; ++i)
        in[i] = .5f * in[i] + .5f * in[N + overlap + i];
      compute_mdcts(0, in, freq, 1, 1, LM, 1, forward_scratch);
    } else if (shortBlocks != 0 || !have_long_spectrum) {
      compute_mdcts(shortBlocks, in, freq, spectral_channels, input_channels, LM, st->upsample, forward_scratch);
    }
    if (CC == 2 && C == 1) {
      tf_chan = 0;
    }
    compute_band_energies_and_normalise(freq, bandE, bandLogE, start, end, C, LM, fused_energy ? energy_prefix : nullptr, !hybrid && !silence ? &input_spread_counts : nullptr, true, common_source);
    if (common_source) {
      copy_n_items(freq, static_cast<std::size_t>(N), freq + N);
      copy_n_items(bandE, static_cast<std::size_t>(end), bandE + nbEBands);
      copy_n_items(bandLogE, static_cast<std::size_t>(end), bandLogE + nbEBands);
    }
    const celt_glog frame_short = shortBlocks != 0 ? static_cast<celt_glog>(0.5f * LM) : celt_glog{0};
    {
      const opus_int32 qr_desired = st->bitrate - rate_overhead;
      const opus_int32 qr_equiv_rate = st->bitrate > 0 && qr_desired > 0 ? qr_desired : equiv_rate;
      if (signal_bw_main)
        celt_update_signal_bw_retained(st, bandLogE, end, C, LM, frame_short);
      const int source_bandwidth = celt_estimate_signal_bandwidth_source(bandLogE, end, C, st->lsb_depth, frame_short,
                                                                         signal_bw_main ? st->signal_bw_retained : nullptr);
      const bool active_audio = signal_bw_main && !silence;
      const int expanded_source =
          signal_bw_main ? st->signal_bw_temporal.advance(active_audio, source_bandwidth, N, end - 1) : source_bandwidth;
      signal_bandwidth = std::min(std::max(celt_signal_bw_min_bandwidth(qr_equiv_rate, C), expanded_source), end - 1);
    }
    temporal_vbr = celt_update_temporal_vbr(st, bandLogE, frame_short);
    if (second_mdct) {
      for (int c = 0; c < C; ++c)
        for (int i = 0; i < end; ++i)
          bandLogE2[c * nbEBands + i] = second_mdct_bandLogE[(common_source ? 0 : c * nbEBands) + i] + 0.5f * LM;
    } else {
      copy_n_items(bandLogE, static_cast<std::size_t>(C * nbEBands), bandLogE2);
    }
    if (transient_enabled)
      ec_enc_bit_logp(enc, isTransient, 3);
    enable_tf_analysis = effectiveBytes >= 15 * C && !hybrid && st->complexity >= 2 && toneishness < .98f;
    maxDepth = dynalloc_analysis(st, bandLogE, bandLogE2, oldBandE, offsets.data(), isTransient, LM, effectiveBytes,
                                 &tot_boost, bandE, common_source && !second_mdct && LM > 0, freq);
  }
  auto* X = freq;
  const bool coarse_rd_geom_match =
      st->coarse_rd_succ_lm == static_cast<opus_uint8>(LM + 1) &&
      st->coarse_rd_succ_end == static_cast<opus_uint8>(end) &&
      st->coarse_rd_succ_c == static_cast<opus_uint8>(C);
  clear_coarse_rd_successor(st);

  bool empty_channel[2];
  for (int c = 0; c < 2; ++c)
    empty_channel[c] = C == 2 && std::all_of(bandE + c * nbEBands + start, bandE + c * nbEBands + end, [](float v) {
                         return v < 1e-10f;
                       });
  if (empty_channel[0] == empty_channel[1]) {
    empty_channel[0] = false;
    empty_channel[1] = false;
  }
  const bool track_stereo_intensity = signal_bw_main && !hybrid && C == 2;
  const auto rate_intensity = [&](int previous) {
    return std::clamp(hysteresis_decision(equiv_rate / 1000, stereo_intensity_table.thresholds,
                                          stereo_intensity_table.hysteresis, previous),
                      start, end);
  };
  const int previous_intensity = track_stereo_intensity ? st->intensity_history : st->intensity;
  const int requested_intensity = C == 2 ? rate_intensity(previous_intensity) : 0;
  const bool stereo_onset = [&] {
    if (!track_stereo_intensity || shortBlocks == 0 || st->consec_transient != 0 ||
        requested_intensity <= st->intensity)
      return false;
    const int band = std::max(start, st->intensity);
    const int first = eband5ms[band] << LM;
    const int last = eband5ms[band + 1] << LM;
    constexpr int theta_endpoint = (1 << 14) - (1 << 13) / celt_max_theta_intervals;
    return (stereo_itheta(X + first, X + N + first, 1, last - first) >> 16) >= theta_endpoint;
  }();
  const int analyzed_intensity = C == 2 && !stereo_onset && previous_intensity != st->intensity
                                     ? rate_intensity(st->intensity)
                                     : requested_intensity;

  const std::array<int, celt_default_nb_ebands> no_tf_change{};
  const int analyzed_dual_stereo = C == 2 && LM != 0 ? stereo_analysis_tf(X, LM, N, analyzed_intensity, 0, no_tf_change.data()) : 0;
  const bool shared_stereo = C == 2 && empty_channel[0] == empty_channel[1] && !common_source;
  int tf_select = 0;
  if (enable_tf_analysis) {
    tf_select = tf_analysis(end, isTransient, tf_res.data(), X, N, LM, tf_estimate, tf_chan, shared_stereo && analyzed_dual_stereo == 0 ? analyzed_intensity : 0, bandE, shared_stereo ? analyzed_intensity : -1);
  } else if (hybrid && effectiveBytes < 15 && st->silk_info.signalType != 2) {
    std::fill_n(tf_res.data(), static_cast<std::size_t>(end), weak_transient || preserve_hybrid_tf_time_support ? 1 : 0);
    tf_select = preserve_hybrid_tf_time_support ? 0 : isTransient;
  } else if (hybrid) {
    std::fill_n(tf_res.data(), static_cast<std::size_t>(end), isTransient);
  } else {
    std::fill_n(tf_res.data(), static_cast<std::size_t>(end), (st->lowrate_refinement || ((st->stereo_policy_celt || protect_transients) && isTransient)) ? 1 : 0);
  }
  const int input_spread = !hybrid && !silence ? celt_input_spreading_decision(X, start, end, spectral_channels, N, LM, input_spread_counts) : 2;
  auto* error = bandLogE2;
  for_each_celt_band(st, [&](int index) {
    if (std::fabs(bandLogE[index] - oldBandE[index]) < 2.f) {
      bandLogE[index] -= 0.25f * energyError[index];
    }
  });
  if (hybrid && shortBlocks != 0 && effectiveBytes >= 45) {
    for (int c = 0; c < C; ++c) {
      bandLogE[c * nbEBands + start] += .16f;
    }
  }
  const auto energy_stage_state = std::tuple{st->delayedIntra, st->stereo_saving, st->vbr_reservoir, st->vbr_drift, st->vbr_offset, st->vbr_count, st->vbr_drift_resid};
  auto energy_stage_coder = *enc;
  const int vbr_frame_bytes = std::min(nbCompressedBytes, 1275 >> (3 - LM));
  constexpr auto live_band_floats = 3 * celt_max_channels * celt_default_nb_ebands;
  auto energy_stage_buffer = std::as_writable_bytes(std::span{input_storage}.subspan<live_band_floats>()).first<1275>();
  constexpr auto rollback_floats = (1275 + sizeof(celt_sig) - 1) / sizeof(celt_sig);
  const auto coarse_trial_bytes = std::as_writable_bytes(std::span{input_storage}.subspan<live_band_floats + rollback_floats>()).first<1275>();
  std::memcpy(energy_stage_buffer.data(), enc->buf, enc->storage);
  std::array<celt_glog, celt_max_channels * celt_default_nb_ebands> energy_stage_old;
  std::copy_n(oldBandE, C * nbEBands, energy_stage_old.data());
  std::array<int, celt_default_nb_ebands> energy_stage_tf, energy_stage_offsets;
  std::copy_n(tf_res.data(), end, energy_stage_tf.data());
  std::copy_n(offsets.data(), end, energy_stage_offsets.data());
  const auto restore_energy_stage = [&]() {
    std::tie(st->delayedIntra, st->stereo_saving, st->vbr_reservoir, st->vbr_drift, st->vbr_offset, st->vbr_count, st->vbr_drift_resid) = energy_stage_state;
    *enc = energy_stage_coder;
    std::memcpy(enc->buf, energy_stage_buffer.data(), enc->storage);
    std::copy_n(energy_stage_old.data(), C * nbEBands, oldBandE);
    std::copy_n(energy_stage_tf.data(), end, tf_res.data());
    std::copy_n(energy_stage_offsets.data(), end, offsets.data());
  };
  int spread_decision, dual_stereo, anti_collapse_rsv, codedBands;
  opus_int32 balance;
  stereo_tf_basis_choice tf_basis_choice;
  int tf_basis_dual_stereo = analyzed_dual_stereo;
  int analyzed_alloc_trim = -1;
  opus_val16 analyzed_stereo_saving = 0;
  std::array<celt_band_distortion, nbEBands> distortion;
  const bool plan_tail = signal_bw_main && !hybrid && !silence && shortBlocks == 0 && funded_bytes == 0;
  bool late_proj_commit = false;
  int transfer_intensity = -1;
  int late_pair_intensity = -1;
  int uniform_tf_retry = 0;
  constexpr int fold_anchor = 8;
  static_assert(eband5ms[fold_anchor] == fold_anchor);
  int fold_donor = -1, fold_boost = 0;
  std::array<int, celt_default_nb_ebands> native_tf{}, native_fine{};
  bool native_refinement = false;
  int late_proj_unproj_nb = 0;
  auto late_proj_unproj_vbr = std::make_tuple(st->vbr_reservoir, st->vbr_drift, st->vbr_offset, st->vbr_count, st->vbr_drift_resid);
  alignas(32) std::array<opus_val16, 2 * nbEBands> late_proj_bandLogE;
  alignas(32) std::array<int, nbEBands> late_proj_offsets;
  opus_int32 round0_pre_dyn_tell = 0;
  if (plan_tail) {
    std::array<float, nbEBands> power;
    for (int i = start; i < end; ++i) {
      auto p = bandE[i] * bandE[i];
      if (C == 2)
        p += bandE[nbEBands + i] * bandE[nbEBands + i];
      power[i] = p;
    }
    for (int i = start; i < end; ++i) {
      const int width = (eband5ms[i + 1] - eband5ms[i]) << LM;
      const auto* first = X + (eband5ms[i] << LM);
      float peak_square = 0.f;
      for (int channel = 0; channel < C; ++channel) {
        float peak = 0.f, norm = 0.f;
        const auto* v = first + channel * N;
        for (int bin = 0; bin < width; ++bin) {
          peak = std::max(peak, std::abs(v[bin]));
          norm += v[bin] * v[bin];
        }
        if (norm > 0.f)
          peak_square += std::min(1.f, peak * peak / norm);
      }
      auto mask = 1.f + power[i];
      if (i > start)
        mask += .20f * power[i - 1];
      if (i + 1 < end)
        mask += .08f * power[i + 1];
      const int entry = width == 1 ? 8 : cache_bits50[cache_index50[(LM + 1) * nbEBands + i] + 1] + 1;
      const auto left = C == 1 || power[i] == 0.f ? 1.f : bandE[i] * bandE[i] / power[i];
      distortion[i] = {power[i] / mask, peak_square / C, entry, .125f / std::max(width - 1, 1), left};
    }
  }
  const bool allow_successor_coarse_rd =
      coarse_rd_geom_match && signal_bw_main && !hybrid && !silence && vbr_rate > 0 && st->constrained_vbr && start == 0;
  bool upper_exchange_applied = false;
  bool upper_exchange_atom_applied = false;
  int upper_exchange_stock_coded = 0;
  celt_fold_attack attack;
  int round0_coded = 0;
  opus_int32 upper_exchange_tell_delta = 0;
  for (int energy_round = 0; energy_round < 2; ++energy_round) {
    attack.paired_band = -1;
    upper_exchange_applied = false;
    upper_exchange_atom_applied = false;
    upper_exchange_stock_coded = 0;
    upper_exchange_tell_delta = 0;
    IntraAdjPairInput adj_pair_in;
    const IntraAdjPairInput* adj_pair_ptr = nullptr;
    if (energy_round == 1 && !late_proj_commit && round0_coded > 0 && round0_coded < end && signal_bw_main && !hybrid && !silence &&
        isTransient != 0 && C == 2 && start == 0 && LM == 3 && end >= 17 && effectiveBytes >= 45 &&
        effectiveBytes * 8 < (eband5ms[end] << LM)) {
      const int r_start = std::max<int>(9, round0_coded + 1);
      if (r_start < end) {
        adj_pair_in = {r_start, N, analyzed_intensity, shared_stereo, bandE, X};
        adj_pair_ptr = &adj_pair_in;
      }
    }
    quant_coarse_energy_rd(start, end, (energy_round == 1 && late_proj_commit) ? late_proj_bandLogE.data() : bandLogE, oldBandE, total_bits, error, enc, C, LM, nbAvailableBytes, st->prediction_disabled,
                           &st->delayedIntra, st->complexity >= 4, st->loss_rate, empty_channel,
                           energy_round == 0 ? nullptr : fine_quant.data(), coarse_trial_bytes, allow_successor_coarse_rd,
                           adj_pair_ptr);
    if (!late_proj_commit && signal_bw_main && !hybrid && !silence && isTransient != 0 && C == 2 &&
        start == 0 && LM == 3 && end >= 21 && effectiveBytes >= 45 && effectiveBytes * 8 < (eband5ms[end] << LM) &&
        enc->storage <= 1275) {
      std::array<double, nbEBands> bp;
      double tot_p = 0.0;
      for (int b = start; b < end; ++b) {
        const double eL = static_cast<double>(bandE[b]);
        const double eR = static_cast<double>(bandE[nbEBands + b]);
        const double p = (std::isfinite(eL) ? eL * eL : 0.0) + (std::isfinite(eR) ? eR * eR : 0.0);
        bp[static_cast<std::size_t>(b)] = p;
        tot_p += p;
      }
      const int b_hi = end - 1;
      const auto biu = static_cast<std::size_t>(b_hi);
      if (tot_p > 0.0 && (offsets[biu] == 0 || (caller_limited && vbr_rate > 0)) && bp[biu] >= 0.50 * tot_p) {
        const double cap27 = 0.002 * tot_p;
        bool any_recl = false;
        for (int b = start; b < b_hi; ++b) {
          const auto idx = static_cast<std::size_t>(b);
          if (offsets[idx] > 0 && bp[idx] <= cap27) {
            any_recl = true;
            break;
          }
        }
        if (any_recl) {
          struct UpperBandExchange {
            OPUSCPP_COLD_NOINLINE static void try_apply(
                int start, int end, int C, int LM, int N, int isTransient, int shortBlocks, int tf_select,
                int input_spread, opus_int32 total_bits, int nbCompressedBytes, opus_int32 vbr_rate,
                int vbr_frame_bytes, opus_int32 funded_rounding_frac, opus_int32 equiv_rate,
                opus_int32 tot_boost, int maxDepth, opus_val16 temporal_vbr, opus_val16 tf_estimate,
                int signal_bandwidth, bool caller_limited, bool shared_stereo, int analyzed_intensity, int tf_basis_dual_stereo,
                int analyzed_alloc_trim, opus_val16 analyzed_stereo_saving, double cap27,
                const std::array<double, nbEBands>& bp, const celt_ener* bandE, const celt_norm* X,
                const celt_glog* bandLogE, const celt_glog* error, const std::array<int, nbEBands>& cap,
                const CeltEncoderInternal* st, const ec_enc* enc, std::array<int, nbEBands>& tf_res,
                std::array<int, nbEBands>& offsets, std::array<int, nbEBands>& stage_offsets, bool& out_applied, bool& out_atom_applied, int& out_stock_coded,
                opus_int32& out_tell_delta) noexcept {
              const int b_hi = end - 1;
              const auto biu = static_cast<std::size_t>(b_hi);
              bool quiet_lead = false;
              {
                const double eL = static_cast<double>(bandE[b_hi]);
                const double eR = static_cast<double>(bandE[nbEBands + b_hi]);
                const double pL = std::isfinite(eL) ? eL * eL : 0.0;
                const double pR = std::isfinite(eR) ? eR * eR : 0.0;
                const int lo_j = static_cast<int>(eband5ms[b_hi]) << LM;
                const int hi_j = std::min<int>(static_cast<int>(eband5ms[b_hi + 1]) << LM, N);
                std::array<double, 8> sL{}, sR{}, eb{};
                double tL = 0.0, tR = 0.0;
                for (int j = lo_j; j < hi_j; ++j) {
                  const auto su = static_cast<std::size_t>(j & 7);
                  const double lv = static_cast<double>(X[j]), rv = static_cast<double>(X[N + j]);
                  sL[su] += lv * lv;
                  tL += lv * lv;
                  sR[su] += rv * rv;
                  tR += rv * rv;
                }
                double w_tot = 0.0, w_max = 0.0;
                for (int s = 0; s < 8; ++s) {
                  const auto su = static_cast<std::size_t>(s);
                  const double ws = (tL > 0.0 ? pL * (sL[su] / tL) : 0.0) + (tR > 0.0 ? pR * (sR[su] / tR) : 0.0);
                  eb[su] = ws;
                  w_tot += ws;
                  if (ws > w_max)
                    w_max = ws;
                }
                const double w_mean = 0.125 * w_tot;
                if (w_tot > 0.0 && w_max > 2.0 * w_mean) {
                  for (int s = 0; s < 7; ++s) {
                    double later = 0.0;
                    for (int t = s + 1; t < 8; ++t)
                      later = std::max(later, eb[static_cast<std::size_t>(t)]);
                    if (eb[static_cast<std::size_t>(s)] < 0.25 * w_mean && later > 4.0 * eb[static_cast<std::size_t>(s)]) {
                      quiet_lead = true;
                      break;
                    }
                  }
                }
              }
              if (!quiet_lead)
                return;
              const int sim_int_init = shared_stereo ? analyzed_intensity : start;
              const int sim_dual_init = shared_stereo ? tf_basis_dual_stereo : 0;
              const int sim_spread = shortBlocks != 0 ? std::min(2, input_spread) : input_spread;
              opus_val16 local_ss = st->stereo_saving;
              int real_trim = 5;
              if (analyzed_alloc_trim >= 0) {
                real_trim = analyzed_alloc_trim;
                local_ss = analyzed_stereo_saving;
              } else {
                const auto val = alloc_trim_analysis_value(X, bandLogE, end, LM, C, N, &local_ss, sim_int_init, equiv_rate, tf_estimate);
                real_trim = std::clamp(static_cast<int>(std::floor(.5f + val)), 0, 10);
              }
              std::array<unsigned char, 1275> sc_buf;
              struct SimResult {
                std::array<int, nbEBands> tf{}, emit{}, pulses{}, fine{};
                opus_int32 boost = 0, tell = 0;
                int bytes = 0, coded = 0, fo = 0, sim_int = 0, sim_dual = 0;
                bool fits = false;
              };
              const auto run_sim = [&](const std::array<int, nbEBands>& req_tf, const std::array<int, nbEBands>& req_off,
                                       opus_int32 tell_ovr) noexcept {
                SimResult r{};
                r.tf = req_tf;
                r.emit = req_off;
                ec_enc sc = *enc;
                std::memcpy(sc_buf.data(), enc->buf, enc->storage);
                sc.buf = sc_buf.data();
                process_tf_changes<true>(start, end, isTransient, r.tf.data(), LM, tf_select, &sc);
                if (ec_tell(&sc) + 4 <= total_bits)
                  ec_enc_icdf(&sc, sim_spread, spread_icdf.data(), 5);
                r.tell = process_celt_dynalloc<true>(&sc, r.emit, cap, start, end, C, LM, total_bits, r.boost);
                int sim_int = sim_int_init, sim_dual = sim_dual_init, sim_trim = 5;
                if (r.tell + (6 << 3) <= (total_bits << 3) - r.boost) {
                  sim_trim = real_trim;
                  ec_enc_icdf(&sc, sim_trim, trim_icdf.data(), 7);
                  r.tell = ec_tell_frac(&sc);
                }
                int sim_bytes = nbCompressedBytes;
                if (vbr_rate > 0) {
                  const int min_all = ((r.tell + funded_rounding_frac + r.boost + (1 << (3 + 3)) - 1) >> (3 + 3)) + 2;
                  const int lm_diff = celt_max_lm - LM;
                  opus_int32 base_t = vbr_rate - ((40 * C + 20) << 3);
                  if (st->constrained_vbr)
                    base_t += (st->vbr_offset >> lm_diff);
                  opus_int32 tgt = compute_vbr(base_t, LM, equiv_rate, st->lastCodedBands, C, sim_int, st->constrained_vbr,
                                               local_ss, tot_boost, maxDepth, temporal_vbr, st->content_vbr, tf_estimate);
                  tgt += (tell_ovr != 0 ? tell_ovr : r.tell) + funded_rounding_frac;
                  const bool sm = st->channels == 2 && st->bitrate >= 40000 && st->constrained_vbr;
                  if (sm)
                    tgt -= std::max<opus_int32>(0, st->vbr_reservoir) >> 2;
                  if (sm && isTransient && tf_estimate > .9f)
                    tgt += tgt >> 1;
                  int avail_b = std::min<int>(vbr_frame_bytes, std::max<int>(min_all, (tgt + (1 << (3 + 2))) >> (3 + 3)));
                  if (st->constrained_vbr) {
                    const opus_int32 sim_res_v = st->vbr_reservoir + (avail_b << (3 + 3)) - vbr_rate;
                    if (sim_res_v < 0)
                      avail_b += (-sim_res_v) / (8 << 3);
                  }
                  sim_bytes = std::min<int>(vbr_frame_bytes, avail_b);
                }
                r.bytes = sim_bytes;
                r.fits = !sc.error && sc.offs + sc.end_offs <= static_cast<unsigned>(sim_bytes) &&
                         (sim_bytes * 8 == total_bits ||
                          ((r.tell + funded_rounding_frac + r.boost + (1 << 6) - 1) >> 6) + 2 <= sim_bytes);
                int sim_ac = 0;
                opus_int32 sim_bal = 0;
                std::array<int, nbEBands> sim_fp{};
                r.coded = clt_compute_allocation<true>(start, end, r.emit.data(), cap.data(), sim_trim, &sim_int, &sim_dual,
                                                       sim_bytes, isTransient, &sim_ac, &sim_bal, r.pulses.data(), r.fine.data(),
                                                       sim_fp.data(), C, LM, &sc, st->lastCodedBands, signal_bandwidth, nullptr, error);
                r.fits = r.fits && !sc.error && ec_tell_frac(&sc) <= static_cast<opus_uint32>(sim_bytes << 6);
                r.sim_int = sim_int;
                r.sim_dual = sim_dual;
                int fo = 0, upd = 1;
                for (int d = start; d <= b_hi; ++d) {
                  const int wd = static_cast<int>(eband5ms[d + 1]) - static_cast<int>(eband5ms[d]);
                  const bool fbl = (static_cast<int>(eband5ms[d]) - wd) >= static_cast<int>(eband5ms[start]) || d == start + 1;
                  if (fbl && (upd || fo == 0))
                    fo = d;
                  upd = (d < r.coded && r.pulses[static_cast<std::size_t>(d)] > (wd << (LM + 3))) ? 1 : 0;
                }
                if (fo == 0 && start + 1 < end)
                  fo = start + 1;
                r.fo = fo;
                return r;
              };
              const auto st_a = run_sim(tf_res, offsets, 0);
              const auto quantum = [&](int band) {
                const int width = C * ((eband5ms[band + 1] - eband5ms[band]) << LM);
                return std::min(width << 3, std::max(48, width));
              };
              const auto supported = [&](const SimResult& allocation, int band) {
                const auto* cache = cache_bits50.data() + cache_index50[(LM + 1) * nbEBands + band];
                return band < allocation.coded && allocation.pulses[band] > 0 &&
                       celt_pulse_index_for_bits(cache, allocation.pulses[band] - 1) > 0;
              };
              if (offsets[biu] > 0) {
                if (supported(st_a, b_hi) || st_a.emit[biu] == 0)
                  return;
                int receiver = -1;
                double best = 0.0;
                for (int b = std::max(5, st_a.sim_int); b < b_hi; ++b) {
                  if (bp[b] <= cap27 || supported(st_a, b))
                    continue;
                  const int ear = bandE[b] >= bandE[nbEBands + b] ? 0 : 1;
                  const double mag = bandE[ear * nbEBands + b];
                  const auto* x = X + ear * N;
                  const int lo_bin = eband5ms[b] << LM;
                  const int hi_bin = eband5ms[b + 1] << LM;
                  double lead = 0.0;
                  for (int bin = lo_bin; bin < hi_bin; bin += 8)
                    lead += static_cast<double>(x[bin]) * x[bin] + static_cast<double>(x[bin + 1]) * x[bin + 1];
                  const double rank = mag * mag * (0.25 - lead) / quantum(b);
                  if (rank > best) {
                    best = rank;
                    receiver = b;
                  }
                }
                if (receiver < 0)
                  return;
                std::array<int, nbEBands> request{};
                for (int b = start; b < end; ++b)
                  request[b] = st_a.emit[b] / quantum(b);
                int needed = quantum(receiver) + quantum(b_hi);
                while (needed > 0) {
                  int donor = -1;
                  double cheapest = std::numeric_limits<double>::infinity();
                  for (int b = 4; b < receiver; ++b) {
                    if (request[b] == 0)
                      continue;
                    const double cost = bp[b] / st_a.emit[b];
                    if (cost < cheapest) {
                      cheapest = cost;
                      donor = b;
                    }
                  }
                  if (donor < 0)
                    return;
                  const int steps = std::min(request[donor], (needed + quantum(donor) - 1) / quantum(donor));
                  request[donor] -= steps;
                  needed -= steps * quantum(donor);
                }
                ++request[receiver];
                ++request[b_hi];
                const auto candidate = run_sim(tf_res, request, 0);
                if (!candidate.fits || candidate.bytes != st_a.bytes || candidate.sim_dual != st_a.sim_dual ||
                    candidate.sim_int != st_a.sim_int || !supported(candidate, receiver) || !supported(candidate, b_hi))
                  return;
                int base_low = 0, candidate_low = 0;
                for (int b = start; b < 4; ++b) {
                  base_low += st_a.pulses[b];
                  candidate_low += candidate.pulses[b];
                }
                if (candidate_low * 100 < base_low * 90)
                  return;
                for (int b = start; b < end; ++b)
                  if (bp[b] > cap27 && supported(st_a, b) && !supported(candidate, b))
                    return;
                offsets = request;
                out_atom_applied = true;
                return;
              }

              int recl_q3 = 0;
              std::array<int, nbEBands> cand_off = offsets;
              for (int b = start; b < b_hi; ++b) {
                const auto idx = static_cast<std::size_t>(b);
                if (offsets[idx] > 0 && bp[idx] <= cap27) {
                  recl_q3 += st_a.emit[idx];
                  cand_off[idx] = 0;
                } else if (offsets[idx] > 0 && st_a.emit[idx] == 0) {
                  cand_off[idx] = 0;
                }
              }
              const int need_q3 = (static_cast<int>(eband5ms[b_hi + 1]) - static_cast<int>(eband5ms[b_hi])) << (LM + 1);
              if (recl_q3 < need_q3) {
                const int edge = st_a.sim_int - 1;
                if (!caller_limited || vbr_rate <= 0 || !st_a.fits || !st_a.sim_dual || edge <= start ||
                    st_a.coded <= st_a.sim_int || offsets[edge] != 0 || bp[edge] <= cap27 || !supported(st_a, edge))
                  return;
                const auto late_attack = [&](int band) {
                  const auto* x = X + (bandE[band] >= bandE[nbEBands + band] ? 0 : N);
                  double a = 0.0, b = 0.0;
                  for (int j = eband5ms[band] << LM; j < (eband5ms[band + 1] << LM); j += 8) {
                    a += static_cast<double>(x[j + 6]) * x[j + 6];
                    b += static_cast<double>(x[j + 7]) * x[j + 7];
                  }
                  return a > 0.25 && b > 0.25;
                };
                if (!late_attack(edge) || !late_attack(b_hi))
                  return;
                int donor = edge;
                for (int b = start; b < edge - 1; ++b)
                  if (st_a.emit[b] > st_a.emit[donor] && bp[b] <= cap27 && quantum(b) == quantum(edge))
                    donor = b;
                if (donor == edge)
                  return;
                auto request = offsets;
                std::swap(request[donor], request[edge]);
                const int shared = st_a.sim_int;
                if (request[shared] == 0 && quantum(shared) == quantum(edge) && late_attack(shared)) {
                  int source = edge;
                  for (int b = start; b < edge - 1; ++b)
                    if (quantum(b) == quantum(edge) && bp[b] < bp[edge] && request[b] > request[source])
                      source = b;
                  const int spare = std::min(request[source] - request[edge], request[edge] / 2);
                  request[source] -= spare;
                  request[shared] += spare;
                }
                const auto candidate = run_sim(tf_res, request, 0);
                if (candidate.fits && candidate.bytes == st_a.bytes && candidate.coded == st_a.coded &&
                    candidate.sim_int == st_a.sim_int && candidate.sim_dual == st_a.sim_dual && supported(candidate, donor) &&
                    candidate.pulses[edge] > ((eband5ms[edge + 1] - eband5ms[edge]) << (LM + 3)) &&
                    supported(candidate, edge - 1) && candidate.fine[edge - 1] >= st_a.fine[edge - 1])
                  stage_offsets = offsets = request;
                return;
              }
              std::array<int, nbEBands> cand_tf = tf_res;
              cand_off[biu] = 1;
              cand_tf[biu] = 1;
              const auto ca_a = run_sim(cand_tf, cand_off, vbr_rate > 0 ? st_a.tell : 0);
              const auto* cu = cache_bits50.data() + cache_index50[(LM + 1) * nbEBands + b_hi];
              const int k1 = static_cast<int>(cu[1]) + 1;
              const int hdr = (b_hi >= ca_a.sim_int) ? 8 : (ca_a.sim_dual ? k1 : 32);
              if (!(ca_a.emit[biu] >= need_q3 && ca_a.tf[biu] <= 0 && ca_a.coded > b_hi && ca_a.pulses[biu] >= (k1 + hdr + 16)))
                return;
              if (ca_a.fo < st_a.fo || ca_a.bytes != st_a.bytes)
                return;
              for (int b = start; b < b_hi; ++b) {
                const auto bu = static_cast<std::size_t>(b);
                if (bp[bu] <= cap27)
                  continue;
                if (ca_a.fine[bu] < st_a.fine[bu])
                  return;
                const int wb = static_cast<int>(eband5ms[b + 1]) - static_cast<int>(eband5ms[b]);
                const int bw = wb << LM;
                const int ent = bw == 1 ? 8 : static_cast<int>(cache_bits50[cache_index50[(LM + 1) * nbEBands + b] + 1]) + 1;
                if (st_a.coded > b && st_a.pulses[bu] >= ent && (ca_a.coded <= b || ca_a.pulses[bu] < ent))
                  return;
              }
              tf_res = cand_tf;
              offsets = cand_off;
              out_applied = true;
              out_stock_coded = st_a.coded;
              if (vbr_rate > 0)
                out_tell_delta = st_a.tell - ca_a.tell;
            }
          };
          UpperBandExchange::try_apply(start, end, C, LM, N, isTransient, shortBlocks, tf_select, input_spread,
                                       total_bits, nbCompressedBytes, vbr_rate, vbr_frame_bytes, funded_rounding_frac,
                                       equiv_rate, tot_boost, maxDepth, temporal_vbr, tf_estimate, signal_bandwidth,
                                       caller_limited, shared_stereo, analyzed_intensity, tf_basis_dual_stereo, analyzed_alloc_trim,
                                       analyzed_stereo_saving, cap27, bp, bandE, X, bandLogE, error, cap, st, enc,
                                       tf_res, offsets, energy_stage_offsets, upper_exchange_applied, upper_exchange_atom_applied, upper_exchange_stock_coded,
                                       upper_exchange_tell_delta);
        }
      }
    }
    if (late_proj_commit && tf_select && isTransient && late_proj_offsets[end - 1] > 0 && !late_proj_offsets[end - 2]) {
      int first = start;
      while (first < end && tf_res[first] == 0)
        ++first;
      int next = first;
      while (next < end && tf_res[next] && !late_proj_offsets[next])
        ++next;
      if (first > start && next < end && !tf_res[next] && late_proj_offsets[next])
        std::fill(tf_res.begin() + first, tf_res.begin() + next, 0);
    }
    if (energy_round == 1 && !late_proj_commit && C == 2 && shortBlocks == 8 && start == 0 && end == nbEBands &&
        tf_basis_dual_stereo &&
        round0_coded > st->intensity && round0_coded < end) {
      int first = 1;
      while (first < st->intensity && tf_res[first] == tf_res[0])
        ++first;
      if (tf_select && tf_res[0] && first == st->intensity && !tf_res[first] && first > fold_anchor) {
        bool sparse = true;
        for (int b = fold_anchor; b < first; ++b) {
          const auto* cache = cache_bits50.data() + cache_index50[4 * nbEBands + b];
          sparse &= celt_decode_pulse_index(cache, pulses[b] / 2) == 1;
        }
        if (sparse) {
          std::fill(tf_res.begin() + fold_anchor, tf_res.begin() + first, 0);
          attack.paired_band = first - 1;
        }
      } else if (!tf_res[0] && first <= fold_anchor && first < st->intensity) {
        const auto power = [&](int b) {
          return bandE[b] * bandE[b] + bandE[nbEBands + b] * bandE[nbEBands + b];
        };
        const float top = power(end - 1);
        const auto* cache = cache_bits50.data() + cache_index50[4 * nbEBands];
        const auto count = [&](int b) {
          return celt_decode_pulse_index(cache, pulses[b] / 2);
        };
        const int tail = first - 1;
        if (!tf_select && tail > 0 && first < fold_anchor && count(tail) == 2 && count(first) >= 4 &&
            power(tail) < std::min(power(tail - 1), power(first)) && top > 1024.f * power(tail)) {
          tf_res[tail] = 1;
          attack.paired_band = tail;
        }
        const auto sparse = [&](int b) {
          return top > 1024.f * power(b) && count(b) == 1;
        };
        for (int b = 1; tf_select && b + 1 < first; ++b) {
          if (pulses[b - 1] > pulses[b] && pulses[b] < pulses[b + 1] && sparse(b) && sparse(b + 1)) {
            std::fill(tf_res.begin() + b, tf_res.begin() + first, 1);
            break;
          }
        }
      }
    }
    process_tf_changes<true>(start, end, isTransient, tf_res.data(), LM, tf_select, enc);

    const bool signal_spread = ec_tell(enc) + 4 <= total_bits;
    spread_decision = 2;
    if (signal_spread) {
      if (hybrid) {
        spread_decision = st->complexity == 0 ? 0 : (isTransient ? 2 : 3);
      } else {
        spread_decision = shortBlocks != 0 ? std::min(2, input_spread) : input_spread;
      }
      ec_enc_icdf(enc, spread_decision, spread_icdf.data(), 5);
    }
    opus_int32 total_boost;
    if (energy_round == 0) {
      round0_pre_dyn_tell = ec_tell_frac(enc);
    } else if (late_proj_commit) {
      std::copy_n(late_proj_offsets.data(), end, offsets.data());
    } else if (fold_boost) {
      offsets[fold_anchor] += fold_boost;
      offsets[fold_donor] -= fold_boost - 1;
    }
    tell = process_celt_dynalloc<true>(enc, offsets, cap, start, end, C, LM, total_bits, total_boost);
    dual_stereo = tf_basis_dual_stereo;
    if (C == 2) {
      if (LM != 0) {
        if (uniform_tf_retry != 2 && tf_basis_dual_stereo == analyzed_dual_stereo && enable_tf_analysis && std::any_of(tf_res.data(), tf_res.data() + std::min(celt_stereo_analysis_bands, analyzed_intensity), [](int tf) {
              return tf != 0;
            }))
          dual_stereo = stereo_analysis_tf(X, LM, N, analyzed_intensity, isTransient, tf_res.data(), tf_basis_choice);
        if (dual_stereo != tf_basis_dual_stereo && shared_stereo) {
          tf_basis_dual_stereo = dual_stereo;
          tf_select = tf_analysis(end, isTransient, energy_stage_tf.data(), X, N, LM, tf_estimate, tf_chan, tf_basis_dual_stereo == 0 ? analyzed_intensity : 0, bandE, analyzed_intensity);
          round0_coded = 0;
          restore_energy_stage();
          energy_round = -1;
          continue;
        }
      }
      st->intensity = shared_stereo ? analyzed_intensity : start;
      if (energy_round == 1 && late_proj_commit && transfer_intensity >= 0)
        st->intensity = transfer_intensity;
      if (!shared_stereo)
        dual_stereo = 0;
    }
    int alloc_trim = 5;
    if (tell + (6 << 3) <= (total_bits << 3) - total_boost) {
      if (start > 0) {
        st->stereo_saving = 0;
      } else {
        if (analyzed_alloc_trim < 0) {
          const auto value = alloc_trim_analysis_value(X, bandLogE, end, LM, C, N, &st->stereo_saving, st->intensity, equiv_rate, tf_estimate);
          analyzed_alloc_trim = std::clamp(static_cast<int>(std::floor(.5f + value)), 0, 10);
          analyzed_stereo_saving = st->stereo_saving;
        }
        st->stereo_saving = analyzed_stereo_saving;
        alloc_trim = analyzed_alloc_trim;
      }
      ec_enc_icdf(enc, alloc_trim, trim_icdf.data(), 7);
      tell = ec_tell_frac(enc);
    }
    int min_allowed = ((tell + funded_rounding_frac + total_boost + (1 << (3 + 3)) - 1) >> (3 + 3)) + 2;
    if (hybrid) {
      min_allowed = std::max(min_allowed, (tell0_frac + funded_rounding_frac + (37 << 3) + total_boost + (1 << (3 + 3)) - 1) >> (3 + 3));
    }
    if (vbr_rate > 0) {
      const int lm_diff = celt_max_lm - LM;
      opus_int32 base_target = !hybrid ? vbr_rate - ((40 * C + 20) << 3) : std::max(0, vbr_rate - ((9 * C + 4) << 3));
      if (st->constrained_vbr) {
        base_target += (st->vbr_offset >> lm_diff);
      }
      opus_int32 target = hybrid ? celt_hybrid_target(base_target, LM, st->silk_info.offset, tf_estimate)
                                 : compute_vbr(base_target, LM, equiv_rate, st->lastCodedBands, C, st->intensity, st->constrained_vbr,
                                               st->stereo_saving, tot_boost, maxDepth, temporal_vbr, st->content_vbr, tf_estimate);
      if (!hybrid) {
        if (C == 1 && st->bitrate <= low_rate_tonal_celt_max_bps && toneishness > low_rate_tonal_celt_min_tone) {
          target += low_rate_tonal_celt_boost_bps / frame_rate << 3;
        }
        if (C == 1 && st->midrate_quality_boost_bps > 0) {
          target += st->midrate_quality_boost_bps / frame_rate << 3;
        }
      } else {
        if (st->high_z_tonal_Q7 > 64 && st->silk_info.bitrateBps >= 56000 && st->silk_info.bitrateBps < 80000) {
          target += 5000 / frame_rate << 3;
        }
        const opus_val32 tone_gate = st->silk_info.bitrateBps >= 48000 ? .99f : .80f;
        if (C == 2 && st->silk_info.bitrateBps >= 32000 && st->silk_info.offset < 100 && toneishness > tone_gate) {
          const opus_int32 residual_celt_bps = st->silk_info.bitrateBps - st->silk_info.actualSilkBps;
          if (residual_celt_bps > st->bitrate) {
            target += (residual_celt_bps - st->bitrate) / frame_rate << 3;
          }
        }
      }
      target += (upper_exchange_applied ? (tell + upper_exchange_tell_delta) : tell) + funded_rounding_frac;
      const opus_int32 raw_target = target;
      const bool stereo_music = !hybrid && st->channels == 2 && st->bitrate >= 40000 && st->constrained_vbr;
      if (stereo_music) {
        target -= std::max<opus_int32>(0, st->vbr_reservoir) >> 2;
      }
      if (stereo_music && isTransient && tf_estimate > .9f) {
        target += target >> 1;
      }
      int available_bytes = std::min(vbr_frame_bytes, std::max(min_allowed, (target + (1 << (3 + 2))) >> (3 + 3)));
      opus_int32 delta = raw_target - vbr_rate;
      if (silence) {
        available_bytes = 2;
        delta = 0;
      }
      const opus_val16 alpha = st->vbr_count < 970 ? 1.f / (++st->vbr_count + 20) : .001f;
      if (st->constrained_vbr) {
        st->vbr_reservoir += (available_bytes << (3 + 3)) - vbr_rate;
        const float drift_step = alpha * static_cast<float>((delta * (1 << lm_diff)) - st->vbr_offset - st->vbr_drift) + st->vbr_drift_resid;
        const auto drift_whole = static_cast<opus_int32>(drift_step);
        st->vbr_drift += drift_whole;
        st->vbr_drift_resid = stereo_music ? drift_step - static_cast<float>(drift_whole) : 0.f;
        st->vbr_offset = -st->vbr_drift;
        if (st->vbr_reservoir < 0) {
          const int adjust = (-st->vbr_reservoir) / (8 << 3);
          available_bytes += silence ? 0 : adjust;
          st->vbr_reservoir = 0;
        }
      }
      nbCompressedBytes = std::min(vbr_frame_bytes, available_bytes);
      if (energy_round == 1 && late_proj_commit) {
        std::tie(st->vbr_reservoir, st->vbr_drift, st->vbr_offset, st->vbr_count, st->vbr_drift_resid) = late_proj_unproj_vbr;
        nbCompressedBytes = late_proj_unproj_nb;
      }
      shrink_budget(enc, nbCompressedBytes);
    }
    codedBands = clt_compute_allocation<true>(start, end, offsets.data(), cap.data(), alloc_trim, &st->intensity, &dual_stereo, nbCompressedBytes, isTransient, &anti_collapse_rsv, &balance, pulses.data(), fine_quant.data(), fine_priority.data(), C, LM, enc, st->lastCodedBands, signal_bandwidth, plan_tail ? distortion.data() : nullptr, error);

    if (energy_round == 0 && uniform_tf_retry != 3 && !late_proj_commit && !upper_exchange_atom_applied && signal_bw_main && !hybrid && !silence &&
        isTransient != 0 && shortBlocks > 1 && C == 2 && start == 0 && LM == 3 && end >= 17 &&
        shared_stereo && equiv_rate <= 32000 && energy_stage_coder.storage <= 1280u) {
      const double w = std::clamp(0.84375 + 0.15625 * static_cast<double>(equiv_rate - 24000) / 8000.0,
                                  0.84375, 1.0);
      if (w < 0.999999) {
        const double a = 0.5 * (1.0 + w);
        const double b_coef = 0.5 * (1.0 - w);
        const int k0 = std::max<int>(4, std::max<int>(st->intensity, analyzed_intensity));
        const int B = std::min<int>(shortBlocks, 8);
        const double unif_lead2 = 2.0 / static_cast<double>(B);

        const auto has_pulse = [&](int band, int q3) -> bool {
          if (q3 <= 0)
            return false;
          const auto* cache = cache_bits50.data() + cache_index50[(LM + 1) * nbEBands + band];
          return celt_pulse_index_for_bits(cache, q3 - 1) > 0;
        };

        std::copy_n(bandLogE, C * nbEBands, late_proj_bandLogE.data());
        unsigned haz_mask = 0u;
        unsigned starved_mask = 0u;
        unsigned funded_haz_mask = 0u;
        std::array<double, nbEBands> haz_err{};
        std::array<int, nbEBands> late_peaks{};
        int n_cliff = 0;
        double total_lift = 0.0;
        std::array<double, nbEBands> proj_rho{};
        unsigned proj_mask = 0u;
        const auto project_band = [&](int k, double pa, double pb) {
          const double eL = static_cast<double>(bandE[k]);
          const double eR = static_cast<double>(bandE[nbEBands + k]);
          const double eDom = std::max(eL, eR);
          const bool L_dom = (eL >= eR);
          const double oldLogL = static_cast<double>(bandLogE[k]);
          const double oldLogR = static_cast<double>(bandLogE[nbEBands + k]);
          const double logDom = L_dom ? oldLogL : oldLogR;
          const double rho = proj_rho[k];
          const double pL2 = pa * pa * eL * eL + pb * pb * eR * eR + 2.0 * pa * pb * rho * eL * eR;
          const double pR2 = pb * pb * eL * eL + pa * pa * eR * eR + 2.0 * pa * pb * rho * eL * eR;
          const double eLp = std::sqrt(std::max(0.0, pL2));
          const double eRp = std::sqrt(std::max(0.0, pR2));
          const double nLogL = std::max(-28.0, (eLp > 1e-12) ? (logDom + std::log2(eLp / eDom)) : -28.0);
          const double nLogR = std::max(-28.0, (eRp > 1e-12) ? (logDom + std::log2(eRp / eDom)) : -28.0);
          late_proj_bandLogE[k] = static_cast<opus_val16>(nLogL);
          late_proj_bandLogE[nbEBands + k] = static_cast<opus_val16>(nLogR);
          return L_dom ? (nLogR - oldLogR) : (nLogL - oldLogL);
        };

        for (int k = k0; k < end && k < nbEBands; ++k) {
          const int bin0 = eband5ms[k] << LM;
          const int bin1 = eband5ms[k + 1] << LM;
          if (bin1 > N)
            break;
          const double eL = static_cast<double>(bandE[k]);
          const double eR = static_cast<double>(bandE[nbEBands + k]);
          const double eDom = std::max(eL, eR);
          if (eDom <= 1e-12)
            continue;
          const bool L_dom = (eL >= eR);
          const double oldLogL = static_cast<double>(bandLogE[k]);
          const double oldLogR = static_cast<double>(bandLogE[nbEBands + k]);
          const double logDom = L_dom ? oldLogL : oldLogR;

          double slice_e[8] = {};
          double rho = 0.0;
          for (int j = bin0; j < bin1; ++j) {
            const double xL = static_cast<double>(X[j]);
            const double xR = static_cast<double>(X[N + j]);
            rho += xL * xR;
            const double xd = L_dom ? xL : xR;
            slice_e[(j - bin0) % B] += xd * xd;
          }
          rho = std::clamp(rho, -1.0, 1.0);
          proj_rho[k] = rho;
          proj_mask |= 1u << k;

          if (logDom > 0.0 && B >= 4) {
            double tot = 0.0;
            for (int s = 0; s < B; ++s)
              tot += slice_e[s];
            if (tot > 1e-12) {
              const double inv_tot = 1.0 / tot;
              const double lead2 = (slice_e[0] + slice_e[1]) * inv_tot;
              double max_sl = 0.0;
              for (int s = 0; s < B; ++s)
                max_sl = std::max(max_sl, slice_e[s] * inv_tot);
              if (lead2 <= 0.08 && max_sl >= 0.25) {
                const int at = static_cast<int>(std::max_element(slice_e, slice_e + B) - slice_e);
                if (at >= B - 2 && slice_e[B - 2] + slice_e[B - 1] > 0.5 * tot)
                  late_peaks[k] = at + 1;
                haz_mask |= (1u << k);
                haz_err[k] = (eDom * eDom) * (unif_lead2 - lead2) * max_sl;
                if (has_pulse(k, pulses[k])) {
                  funded_haz_mask |= (1u << k);
                } else {
                  starved_mask |= (1u << k);
                }
              }
            }
          }

          const double q_lift = project_band(k, a, b_coef);
          if (q_lift > 0.0) {
            total_lift += q_lift;
            if (q_lift >= 2.0)
              n_cliff++;
          }
        }

        if (starved_mask != 0u && n_cliff >= 3 && total_lift >= 12.0) {
          const int unproj_nb = nbCompressedBytes;
          const int unproj_b03 = pulses[0] + pulses[1] + pulses[2] + pulses[3];
          const int min_b03 = (unproj_b03 * 90) / 100;

          alignas(32) unsigned char dry_coarse_buf[1280];
          ec_enc dry_coarse_enc = energy_stage_coder;
          alignas(32) std::array<opus_val16, 2 * nbEBands> dry_old{};
          alignas(32) std::array<opus_val16, 2 * nbEBands> dry_err{};
          alignas(32) std::array<int, nbEBands> dry_tf{};
          const auto run_dry_coarse = [&] {
            std::memcpy(dry_coarse_buf, energy_stage_buffer.data(), energy_stage_coder.storage);
            dry_coarse_enc = energy_stage_coder;
            dry_coarse_enc.buf = dry_coarse_buf;
            std::copy_n(energy_stage_old.data(), C * nbEBands, dry_old.data());
            std::copy_n(energy_stage_tf.data(), end, dry_tf.data());
            auto dry_delayedIntra = std::get<0>(energy_stage_state);
            quant_coarse_energy_rd(start, end, late_proj_bandLogE.data(), dry_old.data(), total_bits,
                                   dry_err.data(), &dry_coarse_enc, C, LM, nbAvailableBytes,
                                   st->prediction_disabled, &dry_delayedIntra, st->complexity >= 4,
                                   st->loss_rate, empty_channel, fine_quant.data(), coarse_trial_bytes,
                                   allow_successor_coarse_rd, nullptr);
            process_tf_changes<true>(start, end, isTransient, dry_tf.data(), LM, tf_select, &dry_coarse_enc);
            if (ec_tell(&dry_coarse_enc) + 4 <= total_bits)
              ec_enc_icdf(&dry_coarse_enc, std::min(2, input_spread), spread_icdf.data(), 5);
            return ec_tell_frac(&dry_coarse_enc);
          };
          const opus_int32 dry_pre_dyn_tell = run_dry_coarse();
          bool capped_fallback = false;

          if (round0_pre_dyn_tell - dry_pre_dyn_tell >= 160) {
            const auto step_q3 = [&](int b) {
              const int width = C * ((eband5ms[b + 1] - eband5ms[b]) << LM);
              return std::min(width << 3, std::max(48, width));
            };
            auto emitted_requests = energy_stage_offsets;
            bool price_rejected = false;
            int dry_intensity = 0, dry_dual = 0, dry_coded = 0;
            auto eval_dry_alloc = [&](const int* cand_in, int* out_sig, int* out_pul) -> bool {
              alignas(32) unsigned char abuf[1280];
              std::memcpy(abuf, dry_coarse_buf, dry_coarse_enc.storage);
              ec_enc aenc = dry_coarse_enc;
              aenc.buf = abuf;

              alignas(32) std::array<int, nbEBands> aoffs{};
              alignas(32) std::array<int, nbEBands> apul{};
              alignas(32) std::array<int, nbEBands> afq{};
              alignas(32) std::array<int, nbEBands> afp{};
              std::copy_n(cand_in, end, aoffs.data());
              opus_int32 aboost = 0;
              opus_int32 atell = process_celt_dynalloc<true>(&aenc, aoffs, cap, start, end, C, LM,
                                                             total_bits, aboost);
              std::copy_n(aoffs.data(), end, out_sig);
              int atrim = 5;
              if (atell + (6 << 3) <= (total_bits << 3) - aboost) {
                if (analyzed_alloc_trim >= 0) {
                  atrim = analyzed_alloc_trim;
                } else {
                  auto dry_saving = std::get<1>(energy_stage_state);
                  const auto value = alloc_trim_analysis_value(X, bandLogE, end, LM, C, N, &dry_saving,
                                                               analyzed_intensity, equiv_rate, tf_estimate);
                  atrim = std::clamp(static_cast<int>(std::floor(.5f + value)), 0, 10);
                }
                ec_enc_icdf(&aenc, atrim, trim_icdf.data(), 7);
                atell = ec_tell_frac(&aenc);
              }
              const int original_min = ((atell + funded_rounding_frac + aboost + (1 << 6) - 1) >> 6) + 2;
              if (vbr_rate > 0 && !capped_fallback && original_min > unproj_nb) {
                price_rejected = true;
                return false;
              }
              const int amin_allowed = ((atell + funded_rounding_frac + (1 << 6) - 1) >> 6) + 2;
              if (vbr_rate > 0 && (amin_allowed > unproj_nb || aenc.error ||
                                   aenc.offs + aenc.end_offs > static_cast<unsigned>(unproj_nb))) {
                return false;
              }
              if (vbr_rate > 0) {
                shrink_budget(&aenc, unproj_nb);
              }
              int aintensity = transfer_intensity >= 0 ? transfer_intensity : (shared_stereo ? analyzed_intensity : start);
              int adual = tf_basis_dual_stereo;
              int aac_rsv = 0;
              opus_int32 abal = 0;
              dry_coded = clt_compute_allocation<true>(start, end, aoffs.data(), cap.data(), atrim, &aintensity,
                                                       &adual, unproj_nb, isTransient, &aac_rsv, &abal,
                                                       apul.data(), afq.data(), afp.data(), C, LM, &aenc,
                                                       st->lastCodedBands, signal_bandwidth, nullptr,
                                                       dry_err.data());
              if (vbr_rate > 0 && (aenc.error || ec_tell_frac(&aenc) > (unproj_nb << 6)))
                return false;
              dry_intensity = aintensity;
              dry_dual = adual;
              std::copy_n(apul.data(), end, out_pul);
              return true;
            };

            auto no_new_leakage = [&](const int* cand_pul) -> bool {
              for (int j = k0; j < end && j < nbEBands; ++j) {
                if ((funded_haz_mask & (1u << j)) != 0u && !has_pulse(j, cand_pul[j])) {
                  return false;
                }
              }
              return true;
            };

            alignas(32) int base_sig[nbEBands] = {};
            alignas(32) int base_pul[nbEBands] = {};

            bool have_base = eval_dry_alloc(emitted_requests.data(), base_sig, base_pul);
            if (!have_base && price_rejected && vbr_rate > 0 && caller_limited && !upper_exchange_applied) {
              capped_fallback = true;
              for (int b = start; b < end; ++b)
                emitted_requests[b] = std::min(emitted_requests[b], offsets[b] / step_q3(b));
              have_base = eval_dry_alloc(emitted_requests.data(), base_sig, base_pul);
            }
            if (!have_base && price_rejected && vbr_rate > 0 && caller_limited && upper_exchange_applied &&
                energy_stage_tf[end - 1] == 1) {
              for (int k = k0; k < end; ++k)
                if ((proj_mask & (1u << k)) != 0u)
                  project_band(k, 1.0 - 0.25 * b_coef, 0.25 * b_coef);
              if (round0_pre_dyn_tell - run_dry_coarse() >= 160) {
                capped_fallback = true;
                int r0 = -1;
                int r1 = -1;
                const auto rank = [&](int k) {
                  return haz_err[k] / static_cast<double>(step_q3(k));
                };
                for (int k = k0; k < end && k < nbEBands; ++k) {
                  if ((starved_mask & (1u << k)) == 0u || has_pulse(k, pulses[k]))
                    continue;
                  if (r0 < 0 || rank(k) > rank(r0)) {
                    r1 = r0;
                    r0 = k;
                  } else if (r1 < 0 || rank(k) > rank(r1)) {
                    r1 = k;
                  }
                }
                if (r1 >= 0) {
                  const int lo = std::min(r0, r1);
                  alignas(32) int cand_offs[nbEBands] = {};
                  for (int b = start; b < end; ++b)
                    cand_offs[b] = offsets[b] / step_q3(b);
                  for (int b = 4; b < lo; ++b)
                    if ((funded_haz_mask & (1u << b)) == 0u)
                      cand_offs[b] = std::min(cand_offs[b], 1);
                  cand_offs[r0] += 1;
                  cand_offs[r1] += 1;
                  alignas(32) int dry_sig[nbEBands] = {};
                  alignas(32) int dry_pul[nbEBands] = {};
                  bool ok = eval_dry_alloc(cand_offs, dry_sig, dry_pul) && has_pulse(r0, dry_pul[r0]) && has_pulse(r1, dry_pul[r1]) &&
                            dry_pul[0] + dry_pul[1] + dry_pul[2] + dry_pul[3] >= min_b03;
                  for (int b = start; ok && b < end; ++b) {
                    if ((has_pulse(b, pulses[b]) || (funded_haz_mask & (1u << b)) != 0u) && !has_pulse(b, dry_pul[b]))
                      ok = false;
                    if (b >= lo && b != r0 && b != r1 && dry_sig[b] < offsets[b])
                      ok = false;
                  }
                  if (ok && dry_pul[end - 1] >= pulses[end - 1]) {
                    std::copy_n(cand_offs, end, late_proj_offsets.data());
                    late_proj_commit = true;
                  }
                }
              }
            }
            const int base_intensity = dry_intensity, base_dual = dry_dual;
            if (have_base) {
              const int base_b03 = base_pul[0] + base_pul[1] + base_pul[2] + base_pul[3];
              bool direct_rescued = false;
              for (int k = k0; k < end && k < nbEBands; ++k) {
                if ((starved_mask & (1u << k)) != 0u && has_pulse(k, base_pul[k])) {
                  direct_rescued = true;
                  break;
                }
              }
              if (direct_rescued && base_b03 >= min_b03 && no_new_leakage(base_pul)) {
                std::copy_n(emitted_requests.data(), end, late_proj_offsets.data());
                late_proj_commit = true;
              } else {
                int cand_bands[nbEBands] = {};
                double cand_rank[nbEBands] = {};
                int n_viable = 0;
                for (int k = k0; k < end && k < nbEBands; ++k) {
                  if ((starved_mask & (1u << k)) == 0u || energy_stage_offsets[k] <= 0)
                    continue;
                  if (has_pulse(k, base_pul[k]))
                    continue;
                  const int nk = (eband5ms[k + 1] - eband5ms[k]) << LM;
                  const int k1_q3 = static_cast<int>(std::ceil(8.0 * std::log2(2.0 * static_cast<double>(nk))));
                  const int need_q3 = std::max(1, k1_q3 - base_pul[k]);
                  const int step = step_q3(k);
                  const int add_boost = (base_sig[k] < step) ? step : 0;
                  cand_bands[n_viable] = k;
                  cand_rank[n_viable] = haz_err[k] / static_cast<double>(need_q3 + add_boost);
                  n_viable++;
                }
                for (int i = 1; i < n_viable; ++i) {
                  const int kb = cand_bands[i];
                  const double kr = cand_rank[i];
                  int j = i - 1;
                  while (j >= 0 && cand_rank[j] < kr) {
                    cand_bands[j + 1] = cand_bands[j];
                    cand_rank[j + 1] = cand_rank[j];
                    --j;
                  }
                  cand_bands[j + 1] = kb;
                  cand_rank[j + 1] = kr;
                }

                const int max_attempts = std::min(n_viable, 2);
                int memo_donor[9] = {};
                bool memo_ok[9] = {};
                alignas(32) int memo_pul[9][nbEBands] = {};
                for (int attempt = 0; attempt < max_attempts && !late_proj_commit; ++attempt) {
                  const int k = cand_bands[attempt];
                  alignas(32) int cand_offs[nbEBands] = {};
                  std::copy_n(emitted_requests.data(), end, cand_offs);
                  bool shared = attempt > 0;
                  for (int t = 1; t <= 8; ++t) {
                    int best_b = -1;
                    int best_val = 1;
                    for (int b = 4; b < k; ++b) {
                      const int v = cand_offs[b];
                      if (v > best_val || (v == best_val && best_b >= 0 && step_q3(b) > step_q3(best_b))) {
                        best_val = v;
                        best_b = b;
                      }
                    }
                    if (best_b < 0)
                      break;
                    cand_offs[best_b] -= 1;
                    shared = shared && memo_donor[t] == best_b;
                    memo_donor[t] = best_b;

                    alignas(32) int dry_sig[nbEBands] = {};
                    int* const dry_pul = memo_pul[t];
                    if (!shared)
                      memo_ok[t] = eval_dry_alloc(cand_offs, dry_sig, dry_pul);
                    if (!memo_ok[t])
                      continue;
                    const int b03 = dry_pul[0] + dry_pul[1] + dry_pul[2] + dry_pul[3];
                    if (b03 < min_b03)
                      break;
                    if (has_pulse(k, dry_pul[k]) && no_new_leakage(dry_pul)) {
                      std::copy_n(cand_offs, end, late_proj_offsets.data());
                      late_proj_commit = true;
                      break;
                    }
                  }
                }
              }
            }

            if (late_proj_commit && !upper_exchange_applied && uniform_tf_retry == 0 && vbr_rate > 0 && caller_limited &&
                (starved_mask & (1u << (end - 1))) != 0u) {
              const int receiver = end - 1;
              std::array<int, nbEBands> cand{};
              std::copy_n(late_proj_offsets.data(), end, cand.data());
              alignas(32) int prior_sig[nbEBands] = {};
              alignas(32) int prior_pul[nbEBands] = {};
              if (eval_dry_alloc(cand.data(), prior_sig, prior_pul) && !has_pulse(receiver, prior_pul[receiver])) {
                const int prior_intensity = dry_intensity, prior_dual = dry_dual;
                const auto source_power = [&](int b) {
                  return static_cast<double>(bandE[b]) * bandE[b] + static_cast<double>(bandE[nbEBands + b]) * bandE[nbEBands + b];
                };
                const double value = source_power(receiver) / step_q3(receiver);
                int need = step_q3(receiver);
                unsigned donors = 0u;
                auto paid = std::to_array(prior_sig);
                while (need > 0) {
                  int d = -1;
                  for (int b = 4; b < receiver; ++b) {
                    const int quantum = step_q3(b);
                    const int protected_charge = b < prior_intensity && prior_sig[b] >= 2 * quantum ? quantum : 0;
                    if (cand[b] > 0 && paid[b] >= quantum + protected_charge && (funded_haz_mask & (1u << b)) == 0u &&
                        (d < 0 || source_power(b) / paid[b] < source_power(d) / paid[d]))
                      d = b;
                  }
                  if (d < 0 || source_power(d) / paid[d] >= value || step_q3(d) > need)
                    break;
                  need -= step_q3(d);
                  paid[d] -= step_q3(d);
                  --cand[d];
                  donors |= 1u << d;
                }
                if (donors != 0u && need >= 0 && need < step_q3(start)) {
                  ++cand[receiver];
                  alignas(32) int dry_sig[nbEBands] = {};
                  alignas(32) int dry_pul[nbEBands] = {};
                  bool ok = eval_dry_alloc(cand.data(), dry_sig, dry_pul) && dry_dual == prior_dual &&
                            dry_intensity == prior_intensity && has_pulse(receiver, dry_pul[receiver]);
                  for (int b = start; ok && b < end; ++b)
                    if ((donors & (1u << b)) == 0u && has_pulse(b, prior_pul[b]) && !has_pulse(b, dry_pul[b]))
                      ok = false;
                  if (ok && dry_pul[0] + dry_pul[1] + dry_pul[2] + dry_pul[3] >=
                                prior_pul[0] + prior_pul[1] + prior_pul[2] + prior_pul[3]) {
                    std::copy_n(cand.data(), end, late_proj_offsets.data());
                  }
                }
              }
            }
            if (!late_proj_commit && have_base && uniform_tf_retry == 0 && vbr_rate > 0 && caller_limited) {
              std::array<double, nbEBands> src_p{};
              for (int b = start; b < end; ++b)
                src_p[b] = static_cast<double>(bandE[b]) * bandE[b] + static_cast<double>(bandE[nbEBands + b]) * bandE[nbEBands + b];
              int r0 = -1, r1 = -1;
              for (int k = k0; k < end; ++k) {
                if ((starved_mask & (1u << k)) == 0u || has_pulse(k, base_pul[k]))
                  continue;
                if (r0 < 0 || haz_err[k] / step_q3(k) > haz_err[r0] / step_q3(r0)) {
                  r1 = r0;
                  r0 = k;
                } else if (r1 < 0 || haz_err[k] / step_q3(k) > haz_err[r1] / step_q3(r1)) {
                  r1 = k;
                }
              }
              if (r0 >= 0 && r1 >= 0 && late_peaks[r0] != 0 && late_peaks[r0] == late_peaks[r1] &&
                  (r0 == end - 1 || r1 == end - 1)) {
                const double worth = std::min(src_p[r0] / step_q3(r0), src_p[r1] / step_q3(r1));
                int need = step_q3(r0) + step_q3(r1);
                auto cand = emitted_requests;
                unsigned donors = 0u;
                while (need > 0) {
                  int d = -1;
                  for (int b = 4; b < std::min(r0, r1); ++b)
                    if (cand[b] > 0 && base_sig[b] > 0 && (funded_haz_mask & (1u << b)) == 0u &&
                        (d < 0 || src_p[b] / base_sig[b] < src_p[d] / base_sig[d]))
                      d = b;
                  if (d < 0 || src_p[d] / base_sig[d] >= worth)
                    break;
                  need -= base_sig[d];
                  cand[d] = 0;
                  donors |= 1u << d;
                }
                if (donors != 0u && need >= 0 && need < step_q3(start)) {
                  ++cand[r0];
                  ++cand[r1];
                  alignas(32) int dry_sig[nbEBands] = {};
                  alignas(32) int dry_pul[nbEBands] = {};
                  const bool saved_price_rejected = price_rejected;
                  bool ok = eval_dry_alloc(cand.data(), dry_sig, dry_pul) && dry_dual == base_dual &&
                            dry_intensity >= base_intensity && has_pulse(r0, dry_pul[r0]) &&
                            has_pulse(r1, dry_pul[r1]) &&
                            dry_pul[0] + dry_pul[1] + dry_pul[2] + dry_pul[3] >= min_b03;
                  price_rejected = saved_price_rejected;
                  for (int b = start; ok && b < end; ++b)
                    if ((donors & (1u << b)) == 0u &&
                        (has_pulse(b, base_pul[b]) || (funded_haz_mask & (1u << b)) != 0u) &&
                        !has_pulse(b, dry_pul[b]))
                      ok = false;
                  if (ok) {
                    std::copy_n(cand.data(), end, late_proj_offsets.data());
                    late_proj_commit = true;
                    late_pair_intensity = st->intensity;
                  }
                }
              }
            }

            if (!late_proj_commit && have_base && capped_fallback && uniform_tf_retry == 0 &&
                codedBands == st->intensity && codedBands > 4 && codedBands < end &&
                (starved_mask & (1u << (end - 1))) && late_peaks[end - 1]) {
              const int first_folded = codedBands;
              const int width = eband5ms[first_folded + 1] - eband5ms[first_folded];
              const auto density = [&](int band) {
                const double left = bandE[band], right = bandE[nbEBands + band];
                return (left * left + right * right) / (eband5ms[band + 1] - eband5ms[band]);
              };
              int source = first_folded;
              bool stronger = true;
              const double target = density(first_folded);
              while (source > start && eband5ms[first_folded] - eband5ms[source] < width)
                stronger &= target > density(--source);

              const auto late_attack = [&] {
                const int ear = bandE[first_folded] >= bandE[nbEBands + first_folded] ? 0 : 1;
                const auto* x = X + ear * N + (eband5ms[first_folded] << LM);
                double energy[8] = {};
                for (int j = 0; j < (width << LM); ++j)
                  energy[j % B] += static_cast<double>(x[j]) * x[j];
                const double total = std::accumulate(energy, energy + B, 0.0);
                return energy[0] + energy[1] <= 0.08 * total &&
                       energy[B - 2] + energy[B - 1] > 0.5 * total &&
                       std::min(energy[B - 2], energy[B - 1]) * B > total;
              };
              int donor = -1;
              const int step = step_q3(first_folded);
              if (stronger && late_attack()) {
                for (int b = 4; b < source; ++b)
                  if (step_q3(b) == step && offsets[b] >= 2 * step && (donor < 0 || offsets[b] > offsets[donor]))
                    donor = b;
              }
              if (donor >= 0) {
                std::array<int, nbEBands> requests{};
                for (int b = start; b < first_folded; ++b)
                  requests[b] = offsets[b] / step_q3(b);
                std::swap(requests[first_folded], requests[donor]);
                std::copy_n(bandLogE, C * nbEBands, late_proj_bandLogE.data());
                run_dry_coarse();
                transfer_intensity = st->intensity;
                alignas(32) int sig[nbEBands] = {}, pul[nbEBands] = {};
                if (eval_dry_alloc(requests.data(), sig, pul) && dry_intensity == st->intensity &&
                    dry_dual == dual_stereo && dry_coded > first_folded && sig[first_folded] >= step &&
                    pul[first_folded] >= (width << (LM + 3)) && has_pulse(first_folded, pul[first_folded]) &&
                    pul[0] + pul[1] + pul[2] + pul[3] >= min_b03) {
                  std::copy_n(requests.data(), end, late_proj_offsets.data());
                  late_proj_commit = true;
                } else {
                  transfer_intensity = -1;
                }
              }
            }
            if (!late_proj_commit && price_rejected && uniform_tf_retry == 0 &&
                caller_limited && tf_select == 1 &&
                std::any_of(energy_stage_tf.data(), energy_stage_tf.data() + end, [](int tf) {
                  return tf != 0;
                }))
              uniform_tf_retry = 1;
          }

          if (late_proj_commit) {
            late_proj_unproj_nb = unproj_nb;
            late_proj_unproj_vbr = std::make_tuple(st->vbr_reservoir, st->vbr_drift, st->vbr_offset,
                                                   st->vbr_count, st->vbr_drift_resid);
            round0_coded = codedBands;
            restore_energy_stage();
            continue;
          }
        }
      }
    }
    if (energy_round != 0)
      break;
    bool energy_needs_refinement = false;
    for (int channel = 0; channel < C; ++channel) {
      for (int band = start; band < end; ++band) {
        const int index = channel * nbEBands + band;
        const int width = fine_quant[band];
        energy_needs_refinement |= width > 0 && error[index] + celt_coarse_fine_power_rounding[width] >= 1.f;
      }
    }
    if (uniform_tf_retry == 1 || uniform_tf_retry == 2) {
      std::swap_ranges(native_tf.begin(), native_tf.begin() + end, energy_stage_tf.begin());
      std::swap_ranges(native_fine.begin(), native_fine.begin() + end, fine_quant.begin());
      if (uniform_tf_retry == 1) {
        if (energy_needs_refinement && dual_stereo && st->intensity > fold_anchor + 1 &&
            codedBands > st->intensity && codedBands < end && tf_res[fold_anchor] > 0 && offsets[fold_anchor]) {
          constexpr int width = (eband5ms[fold_anchor + 1] - eband5ms[fold_anchor]) << 3;
          constexpr int step = (6 << 3) / 2;
          const int budget = pulses[fold_anchor];
          if (budget >= width * 4 && budget <= width * 8 - step) {
            const int needed = (width * 8 - budget) / step + 1;
            const auto power = [&](int b) {
              return bandE[b] * bandE[b] + bandE[b + nbEBands] * bandE[b + nbEBands];
            };
            for (int b = 0; b < fold_anchor; ++b)
              if (energy_stage_offsets[b] >= needed && (fold_donor < 0 || power(b) < power(fold_donor)))
                fold_donor = b;
            if (fold_donor >= 0 && power(fold_anchor) > 16.f * power(fold_donor))
              fold_boost = needed;
          }
        }
        native_refinement = energy_needs_refinement;
        round0_coded = codedBands;
      }
      ++uniform_tf_retry;
      restore_energy_stage();
      if (uniform_tf_retry == 2 || !native_refinement)
        energy_round = -1;
      continue;
    }
    if (!energy_needs_refinement)
      break;
    round0_coded = codedBands;
    restore_energy_stage();
  }
  const int hist_coded = (upper_exchange_applied && upper_exchange_stock_coded > 0) ? upper_exchange_stock_coded : codedBands;
  st->lastCodedBands =
      static_cast<opus_uint8>(st->lastCodedBands ? std::clamp(hist_coded, st->lastCodedBands - 1, st->lastCodedBands + 1) : hist_coded);

  st->intensity_history = track_stereo_intensity ? requested_intensity : st->intensity;
  process_fine_energy<true, false>(start, end, oldBandE, error, fine_quant.data(), nullptr, static_cast<opus_int32>(enc->storage * 8) - ec_tell(enc), enc, C);

  constexpr int upper_width = 8 * (eband5ms[nbEBands] - eband5ms[nbEBands - 1]);
  if (C == 2 && LM == 3 && shortBlocks == 8 && start == 0 && end == nbEBands && !hybrid && !silence &&
      (codedBands < end || pulses[end - 1] < 2 * upper_width))
    celt_shape_fold_sources(X, N, bandE, codedBands, pulses.data(), attack);

  const auto quantise_bands = [&](celt_norm* Y, mono_fold_plan* mono_plan) {
    quant_all_bands(1, start, end, X, Y, nullptr, bandE, pulses.data(), shortBlocks, spread_decision, dual_stereo,
                    st->intensity, tf_res.data(), nbCompressedBytes * (8 << 3) - anti_collapse_rsv, balance, enc, LM, codedBands, nullptr,
                    0, oldBandE, mono_plan, attack.quiet ? &attack : nullptr);
  };
  if (C == 1) {
    energy_stage_coder = *enc;
    std::memcpy(energy_stage_buffer.data(), enc->buf, enc->storage);
    copy_n_items(X, static_cast<std::size_t>(N), X + N);
    unsigned protect_mask = 0;
    for (int pass = 0;; ++pass) {
      mono_fold_plan plan{protect_mask};
      quantise_bands(nullptr, &plan);
      if (plan.needed_mask == 0 || pass == 2)
        break;
      protect_mask = pass == 0 ? plan.needed_mask : (1U << end) - 1;
      *enc = energy_stage_coder;
      std::memcpy(enc->buf, energy_stage_buffer.data(), enc->storage);
      copy_n_items(X + N, static_cast<std::size_t>(N), X);
    }
  } else {
    quantise_bands(X + N, nullptr);
  }
  if (late_pair_intensity >= 0)
    st->intensity = late_pair_intensity;
  if (anti_collapse_rsv > 0) {
    ec_enc_bits(enc, st->consec_transient < 2 && !upper_exchange_atom_applied, 1);
  }
  process_fine_energy<true, true>(start, end, oldBandE, error, fine_quant.data(), fine_priority.data(), nbCompressedBytes * 8 - ec_tell(enc), enc, C);

  zero_n_items(energyError, static_cast<std::size_t>(nbEBands * CC));
  for (int c = 0; c < C; ++c) {
    auto* band = oldBandE + c * nbEBands;
    std::fill_n(band, static_cast<std::size_t>(start), 0.f);
    std::fill_n(band + end, static_cast<std::size_t>(nbEBands - end), 0.f);
    for (int i = start; i < end; ++i) {

      energyError[c * nbEBands + i] = std::clamp(error[c * nbEBands + i], -0.5f, 0.5f);
      if (silence)
        band[i] = -(28.f);
    }
  }
  if (CC == 2 && C == 1)
    copy_n_items(oldBandE, static_cast<std::size_t>(nbEBands), oldBandE + nbEBands);
  st->prefilter_period = static_cast<opus_uint16>(prefilter.pitch_index);
  st->prefilter_gain = prefilter.gain;
  st->consec_transient = isTransient || !transient_enabled ? st->consec_transient + (st->consec_transient < 2) : 0;
  st->rng = enc->rng;
  enc->nbits_total += static_cast<opus_uint32>(funded_bytes * 8);
  ec_enc_done(enc);
  if (enc->error)
    return -3;
  if (upper_exchange_applied && signal_bw_main && !hybrid && !silence && vbr_rate > 0 && st->constrained_vbr && start == 0) {
    st->coarse_rd_succ_lm = static_cast<opus_uint8>(LM + 1);
    st->coarse_rd_succ_end = static_cast<opus_uint8>(end);
    st->coarse_rd_succ_c = static_cast<opus_uint8>(C);
  }
  return nbCompressedBytes + funded_bytes;
}

static void celt_encoder_reset_state(CeltEncoderInternal* st) {
  static_assert(std::is_standard_layout_v<CeltEncoderInternal>);
  st->prefilter_history_valid = false;
  zero_object_tail(*st, offsetof(CeltEncoderInternal, rng));
  zero_n_items(celt_storage(st), celt_encoder_storage_count(st->channels));

  std::fill_n(st->signal_bw_retained, signal_bw_retained_bands, signal_bw_retained_inactive);
  st->delayedIntra = 1;
}

constexpr int celt_decode_buffer_size = 2048, celt_lpc_order = 24, celt_decoder_energy_channel_count = 2;
constexpr int celt_decoder_channel_storage = celt_decode_buffer_size + celt_default_overlap;
[[nodiscard]] static constexpr auto celt_decoder_storage_count(int channels) noexcept -> std::size_t {
  return static_cast<std::size_t>(channels) * (celt_decoder_channel_storage + celt_default_nb_ebands + celt_lpc_order) +
         3 * celt_decoder_energy_channel_count * celt_default_nb_ebands;
}

struct celt_decoder_views {
  std::array<celt_sig*, 2> decode_mem{}, out_syn{};
  celt_glog *oldBandE, *oldLogE, *oldLogE2, *backgroundLogE;
  opus_val16* lpc;
};

[[nodiscard]] static auto make_celt_decoder_views(CeltDecoderInternal* st, int N) noexcept -> celt_decoder_views {
  constexpr int band_count = celt_decoder_energy_channel_count * celt_default_nb_ebands;
  auto* const decode_storage = celt_storage(st);
  celt_decoder_views views;
  for (int channel = 0; channel < st->channels; ++channel) {
    views.decode_mem[channel] = decode_storage + channel * celt_decoder_channel_storage;
    views.out_syn[channel] = views.decode_mem[channel] + celt_decode_buffer_size - N;
  }
  views.oldBandE = reinterpret_cast<celt_glog*>(decode_storage + celt_decoder_channel_storage * st->channels);
  views.oldLogE = views.oldBandE + band_count;
  views.oldLogE2 = views.oldLogE + band_count;
  views.backgroundLogE = views.oldLogE2 + band_count;
  views.lpc = reinterpret_cast<opus_val16*>(views.backgroundLogE + st->channels * celt_default_nb_ebands);
  return views;
}

static void celt_decoder_reset_state(CeltDecoderInternal* st) {
  static_assert(std::is_standard_layout_v<CeltDecoderInternal>);
  zero_object_tail(*st, offsetof(CeltDecoderInternal, last_pitch_index));
  zero_n_items(celt_storage(st), celt_decoder_storage_count(st->channels));
  const auto decoder = make_celt_decoder_views(st, 0);
  std::fill(decoder.oldLogE, decoder.backgroundLogE, -(28.f));
  st->skip_plc = 1;
}

template <class State>
static void celt_init(State* st, opus_int32 sampling_rate, int channels, std::size_t samples) {
  *st = {};
  std::uninitialized_default_construct_n(celt_storage(st), samples);
  st->channels = channels;
  if constexpr (std::same_as<State, CeltEncoderInternal>) {
    st->upsample = 48000 / sampling_rate;
    celt_encoder_reset_state(st);
  } else {
    st->downsample = 48000 / sampling_rate;
    celt_decoder_reset_state(st);
  }
}

template <bool Accumulate, typename Sample> static inline void deemphasis_output(Sample& out, celt_sig sample) noexcept {
  if constexpr (std::same_as<Sample, opus_int16>) {
    out = static_cast<opus_int16>(pcm_float2int(std::clamp(sample, -32768.f, 32767.f)));
  } else if constexpr (Accumulate) {
    out += signal_to_float_pcm(sample);
  } else {
    out = signal_to_float_pcm(sample);
  }
}

template <typename Sample, bool Accumulate = false> static void deemphasis(celt_sig* const* in, Sample* pcm, int N, int C, int downsample, celt_sig* mem) {
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
  if (C == 2
#if defined(OPUSCPP_SIMD_NEON)
      && opuscpp_simd::finite_samples(mem, 2) && opuscpp_simd::finite_samples(in[0], N) && opuscpp_simd::finite_samples(in[1], N)
#endif
  ) {
    celt_sig left_mem = mem[0], right_mem = mem[1];
    const auto* left = in[0];
    const auto* right = in[1];
    int output = 0;
    int next_output = 0;
    int j = 0;
#if defined(OPUSCPP_SIMD_NEON) && defined(__clang__)
    if constexpr (std::is_same_v<Sample, opus_int16>) {
      if (downsample == 1) {
        auto previous = vld1_f32(mem);
        const auto minimum = vdupq_n_f32(-32768.f);
        const auto maximum = vdupq_n_f32(32767.f);
        const auto magic_bits = vdupq_n_s32(0x4b400000);
        const auto apply = [&](int k) {
          const float32x2_t input{left[k], right[k]};
          const auto sample = input + 1e-30f + previous;
          previous = celt_preemphasis[0] * sample;
          return sample;
        };
        for (; j + 1 < N; j += 2) {
          const auto a = apply(j);
          const auto b = apply(j + 1);
          const auto stereo = vcombine_f32(a, b);
          auto clamped = vbslq_f32(vcltq_f32(stereo, minimum), minimum, stereo);
          clamped = vbslq_f32(vcgtq_f32(clamped, maximum), maximum, clamped);
          const auto integer = vsubq_s32(vreinterpretq_s32_f32(clamped + 12582912.f), magic_bits);
          vst1_s16(pcm + 2 * j, vmovn_s32(integer));
        }
        left_mem = vget_lane_f32(previous, 0);
        right_mem = vget_lane_f32(previous, 1);
        output = 2 * j;
        next_output = j;
      }
    }
#endif
    for (; j < N; ++j) {
      const celt_sig left_sample = left[j] + 1e-30f + left_mem;
      const celt_sig right_sample = right[j] + 1e-30f + right_mem;
      left_mem = celt_preemphasis[0] * left_sample;
      right_mem = celt_preemphasis[0] * right_sample;
      if (j == next_output) {
        deemphasis_output<Accumulate>(pcm[output], left_sample);
        deemphasis_output<Accumulate>(pcm[output + 1], right_sample);
        output += 2;
        next_output += downsample;
      }
    }
    mem[0] = zero_tiny_float_mem(left_mem);
    mem[1] = zero_tiny_float_mem(right_mem);
    return;
  }
#endif
  for (int c = 0; c < C; ++c) {
    celt_sig m = mem[c];
    const auto* x = in[c];
    int output = c;
    int next_output = 0;
    for (int j = 0; j < N; ++j) {
      const celt_sig sample = x[j] + 1e-30f + m;
      m = celt_preemphasis[0] * sample;
      if (j == next_output) {
        deemphasis_output<Accumulate>(pcm[output], sample);
        output += C;
        next_output += downsample;
      }
    }
    mem[c] = zero_tiny_float_mem(m);
  }
}

static void deemphasis_add(celt_sig* const* in, opus_res* pcm, opus_res* scratch, int N, int C, int downsample, celt_sig* mem, int samples) {
  if (FLT_EVAL_METHOD == 0 && samples != 0) {
    deemphasis<opus_res, true>(in, pcm, N, C, downsample, mem);
    return;
  }
  deemphasis(in, scratch, N, C, downsample, mem);
  for (int i = 0; i < samples; ++i) {
    pcm[i] += scratch[i];
  }
}

static void celt_synthesis(celt_norm* X, celt_sig* const* out_syn, celt_glog* oldBandE, int start, int effEnd, int C, int CC, int isTransient, int LM, int downsample, int silence) {
  const int N = celt_short_mdct_size << LM;
  const int M = 1 << LM;
  const int B = isTransient ? M : 1;
  const int shift = isTransient ? celt_max_lm : celt_max_lm - LM;
  auto* freq1 = X + N;
  const int bound = C == 2 ? denormalise_bands<2>({X, freq1}, {oldBandE, oldBandE + celt_default_nb_ebands}, start, effEnd, M, downsample, silence) : denormalise_bands<1>({X}, {oldBandE}, start, effEnd, M, downsample, silence);
  const int live_bins = C == 2 && CC == 2 ? bound : -1;
  if (C > CC) {
    for (int i = 0; i < N; i++) {
      X[i] = (((.5f * (X[i]))) + ((.5f * (freq1[i]))));
    }
  }
  for (int c = 0; c < std::min(C, CC); ++c) {
    for (int b = 0; b < B; b++) {
      clt_mdct_backward_c(&X[c * N + b], out_syn[c] + celt_short_mdct_size * b, C < CC ? out_syn[1] + celt_short_mdct_size * b : nullptr,
                          shift, B, live_bins);
    }
  }
}

constexpr int celt_plc_max_period = 1024;
static_assert(celt_plc_max_period >= celt_decode_buffer_size / 2 &&
              celt_plc_max_period <= celt_max_channels * celt_max_frame_samples);
constexpr int celt_plc_max_pitch_period = 720;
static void _celt_lpc(opus_val16* _lpc, const opus_val32* ac, int p) {
  opus_val32 error = ac[0];
  float* lpc = _lpc;
  zero_n_items(lpc, static_cast<std::size_t>(p));
  if (ac[0] > 1e-10f) {
    for (int i = 0; i < p; i++) {
      opus_val32 rr = 0;
      for (int j = 0; j < i; j++) {
        rr += ((lpc[j]) * (ac[i - j]));
      }
      rr += (ac[i + 1]);
      const opus_val32 r = -(static_cast<float>((rr)) / (error));
      lpc[i] = r;
      for (int j = 0; j < (i + 1) >> 1; j++) {
        const opus_val32 tmp1 = lpc[j];
        const opus_val32 tmp2 = lpc[i - 1 - j];
        lpc[j] = tmp1 + r * tmp2;
        lpc[i - 1 - j] = tmp2 + r * tmp1;
      }
      error -= r * r * error;
      if (error <= .001f * ac[0]) {
        break;
      }
    }
  }
}

static std::array<opus_val32, 2> celt_fir_c(const opus_val16* x, const opus_val16* num, opus_val16* y, int N) {
  std::array<opus_val16, celt_lpc_order> rnum;
  std::reverse_copy(num, num + celt_lpc_order, rnum.begin());
  int i = 0;
  for (; i < N - 3; i += 4) {
    std::array<opus_val32, 4> sum{x[i], x[i + 1], x[i + 2], x[i + 3]};
    xcorr_kernel_c(rnum.data(), x + i - celt_lpc_order, sum, celt_lpc_order);
    std::copy(sum.begin(), sum.end(), y + i);
  }
  for (; i < N; ++i) {
    opus_val32 sum = x[i];
    for (int j = 0; j < celt_lpc_order; ++j) {
      sum += static_cast<opus_val32>(rnum[j]) * static_cast<opus_val32>(x[i + j - celt_lpc_order]);
    }
    y[i] = sum;
  }
  std::array<opus_val32, 2> energy{1, 1};
  for (int k = N & 1; k < N; ++k) {
    energy[k < N - (N >> 1) ? 1 : 0] += static_cast<opus_val32>(y[k]) * static_cast<opus_val32>(y[k]);
  }
  return energy;
}

template <typename Excitation>
static opus_val32 celt_iir(Excitation&& excitation, const opus_val16* den, opus_val32* _y, int N) {
  std::array<opus_val16, celt_lpc_order> rden;
  std::array<opus_val16, 2 * celt_lpc_order> y;
  std::reverse_copy(den, den + celt_lpc_order, rden.begin());
  for (int index = 0; index < celt_lpc_order; ++index) {
    y[index] = -_y[index - celt_lpc_order];
    y[index + celt_lpc_order] = y[index];
  }
  opus_val32 reconstruction_energy = 0;
  int pos = 0;
  for (int i = 0; i < N - 3; i += 4) {
    auto* history = y.data() + pos;
    zero_n_items(history + celt_lpc_order, 4);
    std::array<opus_val32, 4> sum;
    sum[0] = excitation(i);
    sum[1] = excitation(i + 1);
    sum[2] = excitation(i + 2);
    sum[3] = excitation(i + 3);
    xcorr_kernel_c(rden.data(), history, sum, celt_lpc_order);
    history[celt_lpc_order] = -(sum[0]);
    _y[i] = sum[0];
    sum[1] = ((sum[1]) + static_cast<opus_val32>(history[celt_lpc_order]) * static_cast<opus_val32>(den[0]));
    history[celt_lpc_order + 1] = -(sum[1]);
    _y[i + 1] = sum[1];
    sum[2] = ((sum[2]) + static_cast<opus_val32>(history[celt_lpc_order + 1]) * static_cast<opus_val32>(den[0]));
    sum[2] = ((sum[2]) + static_cast<opus_val32>(history[celt_lpc_order]) * static_cast<opus_val32>(den[1]));
    history[celt_lpc_order + 2] = -(sum[2]);
    _y[i + 2] = sum[2];
    sum[3] = ((sum[3]) + static_cast<opus_val32>(history[celt_lpc_order + 2]) * static_cast<opus_val32>(den[0]));
    sum[3] = ((sum[3]) + static_cast<opus_val32>(history[celt_lpc_order + 1]) * static_cast<opus_val32>(den[1]));
    sum[3] = ((sum[3]) + static_cast<opus_val32>(history[celt_lpc_order]) * static_cast<opus_val32>(den[2]));
    history[celt_lpc_order + 3] = -(sum[3]);
    _y[i + 3] = sum[3];
    for (int lane = 0; lane < 4; ++lane) {
      const auto sample = _y[i + lane];
      reconstruction_energy += static_cast<opus_val32>(sample) * static_cast<opus_val32>(sample);
    }
    copy_n_items(history + celt_lpc_order, 4, history);
    pos += 4;
    if (pos == celt_lpc_order)
      pos = 0;
  }
  return reconstruction_energy;
}

static void _celt_autocorr(const opus_val16* x, opus_val32* ac, const celt_coef* window, int overlap, int lag, int n) {
  const int fastN = n - lag;
  auto accumulate = [&](const opus_val16* input) {
    celt_pitch_xcorr(input, input, ac, fastN, lag + 1);
    for (int k = 0; k <= lag; ++k) {
      opus_val32 tail = 0;
      for (int i = k + fastN; i < n; ++i) {
        tail += input[i] * input[i - k];
      }
      ac[k] += tail;
    }
  };
  if (overlap == 0) {
    accumulate(x);
    return;
  }

  std::array<opus_val16, celt_plc_max_period> windowed_storage;
  copy_n_items(x, static_cast<std::size_t>(n), windowed_storage.data());
  for (int i = 0; i < overlap; ++i) {
    const opus_val16 weight = window[i];
    windowed_storage[i] = x[i] * weight;
    windowed_storage[n - i - 1] = x[n - i - 1] * weight;
  }
  accumulate(windowed_storage.data());
}

static void celt_fir5(opus_val16* x, const opus_val16* num, int N) {
  const opus_val16 num0 = num[0];
  const opus_val16 num1 = num[1];
  const opus_val16 num2 = num[2];
  const opus_val16 num3 = num[3];
  const opus_val16 num4 = num[4];
  opus_val32 mem0 = 0;
  opus_val32 mem1 = 0;
  opus_val32 mem2 = 0;
  opus_val32 mem3 = 0;
  opus_val32 mem4 = 0;
  for (int i = 0; i < N; i++) {
    opus_val32 sum = ((x[i]));
    sum = ((sum) + static_cast<opus_val32>(num0) * (mem0));
    sum = ((sum) + static_cast<opus_val32>(num1) * (mem1));
    sum = ((sum) + static_cast<opus_val32>(num2) * (mem2));
    sum = ((sum) + static_cast<opus_val32>(num3) * (mem3));
    sum = ((sum) + static_cast<opus_val32>(num4) * (mem4));
    mem4 = mem3;
    mem3 = mem2;
    mem2 = mem1;
    mem1 = mem0;
    mem0 = x[i];
    x[i] = (sum);
  }
}

static void pitch_whiten(opus_val16* x_lp, int len) {
  std::array<opus_val32, 5> ac{};
  opus_val16 tmp = 1.0f;
  std::array<opus_val16, 4> lpc{};
  std::array<opus_val16, 5> lpc2{};
  opus_val16 c1 = (.8f);
  _celt_autocorr(x_lp, ac.data(), nullptr, 0, 4, len);
  ac[0] *= 1.0001f;
  for (int i = 1; i <= 4; i++) {
    ac[i] -= ac[i] * (.008f * i) * (.008f * i);
  }
  _celt_lpc(lpc.data(), ac.data(), 4);
  for (int i = 0; i < 4; i++) {
    tmp = (((.9f)) * (tmp));
    lpc[i] = ((lpc[i]) * (tmp));
  }
  lpc2[0] = lpc[0] + (.8f);
  lpc2[1] = lpc[1] + ((c1) * (lpc[0]));
  lpc2[2] = lpc[2] + ((c1) * (lpc[1]));
  lpc2[3] = lpc[3] + ((c1) * (lpc[2]));
  lpc2[4] = ((c1) * (lpc[3]));
  celt_fir5(x_lp, lpc2.data(), len);
}

static void celt_slide_decode_history(CeltDecoderInternal* st, const celt_decoder_views& decoder, int N, opus_val32* etmp) {
  constexpr auto overlap = celt_default_overlap;
  constexpr auto H = celt_decode_buffer_size;
  for (int channel = 0; channel < st->channels; ++channel) {
    auto* stored = decoder.decode_mem[channel];
    if (st->last_frame_type == 3) {
      comb_filter(etmp, stored + H, st->postfilter_period_old, st->postfilter_period, overlap,
                  -st->postfilter_gain_old, -st->postfilter_gain, st->postfilter_tapset_old, st->postfilter_tapset, 0);
      for (int i = 0; i < overlap / 2; ++i)
        stored[H + i] =
            (celt_tables.window[i] * etmp[overlap - 1 - i]) + (celt_tables.window[overlap - i - 1] * etmp[i]);
    }
    move_n_items(stored + N, static_cast<std::size_t>(H - N + overlap / 2), stored);
  }
}

static void celt_apply_postfilter(CeltDecoderInternal* st, celt_sig* const* out_syn, int N, int LM, int target_period, opus_val16 target_gain, int target_tapset) {
  const bool zero_gains = st->postfilter_gain_old == 0 && st->postfilter_gain == 0 && target_gain == 0;
  const int period = std::max<int>(st->postfilter_period, 15);
  if (!zero_gains) {
    for (int channel = 0; channel < st->channels; ++channel) {
      comb_filter(out_syn[channel], out_syn[channel], st->postfilter_period_old, period, celt_short_mdct_size,
                  st->postfilter_gain_old, st->postfilter_gain, st->postfilter_tapset_old, st->postfilter_tapset,
                  celt_default_overlap);
      if (LM != 0)
        comb_filter(out_syn[channel] + celt_short_mdct_size, out_syn[channel] + celt_short_mdct_size, period, target_period,
                    N - celt_short_mdct_size, st->postfilter_gain, target_gain, st->postfilter_tapset, target_tapset,
                    celt_default_overlap);
    }
  }
  const bool retain_previous = !zero_gains && LM == 0;
  st->postfilter_period_old = retain_previous ? period : target_period;
  st->postfilter_gain_old = retain_previous ? st->postfilter_gain : target_gain;
  st->postfilter_tapset_old = retain_previous ? st->postfilter_tapset : target_tapset;
  st->postfilter_period = target_period;
  st->postfilter_gain = target_gain;
  st->postfilter_tapset = target_tapset;
}

static void celt_plc_extrapolate_channel(celt_sig* buf, opus_val16* lpc, int N, int pitch_index, int exc_length, opus_val16 fade, bool update_lpc, opus_val16* exc) {
  constexpr int history_size = celt_decode_buffer_size;
  opus_val16 decay, attenuation;
  opus_val32 S1 = 0;
  if (update_lpc) {
    std::array<opus_val32, celt_lpc_order + 1> ac;
    _celt_autocorr(buf + history_size - celt_plc_max_period, ac.data(), celt_tables.window.data(), celt_default_overlap, celt_lpc_order, celt_plc_max_period);
    ac[0] *= 1.0001f;
    for (int i = 1; i <= celt_lpc_order; ++i) {
      ac[i] -= ac[i] * (0.008f * 0.008f) * i * i;
    }
    _celt_lpc(lpc, ac.data(), celt_lpc_order);
  }
  const auto safe_exc_length = std::max(exc_length, 0);
  const auto residual_energy = celt_fir_c(buf + history_size - safe_exc_length, lpc, exc + celt_plc_max_period - safe_exc_length, safe_exc_length);
  {
    opus_val32 E1 = residual_energy[0], E2 = residual_energy[1];
    E1 = std::min(E1, E2);
    decay = static_cast<opus_val16>(std::sqrt(static_cast<float>(E1) / E2));
  }
  const auto* original_pitch = buf + history_size - pitch_index;
  for (int i = 0, j = 0; i < N + celt_default_overlap; ++i, ++j) {
    if (j >= pitch_index) {
      j -= pitch_index;
    }
    const auto sample = original_pitch[j];
    S1 += static_cast<opus_val32>(sample) * static_cast<opus_val32>(sample);
  }
  move_n_items(buf + N, static_cast<std::size_t>(history_size - N), buf);
  const auto extrapolation_offset = celt_plc_max_period - pitch_index, extrapolation_len = N + celt_default_overlap;
  attenuation = fade * decay;
  int excitation_phase = 0;
  const auto excitation = [&](int) noexcept -> opus_val32 {
    if (excitation_phase >= pitch_index) {
      excitation_phase -= pitch_index;
      attenuation *= decay;
    }
    const opus_val32 sample = attenuation * exc[extrapolation_offset + excitation_phase];
    ++excitation_phase;
    return sample;
  };
  {
    const opus_val32 S2 = celt_iir(excitation, lpc, buf + history_size - N, extrapolation_len);
    if (!(S1 > 0.2f * S2)) {
      zero_n_items(buf + history_size - N, static_cast<std::size_t>(extrapolation_len));
    } else if (S1 < S2) {
      const auto ratio = static_cast<opus_val16>(std::sqrt(static_cast<float>(S1 + 1) / (S2 + 1)));
      for (int i = 0; i < extrapolation_len; ++i) {
        buf[history_size - N + i] *= i < celt_default_overlap ? 1.0f - celt_tables.window[i] * (1.0f - ratio) : ratio;
      }
    }
  }
}

static inline int celt_plc_pitch_search(CeltDecoderInternal* st, const celt_decoder_views& decoder, opus_val16* lp_pitch_buf) {
  auto fill_channel = [&]<bool Accumulate>(int channel) {
    const auto* raw = decoder.decode_mem[channel];
    const celt_sig first = .25f * raw[1] + .5f * raw[0];
    if constexpr (!Accumulate)
      lp_pitch_buf[0] = first;
    else
      lp_pitch_buf[0] += first;
    for (int i = 1; i < celt_decode_buffer_size / 2; ++i) {
      const auto value = .25f * raw[2 * i - 1] + .25f * raw[2 * i + 1] + .5f * raw[2 * i];
      if constexpr (!Accumulate)
        lp_pitch_buf[i] = value;
      else
        lp_pitch_buf[i] += value;
    }
  };
  fill_channel.template operator()<false>(0);
  if (st->channels == 2)
    fill_channel.template operator()<true>(1);
  pitch_whiten(lp_pitch_buf, celt_decode_buffer_size >> 1);
  return celt_plc_max_pitch_period - pitch_search(lp_pitch_buf, celt_plc_max_pitch_period / 2,
                                                  celt_decode_buffer_size - celt_plc_max_pitch_period, celt_plc_max_pitch_period - 100);
}

static void celt_decode_lost(CeltDecoderInternal* st, int N, int LM, const celt_decoder_views& decoder, celt_norm* scratch) {
  const int C = st->channels;
  constexpr int nbEBands = celt_default_nb_ebands;
  auto *oldBandE = decoder.oldBandE, *backgroundLogE = decoder.backgroundLogE, *lpc = decoder.lpc;
  const int loss_duration = st->loss_duration;
  const int start = st->start;
  const bool use_noise_fill = loss_duration >= 40 || start != 0 || st->skip_plc;
  if (use_noise_fill) {
    const int end = st->end;
    const int effEnd = std::max(start, std::min(end, celt_default_nb_ebands));
    celt_slide_decode_history(st, decoder, N, scratch);
    auto decay = static_cast<celt_glog>((1 << LM) * .0625f);
    if (st->last_frame_type != 2)
      decay += std::max<celt_glog>(1.f, std::min(160, loss_duration) * .0625f);
    auto seed = st->rng;
    for (int c = 0; c < C; ++c) {
      for (int i = start; i < end; i++) {
        oldBandE[c * nbEBands + i] = std::max(backgroundLogE[c * nbEBands + i], oldBandE[c * nbEBands + i] - decay);
      }
      for (int i = start; i < effEnd; i++) {
        const int boffs = N * c + (eband5ms[i] << LM);
        const int blen = (eband5ms[i + 1] - eband5ms[i]) << LM;
        for (int j = 0; j < blen; j++) {
          seed = celt_lcg_rand(seed);
          scratch[boffs + j] = static_cast<celt_norm>(static_cast<opus_int32>(seed) >> 20);
        }
        renormalise_vector(scratch + boffs, blen, 1.0f);
      }
    }
    st->rng = seed;
    celt_synthesis(scratch, decoder.out_syn.data(), oldBandE, start, effEnd, C, C, 0, LM, st->downsample, 0);
    celt_apply_postfilter(st, decoder.out_syn.data(), N, LM, st->postfilter_period, st->postfilter_gain, st->postfilter_tapset);
    st->skip_plc = 1;
  } else {
    opus_val16 fade = 1.0f;
    const auto update_lpc = st->last_frame_type != 3;
    int pitch_index;
    if (update_lpc) {
      st->last_pitch_index = pitch_index = celt_plc_pitch_search(st, decoder, scratch);
    } else {
      pitch_index = st->last_pitch_index;
      fade = (.8f);
    }
    const auto exc_length = std::min(2 * pitch_index, celt_plc_max_period);
    for (int c = 0; c < C; ++c)
      celt_plc_extrapolate_channel(decoder.decode_mem[c], lpc + c * celt_lpc_order, N, pitch_index, exc_length, fade, update_lpc, scratch);
  }
  st->loss_duration = std::min(10000, loss_duration + (1 << LM));
  st->last_frame_type = use_noise_fill ? 2 : 3;
}

#if defined(OPUSCPP_SIMD_AVX2) && (defined(__GNUC__) || defined(__clang__))
[[gnu::aligned(128)]]
#endif
static int celt_decode_with_ec(CeltDecoderInternal* st, const unsigned char* data, int len, opus_res* pcm, int frame_size, ec_dec* dec, opus_int16* pcm16, bool accumulate) {
  ec_dec _dec;
  const int CC = st->channels;
  const int C = st->stream_channels;
  constexpr int nbEBands = celt_default_nb_ebands;
  const int start = st->start;
  const int end = st->end;
  int intensity = 0, dual_stereo = 0;
  const int LM = celt_frame_lm(frame_size * st->downsample);
  const int M = 1 << LM;
  const int N = M * celt_short_mdct_size;
  std::array<celt_norm, celt_max_channels * celt_max_frame_samples> spectrum;
  auto decoder = make_celt_decoder_views(st, N);
  auto& out_syn = decoder.out_syn;
  auto *oldBandE = decoder.oldBandE, *oldLogE = decoder.oldLogE, *oldLogE2 = decoder.oldLogE2, *backgroundLogE = decoder.backgroundLogE;
  if (data == nullptr || len <= 1) {
    celt_decode_lost(st, N, LM, decoder, spectrum.data());
    if (accumulate) {
      deemphasis_add(out_syn.data(), pcm, spectrum.data(), N, CC, st->downsample, st->preemph_memD, frame_size * CC);
    } else {
      deemphasis(out_syn.data(), pcm, N, CC, st->downsample, st->preemph_memD);
    }
    return frame_size;
  }
  if (st->loss_duration == 0) {
    st->skip_plc = 0;
  }
  if (dec == nullptr) {
    ec_dec_init(&_dec, const_cast<unsigned char*>(data), len);
    dec = &_dec;
  }
  constexpr auto energy_channels = celt_decoder_energy_channel_count;
  if (C == 1) {
    for (int i = 0; i < nbEBands; i++) {
      oldBandE[i] = std::max(oldBandE[i], oldBandE[nbEBands + i]);
    }
  }
  opus_int32 total_bits = len * 8;
  opus_int32 tell = ec_tell(dec);
  const int silence = tell >= total_bits ? 1 : tell == 1 ? ec_dec_bit_logp(dec, 15)
                                                         : 0;
  if (silence) {
    tell = len * 8;
    dec->nbits_total += tell - ec_tell(dec);
  }
  opus_val16 postfilter_gain = 0;
  int postfilter_pitch = 0;
  int postfilter_tapset = 0;
  if (start == 0 && tell + 16 <= total_bits) {
    if (ec_dec_bit_logp(dec, 1)) {
      const int octave = ec_dec_uint(dec, 6);
      postfilter_pitch = (16 << octave) + ec_dec_bits(dec, 4 + octave) - 1;
      const int qg = ec_dec_bits(dec, 3);
      if (ec_tell(dec) + 2 <= total_bits) {
        postfilter_tapset = ec_dec_icdf(dec, shared_three_step_icdf.data(), 2);
      }
      postfilter_gain = (.09375f) * (qg + 1);
    }
  }
  const int isTransient = LM > 0 && ec_tell(dec) + 3 <= total_bits ? ec_dec_bit_logp(dec, 3) : 0;
  tell = ec_tell(dec);
  const int shortBlocks = isTransient ? M : 0;
  const int intra_ener = tell + 3 <= total_bits ? ec_dec_bit_logp(dec, 3) : 0;
  if (!intra_ener && st->loss_duration != 0) {
    for (int c = 0; c < energy_channels; ++c) {
      const celt_glog safety = LM == 0 ? 1.5f : LM == 1 ? .5f
                                                        : 0;
      const int missing = std::min(10, st->loss_duration >> LM);
      const int base = c * nbEBands;
      for (int i = start; i < end; ++i) {
        const int index = base + i;
        if (oldBandE[index] < std::max(oldLogE[index], oldLogE2[index])) {
          opus_val32 E0 = oldBandE[index];
          const opus_val32 E1 = oldLogE[index];
          const opus_val32 E2 = oldLogE2[index];
          opus_val32 slope = std::max(E1 - E0, .5f * (E2 - E0));
          slope = std::min(slope, (2.f));
          E0 -= std::max(static_cast<opus_val32>(0), (1 + missing) * slope);
          oldBandE[index] = std::max(-(20.f), E0);
        } else {
          oldBandE[index] = std::min(std::min(oldBandE[index], oldLogE[index]), oldLogE2[index]);
        }
        oldBandE[index] -= safety;
      }
    }
  }
  process_coarse_energy<false>(start, end, nullptr, oldBandE, dec->storage * 8, 0, nullptr, dec, C, LM, intra_ener, 0, nullptr, nullptr, false);
  std::array<std::array<int, celt_default_nb_ebands>, 5> band_workspace;
  auto& [tf_res, offsets, fine_quant, pulses, fine_priority] = band_workspace;
  const auto& cap = celt_caps_for(LM, C);
  process_tf_changes<false>(start, end, isTransient, tf_res.data(), LM, 0, dec);
  tell = ec_tell(dec);
  const int spread_decision = tell + 4 <= total_bits ? ec_dec_icdf(dec, spread_icdf.data(), 5) : 2;
  int total_boost;
  tell = process_celt_dynalloc<false>(dec, offsets, cap, start, end, C, LM, total_bits,
                                      total_boost);
  const int alloc_trim = tell + (6 << 3) <= (total_bits << 3) - total_boost ? ec_dec_icdf(dec, trim_icdf.data(), 7) : 5;
  int anti_collapse_rsv;
  opus_int32 balance;
  const int codedBands = clt_compute_allocation<false>(start, end, offsets.data(), cap.data(), alloc_trim, &intensity, &dual_stereo, len, isTransient,
                                                       &anti_collapse_rsv, &balance, pulses.data(), fine_quant.data(), fine_priority.data(), C, LM, dec, 0, 0);
  process_fine_energy<false, false>(start, end, oldBandE, nullptr, fine_quant.data(), nullptr, static_cast<opus_int32>(dec->storage * 8) - ec_tell(dec), dec, C);
  celt_slide_decode_history(st, decoder, N, spectrum.data());
  std::array<unsigned char, celt_max_channels * celt_default_nb_ebands> collapse_masks;
  quant_all_bands(0, start, end, spectrum.data(), C == 2 ? spectrum.data() + N : nullptr, collapse_masks.data(), nullptr, pulses.data(),
                  shortBlocks, spread_decision, dual_stereo, intensity, tf_res.data(), len * (8 << 3) - anti_collapse_rsv, balance, dec, LM,
                  codedBands, &st->rng, st->channels == 1);
  const int anti_collapse_on = anti_collapse_rsv > 0 ? ec_dec_bits(dec, 1) : 0;
  process_fine_energy<false, true>(start, end, oldBandE, nullptr, fine_quant.data(), fine_priority.data(), len * 8 - ec_tell(dec), dec, C);
  if (anti_collapse_on) {
    anti_collapse(spectrum.data(), collapse_masks.data(), LM, C, N, start, end, oldBandE, oldLogE, oldLogE2, pulses.data(), st->rng);
  }
  if (silence) {
    std::fill_n(oldBandE, static_cast<std::size_t>(energy_channels * nbEBands), -(28.f));
  }
  celt_synthesis(spectrum.data(), out_syn.data(), oldBandE, start, end, C, CC, isTransient, LM, st->downsample, silence);
  celt_apply_postfilter(st, out_syn.data(), N, LM, postfilter_pitch, postfilter_gain, postfilter_tapset);
  celt_commit_band_state(oldBandE, oldLogE, oldLogE2, energy_channels, start, end, isTransient, C == 1 && !silence);
  const celt_glog max_background_increase = std::min(160, st->loss_duration + M) * .001f;
  for (int index = 0; index < CC * nbEBands; ++index) {
    backgroundLogE[index] = std::min(backgroundLogE[index] + max_background_increase, oldBandE[index]);
  }
  st->rng = dec->rng;
  const int ret = ec_tell(dec) > 8 * len ? -3 : frame_size;
  if (pcm16 != nullptr && st->downsample == 1) {
    deemphasis(out_syn.data(), pcm16, N, CC, st->downsample, st->preemph_memD);
  } else if (accumulate) {
    deemphasis_add(out_syn.data(), pcm, spectrum.data(), N, CC, st->downsample, st->preemph_memD, ret < 0 ? 0 : frame_size * CC);
  } else {
    deemphasis(out_syn.data(), pcm, N, CC, st->downsample, st->preemph_memD);
  }
  st->loss_duration = 0;
  st->last_frame_type = 1;
  return ret;
}
template <class More> static unsigned ec_laplace_scan(unsigned& fl, int& k, unsigned fs, int decay, More more) {
  fl = fs;
  fs = ((32768 - 2 * 16 - fs) * static_cast<opus_int32>(16384 - decay) >> 15) + 1;
  for (k = 1; fs > 1 && more(fl, fs, k); ++k) {
    fs *= 2;
    fl += fs;
    fs = (((fs - 2) * static_cast<opus_int32>(decay)) >> 15) + 1;
  }
  return fs;
}

static void ec_laplace_encode(ec_enc* enc, int* value, unsigned fs, int decay) {
  int val = *value;
  unsigned fl = 0;
  if (val) {
    const int s = -(val < 0);
    val = (val + s) ^ s;
    int i;
    fs = ec_laplace_scan(fl, i, fs, decay, [val](unsigned, unsigned, int step) {
      return step < val;
    });
    if (fs <= 1) {
      int ndi_max = (32768 - fl + (1 << (0)) - 1) >> (0);
      ndi_max = (ndi_max - s) >> 1;
      const int di = std::min(val - i, ndi_max - 1);
      fl += (2 * di + 1 + s) * (1 << (0));
      fs = (((1 << (0))) < (32768 - fl) ? ((1 << (0))) : (32768 - fl));
      *value = (i + di + s) ^ s;
    } else
      fl += fs & ~s;
  }
  ec_enc_scaled(enc, enc->rng >> 15, fl > 0, (1U << 15) - fl, (1U << 15) - fl - fs);
}

static int ec_laplace_decode(ec_dec* dec, unsigned fs, int decay) {
  int val = 0;
  const unsigned fm = ec_decode<15>(dec, 1U << 15);
  unsigned fl = 0;
  if (fm >= fs) {
    fs = ec_laplace_scan(fl, val, fs, decay, [fm](unsigned low, unsigned freq, int) {
      return fm >= low + 2 * freq;
    });
    if (fs <= (1 << (0))) {
      const int di = (fm - fl) >> ((0) + 1);
      val += di;
      fl += 2 * di * (1 << (0));
    }
    if (fm < fl + fs) {
      val = -val;
    } else
      fl += fs;
  }
  ec_dec_update(dec, fl, std::min(fl + fs, static_cast<unsigned>(32768)), 32768);
  return val;
}

constexpr std::array<unsigned char, 231> band_allocation = numeric_blob_array<unsigned char>(
    R"blob(0000000000000000000000000000000000000000005A504B453F383128221D14120A00000000000000006E645A544E47413A332D27201A140C000000000000766E675D56504B46413B352F281F170F04000000007E7770685F59534E48423C362F272019110C010000867F787267615B554E48423C362F29231D17100A019089827C716B655F58524C464039332D27211A0F0198918A847B756F69625C56504A433D37312B241401A29B948E857F79736C66605A544D47413B352E1E01ACA59E988F89837D76706A645E57514B453F382D14C8C8C8C8C8C8C8C8C6C1BCB7B2ADA8A39E99948168)blob");
static constexpr auto celt_decode_pulse_map = [] consteval {
  constexpr auto entries = [] consteval {
    std::size_t count = 0;
    for (std::size_t start = 0; start < cache_bits50.size();) {
      const auto* row = cache_bits50.data() + start;
      count += row[row[0]] + 3;
      start += row[0] + 1;
    }
    return count;
  }();
  static_assert(entries <= std::numeric_limits<opus_uint16>::max());
  struct PulseMap {
    std::array<opus_uint16, cache_bits50.size()> start{};
    std::array<opus_uint8, entries> q{};
  } result;
  std::size_t position = 0;
  for (std::size_t start = 0; start < cache_bits50.size();) {
    const auto* cache = cache_bits50.data() + start;
    const int last_budget = static_cast<int>(cache[cache[0]]) + 2;
    result.start[start] = static_cast<opus_uint16>(position);
    for (int b = 0; b <= last_budget; ++b) {
      result.q[position++] = static_cast<opus_uint8>(celt_pulse_index_for_bits(cache, b - 1));
    }
    start += cache[0] + 1;
  }
  return result;
}();

[[nodiscard]] static inline auto celt_decode_pulse_index(const unsigned char* cache, int b) noexcept -> int {
  const int budget = std::clamp(b, 0, static_cast<int>(cache[cache[0]]) + 2);
  return celt_decode_pulse_map.q[celt_decode_pulse_map.start[static_cast<std::size_t>(cache - cache_bits50.data())] + budget];
}

constexpr std::array<unsigned char, 168> cache_caps50 = numeric_blob_array<unsigned char>(
    R"blob(E0E0E0E0E0E0E0E0A0A0A0A0B9B9B9B2B2A8863D25E0E0E0E0E0E0E0E0F0F0F0F0CFCFCFC6C6B7904228A0A0A0A0A0A0A0A0B9B9B9B9C1C1C1B7B7AC8A4026F0F0F0F0F0F0F0F0CFCFCFCFCCCCCCC1C1B48F4228B9B9B9B9B9B9B9B9C1C1C1C1C1C1C1B7B7AC8A4127CFCFCFCFCFCFCFCFCCCCCCCCC9C9C9BCBCB08D4228C1C1C1C1C1C1C1C1C1C1C1C1C2C2C2B8B8AD8B4127CCCCCCCCCCCCCCCCC9C9C9C9C6C6C6BBBBAF8C4228)blob");

static constexpr auto celt_allocation_caps = [] consteval {
  std::array<std::array<int, celt_default_nb_ebands>, 8> rows{};
  for (int LM = 0; LM <= celt_max_lm; ++LM) {
    for (int C = 1; C <= celt_max_channels; ++C) {
      const auto row = static_cast<std::size_t>(2 * LM + C - 1);
      for (std::size_t band = 0; band < celt_default_nb_ebands; ++band) {
        const auto N = (eband5ms[band + 1] - eband5ms[band]) << LM;
        rows[row][band] = (cache_caps50[row * celt_default_nb_ebands + band] + 64) * C * N >> 2;
      }
    }
  }
  return rows;
}();

[[nodiscard]] static auto celt_caps_for(int LM, int C) noexcept -> const std::array<int, celt_default_nb_ebands>& {
  return celt_allocation_caps[static_cast<std::size_t>(2 * LM + C - 1)];
}

static int hybrid_celt_funding_reserve(int LM, int channels, int end, int nominal_bits) noexcept {
  const auto& cap = celt_caps_for(LM, channels);
  const int bands = end - 17;
  int boost_frac = 0;
  int flag_bits = 0;
  for (int band = 17; band < end; ++band) {
    const int width = channels * (eband5ms[band + 1] - eband5ms[band]) << LM;
    const int quantum = std::min(width << 3, std::max(6 << 3, width));
    const int iterations = (cap[band] + quantum - 1) / quantum;
    boost_frac += iterations * quantum;
    flag_bits += iterations + 7;
  }
  const int metadata_bits = 3 + 3 + 16 * bands * channels + 6 * bands + 1 + 5 + flag_bits + 7 + 1;
  const int target_frac = std::max((nominal_bits + 150) * 8, 50 * 8);
  const int additional_frac = metadata_bits * 8 + std::max(boost_frac + (37 + 16) * 8, target_frac + 32);
  return ((additional_frac + 63) / 64 + 1) * 8;
}

constexpr auto celt_sine(double angle) noexcept -> double {
  constexpr double pi = 3.14159265358979323846264338327950288;
  constexpr double two_pi = 2.0 * pi;
  while (angle > pi) {
    angle -= two_pi;
  }
  while (angle < -pi) {
    angle += two_pi;
  }
  if (angle > pi / 2.0) {
    angle = pi - angle;
  } else if (angle < -pi / 2.0) {
    angle = -pi - angle;
  }
  const double squared = angle * angle;
  double term = angle;
  double result = angle;
  for (int index = 1; index < 12; ++index) {
    term *= -squared / static_cast<double>((index * 2) * (index * 2 + 1));
    result += term;
  }
  return result;
}

constexpr auto celt_cosine(double angle) noexcept -> double {
  constexpr double half_pi = 1.57079632679489661923132169163975144;
  return celt_sine(half_pi + angle);
}

static bool fill_celt_tables(celt_generated_tables& tables) noexcept {
  const int saved_errno = errno;
  std::fenv_t caller_environment;
  if (std::fegetenv(&caller_environment) != 0) {
    errno = saved_errno;
    return false;
  }
  const bool default_environment = std::fesetenv(FE_DFL_ENV) == 0 && std::fesetround(FE_TONEAREST) == 0;
  if (default_environment) {
    constexpr double pi = 3.14159265358979323846264338327950288;
    for (std::size_t index = 0; index < tables.fft_twiddles.size(); ++index) {
      const double phase = -2.0 * pi * static_cast<double>(index) / 480.0;
      tables.fft_twiddles[index] = {static_cast<float>(celt_cosine(phase)), static_cast<float>(celt_sine(phase))};
    }
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
    for (std::size_t k = 0; k < tables.pitch_twiddles[0].size(); ++k) {
      tables.pitch_twiddles[0][k] = tables.fft_twiddles[2 * k].r;
      tables.pitch_twiddles[1][k] = tables.fft_twiddles[2 * k].i;
    }
#endif
    std::size_t offset = 0;
    for (int size = celt_mdct_size; size >= 240; size >>= 1) {
      for (int index = 0; index < size / 2; ++index) {
        tables.mdct_trig[offset++] = static_cast<float>(celt_cosine(2.0 * pi * (static_cast<double>(index) + .125) / size));
      }
    }
    for (std::size_t index = 0; index < tables.window.size(); ++index) {
      const double inner = celt_sine(.5 * pi * (static_cast<double>(index) + .5) / tables.window.size());
      tables.window[index] = static_cast<float>(celt_sine(.5 * pi * inner * inner));
      const celt_coef f = tables.window[index] * tables.window[index];
      tables.comb_fade[index] = {f, 1.0f - f};
    }
  }
  const bool restored = std::fesetenv(&caller_environment) == 0;
  errno = saved_errno;
  return default_environment && restored;
}

#if defined(OPUSCPP_SIMD_AVX2) && FLT_EVAL_METHOD == 0
using fft_vec = __m256;

static inline auto fft_load(const float* data) -> fft_vec {
  return _mm256_loadu_ps(data);
}

static inline auto fft_reverse(fft_vec values) -> fft_vec {
  return _mm256_permutevar8x32_ps(values, _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0));
}

static inline void fft_store_interleaved(float* dst, fft_vec even, fft_vec odd) {
  const auto lo = _mm256_unpacklo_ps(even, odd);
  const auto hi = _mm256_unpackhi_ps(even, odd);
  _mm256_storeu_ps(dst, _mm256_permute2f128_ps(lo, hi, 0x20));
  _mm256_storeu_ps(dst + 8, _mm256_permute2f128_ps(lo, hi, 0x31));
}

struct fft_transposed_rows {
  fft_vec lanes[4];
};

static inline fft_transposed_rows fft_transpose4(fft_vec a, fft_vec b, fft_vec c, fft_vec d) {
  const auto ab_low = _mm256_unpacklo_ps(a, b), cd_low = _mm256_unpacklo_ps(c, d);
  const auto ab_high = _mm256_unpackhi_ps(a, b), cd_high = _mm256_unpackhi_ps(c, d);
  return {{_mm256_shuffle_ps(ab_low, cd_low, 0x44), _mm256_shuffle_ps(ab_low, cd_low, 0xee),
           _mm256_shuffle_ps(ab_high, cd_high, 0x44), _mm256_shuffle_ps(ab_high, cd_high, 0xee)}};
}
#elif defined(OPUSCPP_SIMD_NEON) && FLT_EVAL_METHOD == 0
using fft_vec = float32x4_t;

static inline auto fft_load(const float* data) -> fft_vec {
  return vld1q_f32(data);
}

static inline auto fft_reverse(fft_vec values) -> fft_vec {
  const auto swapped = vrev64q_f32(values);
  return vextq_f32(swapped, swapped, 2);
}

static inline void fft_store_interleaved(float* dst, fft_vec even, fft_vec odd) {
  vst2q_f32(dst, (float32x4x2_t{{even, odd}}));
}
#endif

struct fft_stage_planes {
  const float* real;
  const float* imag;
  float* out_real;
  float* out_imag;
  int input_stride;
  int output_stride;
};

static void fft_three_lanes(const fft_stage_planes& planes, kiss_twiddle_cpx first, kiss_twiddle_cpx second) {
  constexpr float s3 = 0.8660254037844386f;
#if defined(OPUSCPP_SIMD_NEON) && defined(__clang__) && FLT_EVAL_METHOD == 0
  const auto step = planes.input_stride;
  const auto r0 = vld1q_f32(planes.real), r1 = vld1q_f32(planes.real + step), r2 = vld1q_f32(planes.real + 2 * step);
  const auto i0 = vld1q_f32(planes.imag), i1 = vld1q_f32(planes.imag + step), i2 = vld1q_f32(planes.imag + 2 * step);
  const auto sum_r = r1 + r2, sum_i = i1 + i2;
  const auto dif_r = (r1 - r2) * s3, dif_i = (i1 - i2) * s3;
  const auto mid_r = r0 - .5f * sum_r, mid_i = i0 - .5f * sum_i;
  const auto store = [&](int digit, float32x4_t r, float32x4_t i, kiss_twiddle_cpx phase) {
    const auto offset = digit * planes.output_stride;
    vst1q_f32(planes.out_real + offset, r * phase.r - i * phase.i);
    vst1q_f32(planes.out_imag + offset, r * phase.i + i * phase.r);
  };
  vst1q_f32(planes.out_real, r0 + sum_r);
  vst1q_f32(planes.out_imag, i0 + sum_i);
  store(1, mid_r + dif_i, mid_i - dif_r, first);
  store(2, mid_r - dif_i, mid_i + dif_r, second);
#else
  float real[3][4], imag[3][4];
  for (int lane = 0; lane < 4; ++lane) {
    const int step = planes.input_stride;
    const auto r0 = planes.real[lane], r1 = planes.real[step + lane], r2 = planes.real[2 * step + lane];
    const auto i0 = planes.imag[lane], i1 = planes.imag[step + lane], i2 = planes.imag[2 * step + lane];
    const float sum_r = r1 + r2, sum_i = i1 + i2;
    const float dif_r = (r1 - r2) * s3, dif_i = (i1 - i2) * s3;
    const float mid_r = r0 - .5f * sum_r, mid_i = i0 - .5f * sum_i;
    real[0][lane] = r0 + sum_r;
    imag[0][lane] = i0 + sum_i;
    real[1][lane] = mid_r + dif_i;
    imag[1][lane] = mid_i - dif_r;
    real[2][lane] = mid_r - dif_i;
    imag[2][lane] = mid_i + dif_r;
  }
  std::ranges::copy(real[0], planes.out_real);
  std::ranges::copy(imag[0], planes.out_imag);
  const kiss_twiddle_cpx weights[]{first, second};
  for (int digit = 1; digit < 3; ++digit) {
    const auto phase = weights[digit - 1];
    const int offset = digit * planes.output_stride;
    for (int lane = 0; lane < 4; ++lane) {
      const auto r = real[digit][lane], i = imag[digit][lane];
      planes.out_real[offset + lane] = r * phase.r - i * phase.i;
      planes.out_imag[offset + lane] = r * phase.i + i * phase.r;
    }
  }
#endif
}

static void fft_five_lanes(const fft_stage_planes& planes) {
  constexpr float c1 = 0.30901699437494745f, s1 = 0.9510565162951535f, c2 = -0.8090169943749475f, s2 = 0.5877852522924731f;
  float out_r[5][4], out_i[5][4];
  for (int lane = 0; lane < 4; ++lane) {
    const auto r = [&](int k) {
      return planes.real[k * planes.input_stride + lane];
    };
    const auto i = [&](int k) {
      return planes.imag[k * planes.input_stride + lane];
    };
    const float s14r = r(1) + r(4), s14i = i(1) + i(4), d14r = r(1) - r(4), d14i = i(1) - i(4);
    const float s23r = r(2) + r(3), s23i = i(2) + i(3), d23r = r(2) - r(3), d23i = i(2) - i(3);
    out_r[0][lane] = r(0) + s14r + s23r;
    out_i[0][lane] = i(0) + s14i + s23i;
    const float e1r = r(0) + c1 * s14r + c2 * s23r, e1i = i(0) + c1 * s14i + c2 * s23i;
    const float f1r = s1 * d14r + s2 * d23r, f1i = s1 * d14i + s2 * d23i;
    const float e2r = r(0) + c2 * s14r + c1 * s23r, e2i = i(0) + c2 * s14i + c1 * s23i;
    const float f2r = s2 * d14r - s1 * d23r, f2i = s2 * d14i - s1 * d23i;
    out_r[1][lane] = e1r + f1i;
    out_i[1][lane] = e1i - f1r;
    out_r[4][lane] = e1r - f1i;
    out_i[4][lane] = e1i + f1r;
    out_r[2][lane] = e2r + f2i;
    out_i[2][lane] = e2i - f2r;
    out_r[3][lane] = e2r - f2i;
    out_i[3][lane] = e2i + f2r;
  }
  for (int digit = 0; digit < 5; ++digit) {
    std::ranges::copy(out_r[digit], planes.out_real + digit * planes.output_stride);
    std::ranges::copy(out_i[digit], planes.out_imag + digit * planes.output_stride);
  }
}

template <int R, int L, bool LP, unsigned ZeroLegs = 0>
static inline void fft_block(const float* x, float* y, int total, int xi, int xs, int yi, int ys, int ysu,
                             const kiss_twiddle_cpx* tw, int p, int ts, kiss_twiddle_cpx zeros = {}) {
  static_assert(R == 2 || R == 4);
  float xr[R][L], xm[R][L];
  for (int j = 0; j < R; ++j) {
    if ((ZeroLegs & (1u << j)) != 0) {
      std::fill_n(xr[j], L, zeros.r);
      std::fill_n(xm[j], L, zeros.i);
    } else {
      std::copy_n(x + xi + j * xs, L, xr[j]);
      std::copy_n(x + total + xi + j * xs, L, xm[j]);
    }
  }
  float cr[R][L], ci[R][L];
  for (int u = 0; u < L; ++u) {
    const auto ar = [&](int k) {
      return xr[k][u];
    };
    const auto ai = [&](int k) {
      return xm[k][u];
    };
    if constexpr (R == 2) {
      cr[0][u] = ar(0) + ar(1);
      ci[0][u] = ai(0) + ai(1);
      cr[1][u] = ar(0) - ar(1);
      ci[1][u] = ai(0) - ai(1);
    } else {
      const float t0r = ar(0) + ar(2), t0i = ai(0) + ai(2), t1r = ar(0) - ar(2), t1i = ai(0) - ai(2);
      const float t2r = ar(1) + ar(3), t2i = ai(1) + ai(3), t3r = ar(1) - ar(3), t3i = ai(1) - ai(3);
      cr[0][u] = t0r + t2r;
      ci[0][u] = t0i + t2i;
      cr[2][u] = t0r - t2r;
      ci[2][u] = t0i - t2i;
      cr[1][u] = t1r + t3i;
      ci[1][u] = t1i - t3r;
      cr[3][u] = t1r - t3i;
      ci[3][u] = t1i + t3r;
    }
  }
  float* const yr = y + yi;
  float* const ym = y + total + yi;
  for (int u = 0; u < L; ++u) {
    yr[u * ysu] = cr[0][u];
    ym[u * ysu] = ci[0][u];
  }
  for (int j = 1; j < R; ++j) {
    for (int u = 0; u < L; ++u) {
      const int offset = u * ysu + j * ys;
      const auto phase = tw[(p + (LP ? u : 0)) * j * ts];
      yr[offset] = cr[j][u] * phase.r - ci[j][u] * phase.i;
      ym[offset] = cr[j][u] * phase.i + ci[j][u] * phase.r;
    }
  }
}

#if defined(OPUSCPP_SIMD_NEON) && defined(__clang__) && FLT_EVAL_METHOD == 0
#define OPUSCPP_FFT_LANES 1
[[nodiscard]] static inline bool fft_lanes_rounding() {
  return std::fegetround() == FE_TONEAREST;
}

static bool fft_radix4_lanes(const float* x, float* y, int total, int p, int span,
                             const kiss_twiddle_cpx* tw, int ts) {
  const int xi = p, xs = span, yi = 4 * p;
  const auto signless = vdupq_n_u32(0x7fffffff);
  auto peak = vdupq_n_u32(0);
  float32x4_t r[4], i[4];
  for (int j = 0; j < 4; ++j) {
    r[j] = vld1q_f32(x + xi + j * xs);
    i[j] = vld1q_f32(x + total + xi + j * xs);
    peak = vmaxq_u32(peak, vandq_u32(vreinterpretq_u32_f32(r[j]), signless));
    peak = vmaxq_u32(peak, vandq_u32(vreinterpretq_u32_f32(i[j]), signless));
  }
  if (vmaxvq_u32(peak) > std::bit_cast<opus_uint32>(0x1p120f))
    return false;
  const auto r02 = r[0] + r[2], i02 = i[0] + i[2];
  const auto r13 = r[1] + r[3], i13 = i[1] + i[3];
  const auto dr02 = r[0] - r[2], di02 = i[0] - i[2];
  const auto dr13 = r[1] - r[3], di13 = i[1] - i[3];
  float32x4x4_t real{{r02 + r13, dr02 + di13, r02 - r13, dr02 - di13}};
  float32x4x4_t imag{{i02 + i13, di02 - dr13, i02 - i13, di02 + dr13}};
  for (int j = 1; j < 4; ++j) {
    const int step = j * ts;
    const auto* phases = tw + p * step;
    const float32x4_t re{phases[0].r, phases[step].r, phases[2 * step].r, phases[3 * step].r};
    const float32x4_t im{phases[0].i, phases[step].i, phases[2 * step].i, phases[3 * step].i};
    const auto a = real.val[j], b = imag.val[j];
    real.val[j] = a * re - b * im;
    imag.val[j] = a * im + b * re;
  }
  vst4q_f32(y + yi, real);
  vst4q_f32(y + total + yi, imag);
  return true;
}
#elif defined(OPUSCPP_SIMD_AVX2) && defined(__GNUC__) && !defined(__FMA__) && !defined(__FAST_MATH__) && FLT_EVAL_METHOD == 0
#define OPUSCPP_FFT_LANES 1
[[nodiscard]] static constexpr bool fft_lanes_rounding() {
  return true;
}

static bool fft_radix4_lanes(const float* x, float* y, int total, int p, int span,
                             const kiss_twiddle_cpx* tw, int ts) {
  const auto signless = _mm256_set1_epi32(0x7fffffff);
  auto peak = _mm256_setzero_si256();
  __m256 legs[4];
  for (int j = 0; j < 4; ++j) {
    const auto* column = x + p + j * span;
    legs[j] = _mm256_set_m128(_mm_loadu_ps(column + total), _mm_loadu_ps(column));
    peak = _mm256_max_epi32(peak, _mm256_and_si256(_mm256_castps_si256(legs[j]), signless));
  }
  if (_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpgt_epi32(peak, _mm256_set1_epi32(std::bit_cast<int>(0x1p120f))))))
    return false;

  const auto sum02 = _mm256_add_ps(legs[0], legs[2]);
  const auto sum13 = _mm256_add_ps(legs[1], legs[3]);
  const auto diff02 = _mm256_sub_ps(legs[0], legs[2]);
  const auto diff13 = _mm256_sub_ps(legs[1], legs[3]);
  const auto negate_imag = _mm256_set_m128(_mm_set1_ps(-0.0f), _mm_setzero_ps());
  const auto rotate13 = _mm256_xor_ps(_mm256_permute2f128_ps(diff13, diff13, 0x01), negate_imag);
  legs[0] = _mm256_add_ps(sum02, sum13);
  legs[1] = _mm256_add_ps(diff02, rotate13);
  legs[2] = _mm256_sub_ps(sum02, sum13);
  legs[3] = _mm256_sub_ps(diff02, rotate13);

  const auto negate_real = _mm256_set_m128(_mm_setzero_ps(), _mm_set1_ps(-0.0f));
  for (int j = 1; j < 4; ++j) {
    const int step = j * ts;
    const auto* phases = tw + p * step;
    const auto pairs = _mm256_castsi256_ps(_mm256_set_epi64x(std::bit_cast<std::int64_t>(phases[3 * step]),
                                                             std::bit_cast<std::int64_t>(phases[2 * step]),
                                                             std::bit_cast<std::int64_t>(phases[step]),
                                                             std::bit_cast<std::int64_t>(phases[0])));
    const auto low = _mm256_castps256_ps128(pairs), high = _mm256_extractf128_ps(pairs, 1);
    const auto re = _mm_shuffle_ps(low, high, _MM_SHUFFLE(2, 0, 2, 0));
    const auto im = _mm_shuffle_ps(low, high, _MM_SHUFFLE(3, 1, 3, 1));
    const auto straight = _mm256_mul_ps(legs[j], _mm256_set_m128(re, re));
    const auto crossed = _mm256_mul_ps(_mm256_permute2f128_ps(legs[j], legs[j], 0x01), _mm256_set_m128(im, im));
    legs[j] = _mm256_add_ps(straight, _mm256_xor_ps(crossed, negate_real));
  }

  const auto rows = fft_transpose4(legs[0], legs[1], legs[2], legs[3]);
  auto* output = y + 4 * p;
  _mm256_storeu_ps(output, _mm256_permute2f128_ps(rows.lanes[0], rows.lanes[1], 0x20));
  _mm256_storeu_ps(output + 8, _mm256_permute2f128_ps(rows.lanes[2], rows.lanes[3], 0x20));
  _mm256_storeu_ps(output + total, _mm256_permute2f128_ps(rows.lanes[0], rows.lanes[1], 0x31));
  _mm256_storeu_ps(output + total + 8, _mm256_permute2f128_ps(rows.lanes[2], rows.lanes[3], 0x31));
  return true;
}
#endif

template <int R>
static void fft_stage(const float* x, float* y, int total, int m, int s, int ts) {
  const auto* tw = celt_tables.fft_twiddles.data();
  if constexpr (R == 4) {
    if (s == 1) {
      int p = 0;
#if defined(OPUSCPP_FFT_LANES)
      const bool nearest = fft_lanes_rounding();
#endif
      for (; p + 4 <= m; p += 4) {
#if defined(OPUSCPP_FFT_LANES)
        if (nearest && fft_radix4_lanes(x, y, total, p, m, tw, ts))
          continue;
#endif
        fft_block<R, 4, true>(x, y, total, p, m, R * p, 1, R, tw, p, ts);
      }
      for (; p < m; ++p) {
        fft_block<R, 1, false>(x, y, total, p, m, R * p, 1, 0, tw, p, ts);
      }
      return;
    }
  }
  if constexpr (R == 2) {
    for (int p = 0; p < m; ++p)
      fft_block<2, 4, false>(x, y, total, 4 * p, 4 * m, 8 * p, 4, 1, tw, p, ts);
  } else if constexpr (R == 5) {
    for (int q = 0; q < s; q += 4)
      fft_five_lanes({x + q, x + total + q, y + q, y + total + q, s, s});
  } else {
    for (int p = 0; p < m; ++p) {
      for (int q = 0; q < s; q += 4) {
        if constexpr (R == 3) {
          const int in = q + s * p;
          const int out = q + s * R * p;
          const fft_stage_planes planes{x + in, x + total + in, y + out, y + total + out, 5 * s, s};
          fft_three_lanes(planes, tw[p * 32], tw[p * 64]);
        } else {
          fft_block<R, 4, false>(x, y, total, q + s * p, s * m, q + s * R * p, s, 1, tw, p, ts);
        }
      }
    }
  }
}

static constexpr unsigned char fft_radices[4][6] = {{4, 2, 4, 3, 5, 0}, {4, 4, 3, 5, 0, 0}, {4, 2, 3, 5, 0, 0}, {4, 3, 5, 0, 0, 0}};

[[nodiscard]] static float* fft_input(float* work, float* scratch, int shift) {
  return shift == 1 || shift == 2 ? scratch : work;
}

static void celt_fft_tail15(float* buffer, std::span<float, 120> scratch, const int total, const int stride) {
  constexpr int width = 4;
  const auto* twiddles = celt_tables.fft_twiddles.data();
  auto* imaginary = buffer + total;
  auto* real = scratch.data();
  auto* imag = real + 60;
  for (int column = 0; column < stride; column += width) {
    for (int p = 0; p < 5; ++p) {
      const int in = column + p * stride;
      const int out = p * width;
      fft_three_lanes({buffer + in, imaginary + in, real + out, imag + out, 5 * stride, 5 * width},
                      twiddles[p * 32], twiddles[p * 64]);
    }
    for (int group = 0; group < 3; ++group) {
      const int in = group * 5 * width;
      const int out = column + group * stride;
      fft_five_lanes({real + in, imag + in, buffer + out, imaginary + out, width, 3 * stride});
    }
  }
}

static void fft_first_radix4_sparse(const float* a, float* b, int live_bins) {
  constexpr int total = 480;
  constexpr int quarter = total / 4;
  constexpr int lanes = 4;
  const int begin = (live_bins + 1) / 2;
  const int end = (2 * total + 1 - live_bins) / 2;
  const kiss_twiddle_cpx zeros{a[begin], a[total + begin]};
  const auto* twiddles = celt_tables.fft_twiddles.data();
  const auto block = [&]<unsigned mask>(int p) {
    fft_block<4, lanes, true, mask>(a, b, total, p, quarter, 4 * p, 1, 4, twiddles, p, 1, zeros);
  };
  for (int p = 0; p < quarter; p += lanes) {
    const int last_leg = p + 3 * quarter;
    const bool split_first = p < begin && begin < p + lanes;
    const bool split_last = last_leg < end && end < last_leg + lanes;
    if (split_first || split_last)
      block.template operator()<0>(p);
    else if (p >= begin) {
      if (last_leg + lanes <= end)
        block.template operator()<15>(p);
      else
        block.template operator()<7>(p);
    } else if (last_leg + lanes <= end)
      block.template operator()<14>(p);
    else
      block.template operator()<6>(p);
  }
}

template <bool Held = false>
static float* celt_fft(float* a, float* b, int shift, int live_bins = -1) {
  const int total = 480 >> shift;
  if (shift == 0 && live_bins >= 0 && live_bins <= 240)
    fft_first_radix4_sparse(a, b, live_bins);
  else
    fft_stage<4>(a, b, total, total / 4, 1, 1 << shift);
  std::swap(a, b);
  if ((shift & 1) == 0) {
    fft_stage<2>(a, b, total, total / 8, 4, 4 << shift);
    std::swap(a, b);
  }
  if (shift < 2) {
    fft_stage<4>(a, b, total, 15, 8 >> shift, 8);
    std::swap(a, b);
  }
  const int tail_stride = 32 >> shift;
  if constexpr (Held && FLT_EVAL_METHOD == 0) {
    celt_fft_tail15(a, std::span<float, 120>{b, 120}, total, tail_stride);
  } else {
    fft_stage<3>(a, b, total, 5, tail_stride, 32);
    fft_stage<5>(b, a, total, 1, 3 * tail_stride, 96);
  }
  return a;
}

static void clt_mdct_forward_c(float* in, float* out, int shift, int stride, float* scratch) {
  const int N = celt_mdct_size >> shift, N2 = N >> 1, N4 = N >> 2;
  const float* trig = celt_tables.mdct_trig.data() + (celt_mdct_size - N);
  static constexpr float scales[] = {1.f / 480, 1.f / 240, 1.f / 120, 1.f / 60};
  const float scale = scales[shift];
  float* work = stride == 1 ? out : scratch + N2;
  float* first = fft_input(work, scratch, shift);
  const auto prerotate = [&](int i, float re, float im) {
    const float t0 = trig[i], t1 = trig[N4 + i];
    first[i] = (re * t0 - im * t1) * scale;
    first[N4 + i] = (im * t0 + re * t1) * scale;
  };
  const int overlap_quarters = (celt_default_overlap + 3) >> 2;
  int i = 0;
  for (; i < overlap_quarters; ++i) {
    const int left = (celt_default_overlap >> 1) + 2 * i, right = N2 - 1 + (celt_default_overlap >> 1) - 2 * i;
    prerotate(i, in[left + N2] * celt_tables.window[(celt_default_overlap >> 1) - 1 - 2 * i] + in[right] * celt_tables.window[left],
              in[left] * celt_tables.window[left] - in[right - N2] * celt_tables.window[(celt_default_overlap >> 1) - 1 - 2 * i]);
  }
  for (; i < N4 - overlap_quarters; ++i) {
    prerotate(i, in[N2 - 1 + (celt_default_overlap >> 1) - 2 * i], in[(celt_default_overlap >> 1) + 2 * i]);
  }
  for (; i < N4; ++i) {
    const int left = (celt_default_overlap >> 1) + 2 * i, right = N2 - 1 + (celt_default_overlap >> 1) - 2 * i;
    const int window_left = 2 * (i - (N4 - overlap_quarters)), window_right = celt_default_overlap - 1 - window_left;
    prerotate(i, -in[left - N2] * celt_tables.window[window_left] + in[right] * celt_tables.window[window_right],
              in[left] * celt_tables.window[window_right] + in[right + N2] * celt_tables.window[window_left]);
  }
  celt_fft(first, first == work ? scratch : work, shift);
  for (i = 0; i < N4; ++i) {
    const float t0 = trig[i], t1 = trig[N4 + i];
    out[2 * stride * i] = scratch[N4 + i] * t1 - scratch[i] * t0;
    out[stride * (N2 - 1 - 2 * i)] = scratch[i] * t1 + scratch[N4 + i] * t0;
  }
}

static void clt_mdct_forward_energy_prefix(float* in, float* out, float* scratch, float* prefix, int end) {
  clt_mdct_forward_c(in, out, 0, 1, scratch);
  constexpr int prefix_bins = celt_max_frame_samples / 2;
  int bin = 0;
  int band = 0;
  for (; band < end && bin < prefix_bins; ++band) {
    const int stop = std::min(prefix_bins, 8 * eband5ms[band + 1]);
    float energy = 0.f;
    for (; bin < stop; bin += 2) {
      energy += out[bin] * out[bin];
      energy += out[bin + 1] * out[bin + 1];
    }
    prefix[band] = energy;
  }
  zero_n_items(prefix + band, static_cast<std::size_t>(celt_default_nb_ebands - band));
}

static void clt_mdct_backward_transform(const float* in, float* out, int shift, int stride, float* scratch, int live_bins = -1) {
  const int N = celt_mdct_size >> shift, N2 = N >> 1, N4 = N >> 2;
  const float* trig = celt_tables.mdct_trig.data() + (celt_mdct_size - N);
  float* work = out + (celt_default_overlap >> 1);
  float* first = fft_input(work, scratch, shift);
  const auto prerotate = [&](int begin, int end) {
    for (int i = begin; i < end; ++i) {
      const float x1 = in[2 * i * stride], x2 = in[(N2 - 1 - 2 * i) * stride];
      const float t0 = trig[i], t1 = trig[N4 + i];
      first[i] = x1 * t0 - x2 * t1;
      first[N4 + i] = x2 * t0 + x1 * t1;
    }
  };
  int live_tail = 0;
  if (live_bins >= 0 && shift == 0 && stride == 1 && std::numeric_limits<float>::is_iec559) {
    const int zero_begin = (live_bins + 1) / 2;
    const int zero_end = (N2 + 1 - live_bins) / 2;
    if (zero_begin < zero_end) {
      prerotate(0, zero_begin + 1);
      std::fill(first + zero_begin + 1, first + zero_end, first[zero_begin]);
      std::fill(first + N4 + zero_begin + 1, first + N4 + zero_end, first[N4 + zero_begin]);
      live_tail = zero_end;
    }
  }
  prerotate(live_tail, N4);
  celt_fft(first, first == work ? scratch : work, shift, live_tail != 0 ? live_bins : -1);
  int i = 0;
  const int pairs = (N4 + 1) >> 1;
#if defined(OPUSCPP_FFT_LANES)
  if (fft_lanes_rounding() && opuscpp_simd::finite_samples(scratch, N2)) {
    constexpr int lanes = sizeof(fft_vec) / sizeof(float);
    for (; i + lanes <= pairs; i += lanes) {
      const int back = N4 - i - lanes;
      const auto fr = fft_load(scratch + i), fi = fft_load(scratch + N4 + i);
      const auto lr = fft_load(scratch + back), li = fft_load(scratch + N4 + back);
      const auto first_cos = fft_load(trig + i), first_sin = fft_load(trig + N4 + i);
      const auto last_cos = fft_load(trig + back), last_sin = fft_load(trig + N4 + back);
      fft_store_interleaved(work + 2 * i, fi * first_cos + fr * first_sin, fft_reverse(li * last_sin - lr * last_cos));
      fft_store_interleaved(work + 2 * back, li * last_cos + lr * last_sin, fft_reverse(fi * first_sin - fr * first_cos));
    }
  }
#endif
  for (; i < pairs; ++i) {
    const int mirror = N4 - i - 1;
    const float fr = scratch[i], fi = scratch[N4 + i], lr = scratch[mirror], li = scratch[N4 + mirror];
    work[2 * i] = fi * trig[i] + fr * trig[N4 + i];
    work[2 * mirror + 1] = fi * trig[N4 + i] - fr * trig[i];
    work[2 * mirror] = li * trig[mirror] + lr * trig[N2 - i - 1];
    work[2 * i + 1] = li * trig[N2 - i - 1] - lr * trig[mirror];
  }
}

static void clt_mdct_backward_short(const float* in, float* out, int shift, int stride) {
  float scratch[celt_max_frame_samples / 2];
  clt_mdct_backward_transform(in, out, shift, stride, scratch);
}

static void clt_mdct_backward_overlap_c(float* out) {
  for (int i = 0; i < celt_default_overlap / 2; ++i) {
    const int mirror = celt_default_overlap - 1 - i;
    const float low = out[i], high = out[mirror], a = celt_tables.window[i], b = celt_tables.window[mirror];
    out[i] = low * b - high * a;
    out[mirror] = low * a + high * b;
  }
}

static void clt_mdct_backward_c(float* in, float* out, float* mirror, int shift, int stride, int live_bins) {
  if (shift == 0)
    clt_mdct_backward_transform(in, out, shift, stride, in, live_bins);
  else
    clt_mdct_backward_short(in, out, shift, stride);
  if (mirror != nullptr) {
    copy_n_items(out + (celt_default_overlap >> 1), static_cast<std::size_t>((celt_mdct_size >> shift) >> 1), mirror + (celt_default_overlap >> 1));
    clt_mdct_backward_overlap_c(mirror);
  }
  clt_mdct_backward_overlap_c(out);
}

#if defined(OPUSCPP_SIMD_AVX2) && FLT_EVAL_METHOD == 0
struct pitch_fft_complex_pair {
  __m256 real, imag;
};

static inline auto add_pair(__m256 a, __m256 b) -> __m256 {
  return _mm256_add_ps(a, b);
}

static inline auto sub_pair(__m256 a, __m256 b) -> __m256 {
  return _mm256_sub_ps(a, b);
}

static inline auto mul_pair(__m256 a, __m256 b) -> __m256 {
  return _mm256_mul_ps(a, b);
}

static inline auto load_pair(const float* data) -> __m256 {
  return _mm256_loadu_ps(data);
}

static inline void store_pair(float* dst, __m256 values) {
  _mm256_storeu_ps(dst, values);
}

static inline auto pitch_fft_broadcast(float value) -> __m256 {
  return _mm256_set1_ps(value);
}

static inline auto pitch_fft_lane4(float a, float b, float c, float d) -> __m256 {
  const auto quad = _mm_setr_ps(a, b, c, d);
  return _mm256_insertf128_ps(_mm256_castps128_ps256(quad), quad, 1);
}

static inline void pitch_fft_transpose4(float* dst, __m256 a, __m256 b, __m256 c, __m256 d) {
  const auto rows = fft_transpose4(a, b, c, d);
  for (int row = 0; row < 4; ++row)
    _mm256_storeu_ps(dst + 8 * row, rows.lanes[row]);
}

static inline auto pitch_fft_read_input(const float* x, const float* y, float factor_x, float factor_y, int p, bool zero_x) -> pitch_fft_complex_pair {
  const auto join = [](__m128 a, __m128 b) {
    return _mm256_insertf128_ps(_mm256_castps128_ps256(a), b, 1);
  };
  const auto xl = zero_x ? _mm_setzero_ps() : _mm_loadu_ps(x + 2 * p);
  const auto xh = zero_x ? _mm_setzero_ps() : _mm_loadu_ps(x + 2 * p + 4);
  const auto yl = _mm_loadu_ps(y + 2 * p), yh = _mm_loadu_ps(y + 2 * p + 4);
  const auto scale = join(_mm_set1_ps(factor_x), _mm_set1_ps(factor_y));
  return {_mm256_mul_ps(join(_mm_shuffle_ps(xl, xh, 0x88), _mm_shuffle_ps(yl, yh, 0x88)), scale),
          _mm256_mul_ps(join(_mm_shuffle_ps(xl, xh, 0xdd), _mm_shuffle_ps(yl, yh, 0xdd)), scale)};
}

static inline void pitch_fft_store_frequency(float* frequency, int pos, pitch_fft_complex_pair value) {
  constexpr int half = 240, plane = 2 * half;
  _mm_storeu_ps(frequency + pos, _mm256_castps256_ps128(value.real));
  _mm_storeu_ps(frequency + half + pos, _mm256_castps256_ps128(value.imag));
  _mm_storeu_ps(frequency + plane + pos, _mm256_extractf128_ps(value.real, 1));
  _mm_storeu_ps(frequency + plane + half + pos, _mm256_extractf128_ps(value.imag, 1));
}

static inline auto pitch_fft_negate(fft_vec values) -> fft_vec {
  return _mm256_xor_ps(values, _mm256_castsi256_ps(_mm256_set1_epi32(std::numeric_limits<int>::min())));
}
#elif defined(OPUSCPP_SIMD_NEON) && FLT_EVAL_METHOD == 0
struct pitch_fft_neon_pair {
  float32x4_t x, y;
};
struct pitch_fft_complex_pair {
  pitch_fft_neon_pair real, imag;
};

static inline auto add_pair(pitch_fft_neon_pair a, pitch_fft_neon_pair b) -> pitch_fft_neon_pair {
  return {vaddq_f32(a.x, b.x), vaddq_f32(a.y, b.y)};
}

static inline auto sub_pair(pitch_fft_neon_pair a, pitch_fft_neon_pair b) -> pitch_fft_neon_pair {
  return {vsubq_f32(a.x, b.x), vsubq_f32(a.y, b.y)};
}

static inline auto mul_pair(pitch_fft_neon_pair a, float32x4_t b) -> pitch_fft_neon_pair {
  return {vmulq_f32(a.x, b), vmulq_f32(a.y, b)};
}

static inline auto load_pair(const float* data) -> pitch_fft_neon_pair {
  return {vld1q_f32(data), vld1q_f32(data + 4)};
}

static inline void store_pair(float* dst, pitch_fft_neon_pair values) {
  vst1q_f32(dst, values.x);
  vst1q_f32(dst + 4, values.y);
}

static inline auto pitch_fft_broadcast(float value) -> float32x4_t {
  return vdupq_n_f32(value);
}

static inline auto pitch_fft_lane4(float a, float b, float c, float d) -> float32x4_t {
  const float values[]{a, b, c, d};
  return vld1q_f32(values);
}

static inline void pitch_fft_transpose4(float* dst, pitch_fft_neon_pair a, pitch_fft_neon_pair b,
                                        pitch_fft_neon_pair c, pitch_fft_neon_pair d) {
  const auto transpose = [](float* output, float32x4_t a, float32x4_t b, float32x4_t c, float32x4_t d) {
    const auto ab0 = vzip1q_f32(a, b), cd0 = vzip1q_f32(c, d);
    const auto ab1 = vzip2q_f32(a, b), cd1 = vzip2q_f32(c, d);
    vst1q_f32(output, vcombine_f32(vget_low_f32(ab0), vget_low_f32(cd0)));
    vst1q_f32(output + 8, vcombine_f32(vget_high_f32(ab0), vget_high_f32(cd0)));
    vst1q_f32(output + 16, vcombine_f32(vget_low_f32(ab1), vget_low_f32(cd1)));
    vst1q_f32(output + 24, vcombine_f32(vget_high_f32(ab1), vget_high_f32(cd1)));
  };
  transpose(dst, a.x, b.x, c.x, d.x);
  transpose(dst + 4, a.y, b.y, c.y, d.y);
}

static inline auto pitch_fft_read_input(const float* x, const float* y, float factor_x, float factor_y, int p, bool zero_x) -> pitch_fft_complex_pair {
  const auto yy = vld2q_f32(y + 2 * p);
  const auto zero = vdupq_n_f32(0.f);
  const auto xx = zero_x ? float32x4x2_t{{zero, zero}} : vld2q_f32(x + 2 * p);
  return {{vmulq_n_f32(xx.val[0], factor_x), vmulq_n_f32(yy.val[0], factor_y)},
          {vmulq_n_f32(xx.val[1], factor_x), vmulq_n_f32(yy.val[1], factor_y)}};
}

static inline void pitch_fft_store_frequency(float* frequency, int pos, pitch_fft_complex_pair value) {
  constexpr int half = 240, plane = 2 * half;
  vst1q_f32(frequency + pos, value.real.x);
  vst1q_f32(frequency + half + pos, value.imag.x);
  vst1q_f32(frequency + plane + pos, value.real.y);
  vst1q_f32(frequency + plane + half + pos, value.imag.y);
}

static inline void store_pair(float* dst, float32x4_t values) {
  vst1q_f32(dst, values);
}

static inline auto pitch_fft_negate(fft_vec values) -> fft_vec {
  return vnegq_f32(values);
}

static inline auto add_pair(float32x4_t a, float32x4_t b) -> float32x4_t {
  return vaddq_f32(a, b);
}

static inline auto sub_pair(float32x4_t a, float32x4_t b) -> float32x4_t {
  return vsubq_f32(a, b);
}

static inline auto mul_pair(float32x4_t a, float32x4_t b) -> float32x4_t {
  return vmulq_f32(a, b);
}
#endif

#if (defined(OPUSCPP_SIMD_AVX2) || defined(OPUSCPP_SIMD_NEON)) && FLT_EVAL_METHOD == 0
static inline auto operator+(pitch_fft_complex_pair a, pitch_fft_complex_pair b) -> pitch_fft_complex_pair {
  return {add_pair(a.real, b.real), add_pair(a.imag, b.imag)};
}

static inline auto operator-(pitch_fft_complex_pair a, pitch_fft_complex_pair b) -> pitch_fft_complex_pair {
  return {sub_pair(a.real, b.real), sub_pair(a.imag, b.imag)};
}

static inline auto operator*(pitch_fft_complex_pair a, float b) -> pitch_fft_complex_pair {
  const auto weight = pitch_fft_broadcast(b);
  return {mul_pair(a.real, weight), mul_pair(a.imag, weight)};
}

template <typename Lane>
static inline auto pitch_fft_rotate(pitch_fft_complex_pair a, Lane real, Lane imag) -> pitch_fft_complex_pair {
  return {sub_pair(mul_pair(a.real, real), mul_pair(a.imag, imag)),
          add_pair(mul_pair(a.real, imag), mul_pair(a.imag, real))};
}

static inline auto pitch_fft_rotate(pitch_fft_complex_pair a, kiss_twiddle_cpx phase) -> pitch_fft_complex_pair {
  return pitch_fft_rotate(a, pitch_fft_broadcast(phase.r), pitch_fft_broadcast(phase.i));
}

static inline std::array<pitch_fft_complex_pair, 4> pitch_fft_radix4(
    pitch_fft_complex_pair a, pitch_fft_complex_pair b, pitch_fft_complex_pair c, pitch_fft_complex_pair d) {
  const auto t0 = a + c, t1 = a - c, t2 = b + d, t3 = b - d;
  return {t0 + t2,
          pitch_fft_complex_pair{add_pair(t1.real, t3.imag), sub_pair(t1.imag, t3.real)},
          t0 - t2,
          pitch_fft_complex_pair{sub_pair(t1.real, t3.imag), add_pair(t1.imag, t3.real)}};
}

static void pitch_fft_forward_pair(const float* x, const float* y, float factor_x, float factor_y,
                                   std::span<float, 960> frequency, std::span<float, 960> workspace) {
  constexpr int half = 240, plane = 2 * half;
  const auto* twiddles = celt_tables.fft_twiddles.data();
  const auto read_input = [&](int p, bool zero_x) -> pitch_fft_complex_pair {
    return pitch_fft_read_input(x, y, factor_x, factor_y, p, zero_x);
  };
  float* const first = frequency.data();
  for (int p = 0; p < 60; p += 4) {
    auto z = pitch_fft_radix4(read_input(p, false), read_input(p + 60, false),
                              read_input(p + 120, true), read_input(p + 180, true));
    for (int digit = 1; digit < 4; ++digit) {
      const auto a = twiddles[2 * digit * p], b = twiddles[2 * digit * (p + 1)];
      const auto c = twiddles[2 * digit * (p + 2)], d = twiddles[2 * digit * (p + 3)];
      z[digit] = pitch_fft_rotate(z[digit], pitch_fft_lane4(a.r, b.r, c.r, d.r), pitch_fft_lane4(a.i, b.i, c.i, d.i));
    }
    pitch_fft_transpose4(first + 8 * p, z[0].real, z[1].real, z[2].real, z[3].real);
    pitch_fft_transpose4(first + plane + 8 * p, z[0].imag, z[1].imag, z[2].imag, z[3].imag);
  }

  const auto load = [](const float* data, int stride, int pos) -> pitch_fft_complex_pair {
    return {load_pair(data + pos), load_pair(data + stride + pos)};
  };
  const auto store = [](float* data, int stride, int pos, pitch_fft_complex_pair value) {
    store_pair(data + pos, value.real);
    store_pair(data + stride + pos, value.imag);
  };
  float* const second = workspace.data();
  for (int p = 0; p < 15; ++p) {
    const int in = 8 * p, out = 32 * p;
    const auto z = pitch_fft_radix4(load(first, plane, in), load(first, plane, in + 120),
                                    load(first, plane, in + 240), load(first, plane, in + 360));
    store(second, plane, out, z[0]);
    for (int digit = 1; digit < 4; ++digit)
      store(second, plane, out + 8 * digit, pitch_fft_rotate(z[digit], twiddles[8 * p * digit]));
  }

  alignas(32) std::array<float, 240> tail;
  for (int column = 0; column < 32; column += 8) {
    for (int p = 0; p < 5; ++p) {
      const int in = column + 32 * p, out = 8 * p;
      const auto a = load(second, plane, in), b = load(second, plane, in + 160), c = load(second, plane, in + 320);
      const auto sum = b + c, dif = (b - c) * 0.8660254037844386f;
      const auto mid = a - sum * .5f;
      store(tail.data(), 120, out, a + sum);
      store(tail.data(), 120, out + 40,
            pitch_fft_rotate({add_pair(mid.real, dif.imag), sub_pair(mid.imag, dif.real)}, twiddles[32 * p]));
      store(tail.data(), 120, out + 80,
            pitch_fft_rotate({sub_pair(mid.real, dif.imag), add_pair(mid.imag, dif.real)}, twiddles[64 * p]));
    }
    for (int group = 0; group < 3; ++group) {
      const int in = 40 * group, out = column / 2 + 16 * group;
      const auto a = load(tail.data(), 120, in);
      const auto b = load(tail.data(), 120, in + 8), c = load(tail.data(), 120, in + 16);
      const auto d = load(tail.data(), 120, in + 24), e = load(tail.data(), 120, in + 32);
      const auto s14 = b + e, s23 = c + d, d14 = b - e, d23 = c - d;
      constexpr float c1 = 0.30901699437494745f, s1 = 0.9510565162951535f;
      constexpr float c2 = -0.8090169943749475f, s2 = 0.5877852522924731f;
      const auto e1 = a + s14 * c1 + s23 * c2, f1 = d14 * s1 + d23 * s2;
      const auto e2 = a + s14 * c2 + s23 * c1, f2 = d14 * s2 - d23 * s1;
      pitch_fft_store_frequency(frequency.data(), out, a + s14 + s23);
      pitch_fft_store_frequency(frequency.data(), out + 48, {add_pair(e1.real, f1.imag), sub_pair(e1.imag, f1.real)});
      pitch_fft_store_frequency(frequency.data(), out + 96, {add_pair(e2.real, f2.imag), sub_pair(e2.imag, f2.real)});
      pitch_fft_store_frequency(frequency.data(), out + 144, {sub_pair(e2.real, f2.imag), add_pair(e2.imag, f2.real)});
      pitch_fft_store_frequency(frequency.data(), out + 192, {sub_pair(e1.real, f1.imag), add_pair(e1.imag, f1.real)});
    }
  }
}

struct pitch_fft_pack_complex {
  fft_vec r, i;
};

[[nodiscard]] static int pitch_fft_pack_spectrum(float* spectrum, const float* x, const float* y) noexcept {
  constexpr int half = 240, lanes = sizeof(fft_vec) / sizeof(float);
  const auto unpack_scale = pitch_fft_broadcast(.5f);
  const auto spectrum_scale = pitch_fft_broadcast(1.f / half);
  const auto unpack = [&](const float* frequency, int k) {
    const auto ar = fft_load(frequency + k);
    const auto ai = fft_load(frequency + half + k);
    const auto br = fft_reverse(fft_load(frequency + half - k - (lanes - 1)));
    const auto bi = fft_reverse(fft_load(frequency + 2 * half - k - (lanes - 1)));
    return std::array{
        pitch_fft_pack_complex{mul_pair(unpack_scale, add_pair(ar, br)),
                               mul_pair(unpack_scale, sub_pair(ai, bi))},
        pitch_fft_pack_complex{mul_pair(unpack_scale, add_pair(ai, bi)),
                               mul_pair(unpack_scale, sub_pair(br, ar))}};
  };
  const auto correlate = [](pitch_fft_pack_complex a, pitch_fft_pack_complex b) {
    return pitch_fft_pack_complex{add_pair(mul_pair(a.r, b.r), mul_pair(a.i, b.i)),
                                  sub_pair(mul_pair(a.r, b.i), mul_pair(a.i, b.r))};
  };
  int k = 1;
  for (; k + lanes <= half / 2; k += lanes) {
    const auto [xe, xo] = unpack(x, k);
    const auto [ye, yo] = unpack(y, k);
    const auto a = correlate(xe, ye);
    const auto b = correlate(xo, yo);
    const auto even_r = add_pair(a.r, b.r);
    const auto even_i = add_pair(a.i, b.i);
    const auto c = correlate(xe, yo);
    const auto d = correlate(xo, ye);
    const auto wr = fft_load(celt_tables.pitch_twiddles[0].data() + k);
    const auto wi = fft_load(celt_tables.pitch_twiddles[1].data() + k);
    const auto odd_r = add_pair(c.r, add_pair(mul_pair(d.r, wr), mul_pair(d.i, wi)));
    const auto odd_i = add_pair(c.i, sub_pair(mul_pair(d.i, wr), mul_pair(d.r, wi)));
    const auto v0 = mul_pair(sub_pair(even_r, odd_i), spectrum_scale);
    const auto v1 = mul_pair(pitch_fft_negate(add_pair(even_i, odd_r)), spectrum_scale);
    const auto v2 = mul_pair(add_pair(even_r, odd_i), spectrum_scale);
    const auto v3 = mul_pair(sub_pair(even_i, odd_r), spectrum_scale);
    store_pair(spectrum + k, v0);
    store_pair(spectrum + half + k, v1);
    store_pair(spectrum + half - k - (lanes - 1), fft_reverse(v2));
    store_pair(spectrum + 2 * half - k - (lanes - 1), fft_reverse(v3));
  }
  return k;
}
#endif

template <int Count, int Checked = Count>
[[nodiscard]] static bool pitch_fft_bounds(const float* input, opus_uint32& peak, int& minimum) noexcept {
  constexpr auto bound = std::bit_cast<opus_uint32>(1e12f);
  int i = 0;
#if defined(OPUSCPP_SIMD_AVX2) && FLT_EVAL_METHOD == 0
  static_assert(Count % 8 == 0);
  const auto mask = _mm256_set1_epi32(0x7fffffff);
  const auto limit = _mm256_set1_epi32(static_cast<int>(bound));
  const auto zero = _mm256_setzero_si256();
  const auto unused_exp = _mm256_set1_epi32(255);
  auto peak8 = zero, min8 = unused_exp, invalid = zero;
  for (; i < Count; i += 8) {
    const auto bits = _mm256_castps_si256(_mm256_loadu_ps(input + i));
    const auto abs_bits = _mm256_and_si256(bits, mask);
    const auto exp = _mm256_srli_epi32(abs_bits, 23);
    const auto iszero = _mm256_cmpeq_epi32(abs_bits, zero);
    const auto denormal = _mm256_andnot_si256(iszero, _mm256_cmpeq_epi32(exp, zero));
    invalid = _mm256_or_si256(invalid, _mm256_or_si256(denormal, _mm256_cmpgt_epi32(abs_bits, limit)));
    peak8 = _mm256_max_epi32(peak8, abs_bits);
    min8 = _mm256_min_epi32(min8, _mm256_blendv_epi8(exp, unused_exp, iszero));
  }
  if (!_mm256_testz_si256(invalid, invalid))
    return false;
  std::array<opus_int32, 8> peaks, mins;
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(peaks.data()), peak8);
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(mins.data()), min8);
  peak = static_cast<opus_uint32>(std::ranges::max(peaks));
  minimum = std::ranges::min(mins);
#elif defined(OPUSCPP_SIMD_NEON) && FLT_EVAL_METHOD == 0
  static_assert(Count % 4 == 0);
  const auto mask = vdupq_n_u32(0x7fffffff);
  const auto limit = vdupq_n_u32(bound);
  auto peak4 = vdupq_n_u32(0), min4 = vdupq_n_u32(255), invalid = peak4;
  for (; i < Count; i += 4) {
    const auto bits = vandq_u32(vreinterpretq_u32_f32(vld1q_f32(input + i)), mask);
    const auto exponent = vshrq_n_u32(bits, 23);
    const auto zero_sample = vceqzq_u32(bits);
    const auto denormal = vbicq_u32(vceqzq_u32(exponent), zero_sample);
    invalid = vorrq_u32(invalid, vorrq_u32(denormal, vcgtq_u32(bits, limit)));
    peak4 = vmaxq_u32(peak4, bits);
    min4 = vminq_u32(min4, vbslq_u32(zero_sample, vdupq_n_u32(255), exponent));
  }
  if (vmaxvq_u32(invalid) != 0)
    return false;
  peak = vmaxvq_u32(peak4);
  minimum = static_cast<int>(vminvq_u32(min4));
#endif
  for (; i < Checked; ++i) {
    const auto bits = std::bit_cast<opus_uint32>(input[i]) & 0x7fffffffU;
    const int exponent = static_cast<int>(bits >> 23);
    if (bits > bound || (bits != 0 && exponent == 0))
      return false;
    if (i < Count) {
      peak = std::max(peak, bits);
      if (bits != 0)
        minimum = std::min(minimum, exponent);
    }
  }
  return true;
}

[[nodiscard]] static bool pitch_fft_restore(float* output, int undo_shift) noexcept {
  const int lower = std::max(1, 1 - undo_shift), upper = std::min(254, 254 - undo_shift);
  const auto delta = static_cast<opus_uint32>(undo_shift) << 23;
#if defined(OPUSCPP_SIMD_AVX2) && FLT_EVAL_METHOD == 0
  const auto low = _mm256_set1_epi32(lower), high = _mm256_set1_epi32(upper);
  const auto mask = _mm256_set1_epi32(0x7fffffff);
  const auto zero = _mm256_setzero_si256();
  const auto shift = _mm256_set1_epi32(std::bit_cast<opus_int32>(delta));
  auto invalid = zero;
  for (int plane : {0, 240}) {
    for (int i = 0; i < 120; i += 8) {
      const auto bits = _mm256_castps_si256(_mm256_loadu_ps(output + plane + i));
      const auto abs_bits = _mm256_and_si256(bits, mask);
      const auto exp = _mm256_srli_epi32(abs_bits, 23);
      const auto outside = _mm256_or_si256(_mm256_cmpgt_epi32(low, exp), _mm256_cmpgt_epi32(exp, high));
      const auto iszero = _mm256_cmpeq_epi32(abs_bits, zero);
      invalid = _mm256_or_si256(invalid, _mm256_andnot_si256(iszero, outside));
      const auto scaled_bits = _mm256_add_epi32(bits, _mm256_andnot_si256(iszero, shift));
      _mm256_storeu_ps(output + plane + i, _mm256_castsi256_ps(scaled_bits));
    }
  }
  return _mm256_testz_si256(invalid, invalid) != 0;
#elif defined(OPUSCPP_SIMD_NEON) && FLT_EVAL_METHOD == 0
  const auto low = vdupq_n_u32(static_cast<opus_uint32>(lower));
  const auto high = vdupq_n_u32(static_cast<opus_uint32>(upper));
  const auto mask = vdupq_n_u32(0x7fffffff);
  const auto shift = vdupq_n_u32(delta);
  auto invalid = vdupq_n_u32(0);
  for (int plane : {0, 240}) {
    for (int i = 0; i < 120; i += 4) {
      const auto bits = vreinterpretq_u32_f32(vld1q_f32(output + plane + i));
      const auto magnitude = vandq_u32(bits, mask);
      const auto exponent = vshrq_n_u32(magnitude, 23);
      const auto nonzero = vtstq_u32(magnitude, magnitude);
      invalid = vorrq_u32(invalid, vandq_u32(nonzero, vorrq_u32(vcltq_u32(exponent, low), vcgtq_u32(exponent, high))));
      vst1q_f32(output + plane + i, vreinterpretq_f32_u32(vaddq_u32(bits, vandq_u32(nonzero, shift))));
    }
  }
  return vmaxvq_u32(invalid) == 0;
#else
  bool valid = true;
  for (int plane : {0, 240}) {
    for (int i = 0; i < 120; ++i) {
      const auto bits = std::bit_cast<opus_uint32>(output[plane + i]);
      const auto magnitude = bits & 0x7fffffffU;
      const int exponent = static_cast<int>(magnitude >> 23);
      valid = valid && (magnitude == 0 || (exponent >= lower && exponent <= upper));
      output[plane + i] = std::bit_cast<float>(magnitude == 0 ? bits : bits + delta);
    }
  }
  return valid;
#endif
}

static bool pitch_coarse_fft480(std::span<const opus_val16, 240> x, std::span<const opus_val16, 484> y,
                                std::span<opus_val32, celt_max_pitch_period / 2> correlation) {
  static_assert(sizeof(opus_val16) == sizeof(opus_uint32));
  static_assert(std::numeric_limits<opus_val16>::is_iec559 && std::numeric_limits<opus_val16>::digits == 24);
  opus_uint32 peak_x = 0, peak_y = 0;
  int minimum_x = 255, minimum_y = 255;
  if (!pitch_fft_bounds<240>(x.data(), peak_x, minimum_x) || !pitch_fft_bounds<480, 484>(y.data(), peak_y, minimum_y))
    return false;
  if (peak_x == 0 || peak_y == 0 || std::fegetround() != FE_TONEAREST)
    return false;
  const int shift_x = 127 - static_cast<int>(peak_x >> 23);
  const int shift_y = 127 - static_cast<int>(peak_y >> 23);
  const int undo_shift = -shift_x - shift_y;
  if (minimum_x + shift_x < 1 || minimum_y + shift_y < 1 || undo_shift < -126 || undo_shift > 127)
    return false;
  const auto power_of_two = [](int shift) {
    return std::bit_cast<float>(static_cast<opus_uint32>(shift + 127) << 23);
  };
  const float factor_x = power_of_two(shift_x);
  const float factor_y = power_of_two(shift_y);
  std::fenv_t original_environment;
  if (!hold_codec_environment(original_environment))
    return false;

  constexpr int half = 240;
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
  std::array<float, 4 * half> frequency, workspace;
  pitch_fft_forward_pair(x.data(), y.data(), factor_x, factor_y, frequency, workspace);
  auto* x_frequency = frequency.data();
  auto* y_frequency = x_frequency + 2 * half;
  auto* spectrum = workspace.data();
#else
  std::array<float, 2 * half> x_buffer, y_buffer, scratch;
  for (int i = 0; i < half; ++i) {
    x_buffer[i] = i < half / 2 ? x[2 * i] * factor_x : 0.f;
    x_buffer[half + i] = i < half / 2 ? x[2 * i + 1] * factor_x : 0.f;
    y_buffer[i] = y[2 * i] * factor_y;
    y_buffer[half + i] = y[2 * i + 1] * factor_y;
  }
  auto* x_frequency = celt_fft<true>(x_buffer.data(), scratch.data(), 1);
  auto* free_buffer = x_frequency == x_buffer.data() ? scratch.data() : x_buffer.data();
  auto* y_frequency = celt_fft<true>(y_buffer.data(), free_buffer, 1);
  auto* spectrum = y_frequency == y_buffer.data() ? free_buffer : y_buffer.data();

#endif

  constexpr float scale = 1.f / half;
  for (const int k : {0, half / 2}) {
    const float xe = x_frequency[k], xo = x_frequency[half + k];
    const float ye = y_frequency[k], yo = y_frequency[half + k];
    const float shift = k == 0 ? 1.f : -1.f;
    spectrum[k] = (xe * ye + xo * yo) * scale;
    spectrum[half + k] = -(xe * yo + shift * xo * ye) * scale;
  }
  const auto unpack = [](const float* frequency, int k) {
    const float ar = frequency[k], ai = frequency[half + k];
    const float br = frequency[half - k], bi = frequency[2 * half - k];
    return std::array{kiss_twiddle_cpx{.5f * (ar + br), .5f * (ai - bi)},
                      kiss_twiddle_cpx{.5f * (ai + bi), .5f * (br - ar)}};
  };
  const auto correlate = [](kiss_twiddle_cpx a, kiss_twiddle_cpx b) -> kiss_twiddle_cpx {
    return {a.r * b.r + a.i * b.i, a.r * b.i - a.i * b.r};
  };
  int k = 1;
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
  k = pitch_fft_pack_spectrum(spectrum, x_frequency, y_frequency);
#endif
  for (; k < half / 2; ++k) {
    const auto [xe, xo] = unpack(x_frequency, k);
    const auto [ye, yo] = unpack(y_frequency, k);
    const auto even_first = correlate(xe, ye);
    const auto even_second = correlate(xo, yo);
    const float even_real = even_first.r + even_second.r;
    const float even_imaginary = even_first.i + even_second.i;
    const auto odd_first = correlate(xe, yo);
    const auto odd_second = correlate(xo, ye);
    const auto root = celt_tables.fft_twiddles[2 * k];
    const float odd_real = odd_first.r + (odd_second.r * root.r + odd_second.i * root.i);
    const float odd_imaginary = odd_first.i + (odd_second.i * root.r - odd_second.r * root.i);
    spectrum[k] = (even_real - odd_imaginary) * scale;
    spectrum[half + k] = -(even_imaginary + odd_real) * scale;
    spectrum[half - k] = (even_real + odd_imaginary) * scale;
    spectrum[2 * half - k] = (even_imaginary - odd_real) * scale;
  }
  float* res = celt_fft<true>(spectrum, x_frequency, 1);

  if (!pitch_fft_restore(res, undo_shift) || std::fetestexcept(FE_INVALID | FE_OVERFLOW | FE_UNDERFLOW | FE_DIVBYZERO) != 0 ||
      std::feupdateenv(&original_environment) != 0) {
    std::fesetenv(&original_environment);
    return false;
  }
  celt_pitch_xcorr(x.data(), y.data() + 240, correlation.data() + 240, 240, 4);
  for (int k = 0; k < half / 2; ++k) {
    correlation[2 * k] = res[k];
    correlation[2 * k + 1] = -res[half + k];
  }
  return true;
}

static constexpr float round_classifier_coefficient(double value) noexcept {
  const auto millionths = static_cast<int>(value * 1'000'000.0 + (value < 0.0 ? -.5 : .5));
  return static_cast<float>(millionths / 1'000'000.0);
}

static constexpr auto classical_analysis_window = [] {
  std::array<float, 240> values{};
  for (std::size_t i = 0; i < values.size(); ++i) {
    const double sine = celt_sine(std::numbers::pi * (i + 1) / (2 * values.size()));
    values[i] = round_classifier_coefficient(sine * sine);
  }
  return values;
}();
static const int classical_tbands[19] = {4, 8, 12, 16, 20, 24, 28, 32, 40, 48, 56, 64, 80, 96, 112, 136, 160, 192, 240};

/* Private port of the Opus speech/music classifier for the authorized private trial.
   Ported from Opus src/analysis.c, src/mlp.c and src/mlp_data.c at pinned commit
   503d81b138d76621aae4b12786e90de48aa8db3a.

   Copyright (c) 2011 Xiph.Org Foundation
   Copyright (c) 2008-2011 Octasic Inc.
   Copyright (c) 2012-2017 Jean-Marc Valin
   Written by Jean-Marc Valin

   Redistribution and use in source and binary forms, with or without
   modification, are permitted provided that the following conditions
   are met:

   - Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.

   - Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
   ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
   LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
   A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR
   CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
   EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
   PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
   PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
   LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
   NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
   SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. */

static constexpr auto classifier_dct_storage = [] {
  constexpr std::size_t bands = 16, coefficients = 4;
  struct Dct {
    float values[bands * coefficients];
  };
  Dct dct{};
  for (std::size_t coefficient = 0; coefficient < coefficients; ++coefficient) {
    const double scale = coefficient == 0 ? .25 : std::numbers::sqrt2 / 4;
    for (std::size_t band = 0; band < bands; ++band) {
      const double phase = std::numbers::pi * (band + .5) * coefficient / bands;
      dct.values[coefficient * bands + band] = round_classifier_coefficient(scale * celt_cosine(phase));
    }
  }
  return dct;
}();
static constexpr const auto& classifier_dct_table = classifier_dct_storage.values;

static const float classifier_std_feature_bias[9] = {
    5.684947f, 3.475288f, 1.770634f, 1.599784f, 3.773215f,
    2.163313f, 1.260756f, 1.116868f, 1.918795f};

static float classifier_sqrt_d(double x) {
  return static_cast<float>(std::sqrt(x));
}

static float classifier_fast_atan2f(float y, float x) {
  const float cA = 0.43157974f;
  const float cB = 0.67848403f;
  const float cC = 0.08595542f;
  const float cE = static_cast<float>(3.14159265358979323846 / 2);
  float x2, y2;
  x2 = x * x;
  y2 = y * y;
  if (x2 + y2 < 1e-18f) {
    return 0;
  }
  if (x2 < y2) {
    float den = (y2 + cB * x2) * (y2 + cC * x2);
    return -x * y * (y2 + cA * x2) / den + (y < 0 ? -cE : cE);
  } else {
    float den = (x2 + cB * y2) * (x2 + cC * y2);
    return x * y * (x2 + cA * y2) / den + (y < 0 ? -cE : cE) - (x * y < 0 ? -cE : cE);
  }
}

static const opus_int8 classifier_layer0_weights[800] = {-30, -9, 2, -12, 5, -1, 8, 9,
                                                         9, 8, -13, 18, -17, -34, -5, 17,
                                                         -11, 0, -4, 10, 2, 10, 15, -8,
                                                         2, -1, 0, 5, 13, -3, -16, 1,
                                                         -5, 3, 7, -28, -13, 6, 36, -3,
                                                         19, -60, -17, -28, 7, -11, -30, -7,
                                                         2, -42, -21, -3, 6, -22, 33, -9,
                                                         7, -30, 21, -14, 24, -11, -20, -18,
                                                         -5, -12, 12, -49, -50, -49, 16, 9,
                                                         -37, -1, 9, 34, -13, -31, -31, 12,
                                                         16, 44, -42, 2, -9, 8, -18, -6,
                                                         9, 36, 19, 11, 13, 12, -21, 3,
                                                         -28, -12, 3, 33, 25, -14, 11, 1,
                                                         -94, -39, 18, -12, -11, -15, -7, 49,
                                                         52, 10, -43, 9, 57, 8, 21, -6,
                                                         14, -15, 44, -8, 7, -30, -13, -2,
                                                         -9, 25, -2, -127, 18, -11, -52, 26,
                                                         -27, 27, 10, -10, 7, 43, 6, -24,
                                                         41, 10, -18, -27, 10, 17, 9, 10,
                                                         -17, -10, 20, -6, 22, 55, 35, -80,
                                                         36, 25, -24, -36, 15, 9, -19, 88,
                                                         19, 64, -51, -35, 17, 0, -7, 41,
                                                         -16, 27, 4, 15, -1, 18, -16, 47,
                                                         -39, -54, -8, 13, -25, -20, 102, -18,
                                                         -5, 44, 11, -28, 71, 2, -51, -5,
                                                         5, 2, -83, -9, -29, 8, 21, -53,
                                                         58, -37, -7, 13, 38, 9, 34, -1,
                                                         -41, 21, 4, -24, -36, -33, -21, 32,
                                                         75, -2, 1, -68, -1, 47, -29, 32,
                                                         20, 12, -65, -87, 5, 16, -12, 24,
                                                         40, 15, 7, 19, -26, -17, 17, 6,
                                                         -2, -37, -30, -9, 32, -127, -39, 0,
                                                         -31, -27, 4, -22, 23, -6, -77, 35,
                                                         -61, 32, -37, -24, 13, -11, -1, -40,
                                                         -3, 17, -7, 13, 11, 59, -19, 10,
                                                         6, -18, 0, 13, 3, -6, -23, 19,
                                                         11, -17, 13, -1, -80, 40, -53, 69,
                                                         -29, -54, 0, -4, 33, -25, -2, 38,
                                                         35, 36, -15, 46, 2, -13, -16, -8,
                                                         -8, 12, -24, -9, -55, -5, -9, 32,
                                                         11, 7, 12, -18, -10, -86, -38, 54,
                                                         37, -25, 18, -43, 7, -27, -27, -54,
                                                         13, 9, 22, 70, 6, 35, -7, 23,
                                                         -15, -44, -6, 7, -66, -85, 32, 40,
                                                         -19, -9, -7, 12, -15, 7, 2, 6,
                                                         -35, 11, 28, 0, 26, 14, 1, 1,
                                                         4, 12, 18, 35, 22, -18, -3, 14,
                                                         -1, 7, 14, -8, -14, -3, 4, -3,
                                                         -19, -7, -1, -25, -27, 25, -26, -2,
                                                         33, -22, -27, -25, 4, -9, 7, 21,
                                                         26, -30, 10, -9, -20, 11, 27, 10,
                                                         5, -18, 14, -4, 2, -17, -5, -7,
                                                         -9, -13, 15, 29, 1, -10, -16, -10,
                                                         35, 36, -7, -22, -44, 17, 30, 22,
                                                         21, -1, 22, -11, 32, -8, -7, 5,
                                                         -10, 5, 30, -20, 29, -20, -34, 12,
                                                         -4, -6, 6, -13, 10, -5, -68, -1,
                                                         24, 9, 19, -24, -64, 31, 19, 27,
                                                         -26, 75, -45, 41, 39, -42, 8, 6,
                                                         23, -30, 16, -25, 30, 34, 8, -38,
                                                         -3, 18, 16, -31, 22, -4, -9, 1,
                                                         20, 9, 38, -32, 0, -45, 0, -6,
                                                         -13, 11, -25, -32, -22, 31, -24, -11,
                                                         -11, -4, -4, 20, -34, 22, 20, 9,
                                                         -25, 27, -5, 28, -29, 29, 6, 21,
                                                         -6, -18, 54, 4, -46, 23, 21, -14,
                                                         -31, 36, -41, -24, 4, 22, 10, 11,
                                                         7, 36, -32, -13, -52, -17, 24, 28,
                                                         -37, -36, -1, 24, 9, -38, 35, 48,
                                                         18, 2, -1, 45, 10, 39, 24, -38,
                                                         13, 8, -16, 8, 25, 11, 7, -29,
                                                         -11, 7, 20, -30, -38, -45, 14, -18,
                                                         -28, -9, 65, 61, 22, -53, -38, -16,
                                                         36, 46, 20, -39, 32, -61, -6, -6,
                                                         -36, -33, -18, -28, 56, 101, 45, 11,
                                                         -28, -23, -29, -61, 20, -47, 2, 48,
                                                         27, -17, 1, 40, 1, 3, -51, 15,
                                                         35, 28, 22, 35, 53, -61, -29, 12,
                                                         -6, -21, 10, 3, -20, 2, -25, 1,
                                                         -6, 31, 11, -3, 1, -10, -52, 6,
                                                         126, -105, 122, 127, -128, 127, 127, -128,
                                                         127, 108, 12, 127, 48, -128, -36, -128,
                                                         127, 127, -128, -128, 127, 89, -128, 127,
                                                         -128, -128, -128, 127, 127, -128, -128, -93,
                                                         -82, 20, 125, 65, -82, 127, 38, -74,
                                                         81, 88, -88, 79, 51, -47, -111, -26,
                                                         14, 83, -88, -112, 24, 35, -101, 98,
                                                         -99, -48, -45, 46, 83, -60, -79, 45,
                                                         -20, -41, 9, 4, 52, 54, 93, -10,
                                                         4, 13, 3, 123, 6, 94, -111, -69,
                                                         -14, -31, 10, 12, 53, -79, -11, -21,
                                                         -2, -44, -72, 92, 65, -57, 56, -38,
                                                         127, -56, -128, 127, 127, -128, 86, 117,
                                                         -75, -128, 127, -19, -99, -112, 127, -128,
                                                         127, -48, 114, 118, -128, -128, 117, -17,
                                                         -6, 121, -128, 127, -128, 82, 54, -106,
                                                         127, 127, -33, 100, -39, -23, 18, -78,
                                                         -34, -29, -1, -30, 127, -26, 127, -128,
                                                         126, -128, 27, -23, -79, -120, -127, 127,
                                                         72, 66, 29, 7, -66, -56, -117, -128};

static const opus_int8 classifier_layer0_bias[32] = {51, -16, 1, 13, -5, -6, -16, -7,
                                                     11, -6, 106, 26, 28, -14, 21, -29,
                                                     7, 18, -18, -17, 21, -17, -9, 20,
                                                     -25, -3, -34, 48, 11, -13, -31, -20};

static const opus_int8 classifier_layer1_weights[2304] = {22, -1, -7, 7, 29, -27, -31, -17,
                                                          -13, 33, 44, -8, 11, 33, 24, 78,
                                                          15, 19, 30, -2, -24, 5, 49, 5,
                                                          36, 29, -14, -11, -48, -33, 21, -42,
                                                          -38, -12, 55, -37, 54, -8, 1, 36,
                                                          17, 0, 51, 31, 59, 7, -12, 53,
                                                          4, 32, -14, 48, 5, -10, -16, -8,
                                                          1, -16, -56, -24, -6, 18, -2, 23,
                                                          6, 46, -6, -10, 20, 35, -44, -15,
                                                          -49, 36, 16, 5, -7, -79, -67, 12,
                                                          70, -3, -79, -54, -85, -24, 47, -22,
                                                          33, 21, 69, -1, 11, 22, 14, -16,
                                                          -16, -22, -28, -11, 11, -41, 31, -26,
                                                          -33, -19, -4, 27, 32, -50, 5, -10,
                                                          -38, -22, -8, 35, -31, 1, -41, -15,
                                                          -11, 44, 28, -17, -41, -23, 17, 2,
                                                          -23, -26, -13, -13, -17, 6, 14, -31,
                                                          -25, 9, -19, 39, -8, 4, 31, -1,
                                                          -45, -11, -28, -92, -46, -15, 21, 118,
                                                          -22, 45, -51, 11, -20, -20, -15, 13,
                                                          -21, -97, -29, -32, -23, -42, 94, 1,
                                                          23, -8, 63, -3, -46, 19, -26, 32,
                                                          -40, -74, -26, 26, -4, -13, 30, -20,
                                                          -30, -25, -14, -31, -45, -43, 4, -60,
                                                          -48, -12, -34, 2, 2, 3, 13, 15,
                                                          11, 16, 5, 46, -9, -55, -16, -57,
                                                          29, 14, 38, -50, -2, -44, -11, -8,
                                                          52, -27, -38, -7, 20, 47, 17, -59,
                                                          0, 47, 46, -63, 35, -17, 19, 33,
                                                          68, -19, 2, 15, -16, 28, -16, -103,
                                                          26, -35, 47, -39, -60, 30, 31, -23,
                                                          -52, -13, 116, 47, -25, 30, 40, 30,
                                                          -22, 2, 12, -27, -18, 31, -10, 27,
                                                          -8, -66, 12, 14, 4, -26, -28, -13,
                                                          3, 13, -26, -51, 37, 5, 2, -21,
                                                          47, 3, 13, 25, -41, -27, -8, -4,
                                                          5, -76, -33, 28, 10, 9, -46, -74,
                                                          19, 28, 25, 31, 54, -55, 68, 38,
                                                          -24, -32, 2, 4, 68, 11, -1, 99,
                                                          5, 16, -2, -74, 40, 26, -26, 33,
                                                          31, -1, -68, 14, -6, 25, 9, 29,
                                                          60, 61, 7, -7, 0, -24, 7, 77,
                                                          4, -1, 16, -7, 13, -15, -19, 28,
                                                          -31, -24, -16, 37, 24, 13, 30, 10,
                                                          -30, 11, 11, -10, 22, 60, 28, 45,
                                                          -3, -40, -62, -5, -102, 9, -32, -27,
                                                          -54, 21, 15, -5, 37, -43, -11, 37,
                                                          -19, 47, -64, -128, -27, -114, 21, -66,
                                                          59, 46, -3, -12, -87, -9, 4, 19,
                                                          -113, -36, 78, 57, -26, -38, -77, -10,
                                                          6, 6, -75, 25, -97, -11, 33, -46,
                                                          1, 13, -21, -33, -20, 16, -6, -3,
                                                          -11, -4, -27, 38, 8, -41, -2, -33,
                                                          18, 19, -26, 1, -29, -22, -4, -14,
                                                          -55, -11, -80, -3, 11, 34, 90, 51,
                                                          11, 17, 43, 36, 127, -32, 29, 103,
                                                          9, 27, 13, 64, 56, 70, -14, 3,
                                                          -12, 10, 37, 3, 12, -22, -10, 46,
                                                          28, 10, 20, 26, -24, 18, 9, 7,
                                                          14, 34, -5, -7, 31, -14, -56, 11,
                                                          -18, -8, -17, -7, -10, -40, 10, -33,
                                                          -32, -43, 5, 9, 11, -4, 10, 50,
                                                          -12, -5, 46, 9, 7, 1, 11, 15,
                                                          91, -17, 7, -50, 23, 6, -30, -99,
                                                          0, -17, 14, 8, -10, -25, -30, -69,
                                                          -62, 31, 127, 114, -23, 101, -5, -54,
                                                          -6, -22, 7, -56, 39, 18, -29, 0,
                                                          46, 8, -79, 4, -21, 18, -32, 62,
                                                          -12, -8, -12, -58, 31, -32, 17, 6,
                                                          -24, 25, 24, 9, -4, -19, 45, 6,
                                                          17, -14, 5, -27, 16, -4, -41, 25,
                                                          -36, 5, 15, 12, 50, 27, 25, 23,
                                                          -44, -69, -9, -19, -48, -8, 4, 12,
                                                          -6, 13, -19, -30, -36, 26, 37, -1,
                                                          -3, -30, -42, -14, -10, -20, 26, -54,
                                                          -27, -44, 4, 73, -26, 90, 32, -69,
                                                          -29, -16, 3, 103, 15, -17, 37, 24,
                                                          -23, -31, 33, -37, -64, 25, 13, -81,
                                                          -28, -32, 27, 5, -35, -23, 15, -22,
                                                          19, -7, 9, 30, 19, -23, 27, -13,
                                                          43, 29, -29, -6, 9, -40, -33, -33,
                                                          -32, 9, 11, -48, -8, -23, -52, 46,
                                                          17, -22, -42, 35, -15, -41, 16, 34,
                                                          31, -42, -19, -11, 55, 7, -39, 89,
                                                          -11, -33, 20, -14, 22, 32, 3, -17,
                                                          -6, 14, 34, 1, 55, -21, -90, -8,
                                                          18, 27, 13, -29, 21, 15, -33, -51,
                                                          -9, -11, 4, -16, -18, 23, -4, -4,
                                                          48, 1, 7, 29, -14, -12, -16, 17,
                                                          35, 8, 0, -7, -2, 9, 8, 17,
                                                          -6, 53, -32, -21, -50, 5, 99, -60,
                                                          -5, -53, 10, -31, 12, -5, 7, 80,
                                                          36, 18, -31, 9, 98, 36, -63, -35,
                                                          4, -13, -28, -24, 28, -13, 18, 16,
                                                          -1, -18, -34, 10, 20, 7, 4, 29,
                                                          11, 25, -7, 36, 14, 45, 24, 1,
                                                          -16, 30, 6, 35, -6, -11, -24, 13,
                                                          -1, 27, 39, 20, 48, -11, -4, -13,
                                                          28, 11, -31, -18, 31, -29, 22, -2,
                                                          -20, -16, 5, 30, -12, -28, -3, 93,
                                                          -16, 23, 18, -29, 6, -54, -37, 28,
                                                          -3, -3, -47, -3, -36, -55, -3, 41,
                                                          -10, 47, -2, 23, 42, -7, -71, -27,
                                                          83, -64, 7, -24, 8, 26, -17, 15,
                                                          12, 31, -30, -38, -13, -33, -56, 4,
                                                          -17, 20, 18, 1, -30, -5, -6, -31,
                                                          -14, -37, 0, 22, 10, -30, 37, -17,
                                                          18, 6, 5, 23, -36, -32, 14, 18,
                                                          -13, -61, -52, -69, 44, -30, 16, 18,
                                                          -4, -25, 14, 81, 26, -8, -23, -59,
                                                          52, -104, 17, 119, -32, 26, 17, 1,
                                                          23, 45, 29, -64, -57, -14, 73, 21,
                                                          -13, -13, 9, -68, -7, -52, 3, 24,
                                                          -39, 44, -15, 27, 14, 19, -9, -28,
                                                          -11, 5, 3, -34, -2, 2, 22, -6,
                                                          -23, 4, 3, 13, -22, -13, -10, -18,
                                                          29, 6, 44, -13, -24, -8, 2, 30,
                                                          14, 43, 6, 17, -73, -6, -7, 20,
                                                          -80, -7, -7, -28, 15, -69, -38, -5,
                                                          -100, -35, 15, -79, 23, 29, -18, -27,
                                                          21, -66, -37, 8, -22, -39, 48, 4,
                                                          -13, 1, -9, 11, -29, 22, 6, -49,
                                                          32, -14, 47, -18, -4, 44, -52, -74,
                                                          43, 30, 23, -14, 5, 0, -27, 4,
                                                          -7, 10, -4, 10, 1, -16, 11, -18,
                                                          -2, -5, 2, -11, 0, -20, -4, 38,
                                                          74, 59, 39, 64, -10, 26, -3, -40,
                                                          -68, 3, -30, -51, 8, -19, -27, -46,
                                                          51, 52, 54, 36, 90, 92, 14, 13,
                                                          -5, 0, 16, -62, 16, 11, -47, -37,
                                                          -6, -5, 21, 54, -57, 32, 42, -6,
                                                          62, -9, 16, 21, 24, 9, -10, -4,
                                                          33, 50, 13, -15, 1, -35, -48, 18,
                                                          -11, -17, -67, -13, 21, 38, -44, 36,
                                                          -16, 29, 17, 5, -10, 18, 17, -32,
                                                          2, 8, 22, -56, -15, -32, 40, 43,
                                                          19, 46, -7, -100, -96, 19, 53, 24,
                                                          21, -26, -48, -101, -82, 61, 38, -85,
                                                          -28, -34, -1, 63, -5, -5, 39, 39,
                                                          -38, 32, -12, -28, 20, 40, -8, 2,
                                                          31, 12, -35, -13, 20, -25, 30, 8,
                                                          3, -13, -9, -20, 2, -13, 24, 37,
                                                          -10, 33, 6, 20, -16, -24, -6, -6,
                                                          -19, -5, 22, 21, 10, 11, -4, -39,
                                                          -1, 6, 49, 41, -15, -57, 21, -62,
                                                          77, -69, -13, 0, -74, 1, -7, -38,
                                                          -8, 6, 63, 28, 4, 26, -52, 82,
                                                          63, 13, 45, -33, 44, -52, -65, -21,
                                                          -46, -49, 64, -17, 32, 24, 68, -39,
                                                          -16, -5, -26, 28, 5, -61, -28, 2,
                                                          24, 11, -12, -33, 9, -37, -3, -28,
                                                          22, -37, -12, 19, 0, -18, -2, 14,
                                                          1, 4, 8, -9, -2, 43, -17, -2,
                                                          -66, -31, 56, -40, -87, -36, -2, -4,
                                                          -42, -45, -1, 31, -43, -15, 27, 63,
                                                          -11, 32, -10, -33, 27, -19, 4, 15,
                                                          -26, -34, 29, -4, -39, -65, 14, -20,
                                                          -21, -17, -36, 13, 59, 47, -38, -33,
                                                          13, -37, -8, -37, -7, -6, -76, -31,
                                                          -12, -46, 7, 24, -21, -30, -14, 9,
                                                          15, -12, -13, 47, -27, -25, -1, -39,
                                                          0, 20, -9, 6, 7, 4, 3, 7,
                                                          39, 50, 22, -7, 14, -20, 1, 70,
                                                          -28, 29, -41, 10, -16, -5, -28, -2,
                                                          -37, 32, -18, 17, 62, -11, -20, -50,
                                                          36, 21, -62, -12, -56, 52, 50, 17,
                                                          3, 48, 44, -41, -25, 3, 16, -3,
                                                          0, 33, -6, 15, 27, 34, -25, 22,
                                                          9, 17, -11, 36, 16, -2, 12, 21,
                                                          -52, 45, -2, -10, 46, 21, -18, 67,
                                                          -28, -13, 30, 37, 42, 16, -9, 11,
                                                          75, 7, -64, -40, -10, 29, 57, -23,
                                                          5, 53, -77, 3, -17, -5, 47, -55,
                                                          -35, -36, -13, 52, -53, -71, 52, -111,
                                                          -23, -26, -28, 29, -43, 55, -19, 43,
                                                          -19, 54, -12, -33, -44, -39, -19, -10,
                                                          -31, -10, 21, 38, -57, -20, 2, -25,
                                                          8, -6, 50, 12, 15, 25, -25, 15,
                                                          -30, -6, 9, 25, 37, 19, -4, 31,
                                                          -22, 2, 4, 2, 36, 7, 3, -34,
                                                          -80, 36, -10, -2, -5, 31, -36, 49,
                                                          -70, 20, -36, 21, 24, 25, -46, -51,
                                                          36, -58, -48, -40, -10, 55, 71, 47,
                                                          10, -1, 1, 2, -46, -68, 16, 13,
                                                          0, -74, -29, 73, -52, -18, -11, 7,
                                                          -44, -82, -32, -70, -28, -1, -39, -68,
                                                          -6, -41, 12, -22, -16, 40, -11, -25,
                                                          51, -9, 21, 4, 4, -34, 7, -78,
                                                          16, 6, -38, -30, -2, -44, 32, 0,
                                                          22, 64, 5, -72, -2, -14, -10, -16,
                                                          -8, -25, 12, 102, -58, 37, -10, -23,
                                                          15, 49, 7, -7, 2, -20, -32, 45,
                                                          -6, 48, 28, 30, 33, -1, 22, -6,
                                                          30, 65, -17, 29, 74, 37, -26, -10,
                                                          15, -24, 19, -66, 22, -10, -31, -1,
                                                          -18, -9, 11, 37, -4, 45, 5, 41,
                                                          17, 1, 1, 24, -58, 41, 5, -51,
                                                          14, 8, 43, 16, -10, -1, 45, 32,
                                                          -64, 3, -33, -25, -3, -27, -68, 12,
                                                          23, -11, -13, -37, -40, 4, -21, -12,
                                                          32, -23, -19, 76, 41, -23, -24, -44,
                                                          -65, -1, -15, 1, 71, 63, 5, 20,
                                                          -3, 21, -23, 31, -32, 18, -2, 27,
                                                          31, 46, -5, -39, -5, -35, 18, -18,
                                                          -40, -10, 3, 12, 2, -2, -22, 40,
                                                          5, -6, 60, 36, 3, 29, -27, 10,
                                                          25, -54, 5, 26, 39, 35, -24, -37,
                                                          30, -91, 28, -4, -21, -27, -39, -6,
                                                          5, 12, -128, 38, -16, 29, -95, -29,
                                                          82, -2, 35, 2, 12, 8, -22, 10,
                                                          80, -47, 2, -25, -73, -79, 16, -30,
                                                          -32, -66, 48, 21, -45, -11, -47, 14,
                                                          -27, -17, -7, 15, -44, -14, -44, -26,
                                                          -32, 26, -23, 17, -7, -28, 26, -6,
                                                          28, 6, -26, 2, 13, -14, -23, -14,
                                                          19, 46, 16, 2, -33, -21, 28, -17,
                                                          -42, 44, -37, 1, -39, 28, 84, -46,
                                                          15, 10, 13, -44, 72, -26, 26, 32,
                                                          -28, -12, -83, 2, 10, -30, -44, -10,
                                                          -28, 53, 45, 65, 0, -25, 57, 36,
                                                          -33, 6, 29, 44, -53, 11, 19, -2,
                                                          -27, 35, 32, 49, 4, 23, 38, 36,
                                                          24, 10, 51, -39, 4, -7, 26, 37,
                                                          -35, 11, -47, -18, 28, 16, -35, 42,
                                                          17, -21, -41, 28, 14, -12, 11, -45,
                                                          7, -43, -15, 18, -5, 38, -40, -50,
                                                          -30, -21, 9, -98, 13, 12, 23, 75,
                                                          -56, -7, -3, -4, -1, -34, 12, -49,
                                                          11, 26, -18, -28, -17, 33, 13, -14,
                                                          40, 24, -72, -37, 10, 17, -6, 22,
                                                          16, 16, -6, -12, -30, -14, 10, 40,
                                                          -23, 12, 15, -3, -15, 13, -56, -4,
                                                          -30, 1, -3, -17, 27, 50, -5, 64,
                                                          -36, -19, 7, 29, 22, 25, 9, -16,
                                                          -58, -69, -40, -61, -71, -14, 42, 93,
                                                          26, 11, -6, -58, -11, 70, -52, 19,
                                                          9, -30, -33, 11, -37, -47, -21, -22,
                                                          -40, 10, 47, 4, -23, 17, 48, 41,
                                                          -48, 14, 10, 15, 34, -23, -2, -47,
                                                          23, -32, -13, -10, -26, -26, -4, 16,
                                                          38, -14, 0, -12, -7, -7, 20, 44,
                                                          -1, -32, -27, -16, 4, -6, -18, 14,
                                                          5, 4, -29, 28, 7, -7, 15, -11,
                                                          -20, -45, -36, 16, 84, 34, -59, -30,
                                                          22, 126, 8, 68, 79, -17, 21, -68,
                                                          37, 5, 15, 63, 49, 127, -90, 85,
                                                          43, 7, 16, 9, 6, -45, -57, -43,
                                                          57, 11, -23, -11, -29, 60, -26, 0,
                                                          7, 42, -24, 10, 23, -25, 8, -7,
                                                          -40, 19, -17, 35, 4, 27, -39, -91,
                                                          27, -36, 34, 2, 16, -24, 25, 7,
                                                          -21, 5, 17, 10, -22, -30, 9, -17,
                                                          -61, -26, 33, 21, 58, -51, -14, 69,
                                                          -38, 20, 7, 80, -4, -65, -6, -27,
                                                          53, -12, 47, -1, -15, 1, 60, 102,
                                                          -79, -4, 12, 9, 22, 37, -8, -4,
                                                          37, 2, -3, -15, -16, -11, -5, 19,
                                                          -6, -43, 20, -25, -18, 10, -27, 0,
                                                          -28, -27, -11, 10, -18, -2, -4, -16,
                                                          26, 14, -6, 7, -6, 1, 53, -2,
                                                          -29, 23, 9, -30, -6, -4, -6, 56,
                                                          70, 0, -33, -20, -17, -9, -24, 46,
                                                          -5, -105, 47, -46, -51, 20, 20, -53,
                                                          -81, -1, -7, 75, -5, -21, -65, 12,
                                                          -52, 22, -50, -12, 49, 54, 76, -81,
                                                          10, 45, -41, -59, 18, -19, 25, 14,
                                                          -31, -53, -5, 12, 31, 84, -23, 2,
                                                          7, 2, 10, -32, 39, -2, -12, 1,
                                                          -9, 0, -10, -11, 9, 15, -8, -2,
                                                          2, -1, 10, 14, -5, -40, 19, -7,
                                                          -7, 26, -4, 2, 1, -27, 35, 32,
                                                          21, -31, 26, 43, -9, 4, -32, 40,
                                                          -62, -52, 36, 22, 38, 22, 36, -96,
                                                          6, -10, -23, -49, 15, -33, -18, -3,
                                                          0, 41, 21, -19, 21, 23, -39, -23,
                                                          -6, 6, 47, 56, 4, 74, 0, -98,
                                                          29, -47, -14, -36, 21, -22, 22, 16,
                                                          13, 12, 16, -5, 13, 17, -13, -15,
                                                          1, -34, -26, 26, 12, 32, 27, 13,
                                                          -67, 27, 2, 8, 10, 18, 16, 20,
                                                          -17, -17, 57, -64, 5, 14, 19, 31,
                                                          -18, -44, -46, -16, 4, -25, 17, -126,
                                                          -24, 39, 4, 8, 55, -25, -34, 39,
                                                          -16, 3, 9, 71, 72, -31, -55, 6,
                                                          10, -25, 32, -85, -21, 18, -8, 15,
                                                          12, -27, -7, 1, -21, -2, -5, 48,
                                                          -16, 18, 1, -22, -26, 16, 14, -31,
                                                          27, -6, -15, -21, 4, -14, 18, -36};

static const opus_int8 classifier_layer1_recur_weights[1728] = {20, 67, -99, 12, 41, -25, 49, -44,
                                                                35, 81, 110, 47, 34, -66, -14, 14,
                                                                -60, 34, 29, -73, 10, 41, 35, 89,
                                                                7, -35, 22, 7, 27, -20, -6, 56,
                                                                26, 66, 6, 33, -55, 53, 1, -21,
                                                                14, 17, 68, 55, 59, 0, 18, -9,
                                                                5, -41, 6, -5, -114, -12, 29, 42,
                                                                -23, 10, 81, -27, 20, -53, -30, -62,
                                                                40, 95, 25, -4, 3, 18, -8, -15,
                                                                -29, -82, 2, -57, -3, -61, -29, -29,
                                                                49, 2, -55, 5, -69, -99, -49, -51,
                                                                6, -25, 12, 89, 44, -33, 5, 41,
                                                                1, 23, -37, -37, -28, -48, 3, 4,
                                                                -41, -30, -57, -35, -39, -1, -13, -56,
                                                                -5, 50, 49, 41, -4, -4, 33, -22,
                                                                -1, 33, 34, 18, 40, -42, 12, 1,
                                                                -6, -2, 18, 17, 39, 44, 11, 65,
                                                                -60, -45, 10, 91, 21, 9, -62, -11,
                                                                8, 69, 37, 24, -30, 21, 26, -27,
                                                                1, -28, 24, 66, -8, 6, -71, 34,
                                                                24, 44, 58, -78, -19, 57, 17, -60,
                                                                1, 12, -3, -1, -40, 22, 11, -5,
                                                                25, 12, 1, 72, 79, 7, -50, 23,
                                                                18, 13, 21, -11, -20, 5, 77, -94,
                                                                24, 15, 57, -51, 3, 36, 53, -1,
                                                                4, 14, 30, -31, 22, 40, 32, -11,
                                                                -34, -36, -59, 58, 25, 21, -54, -23,
                                                                40, 46, 18, 0, 12, 54, -96, -99,
                                                                -59, 5, 119, -38, 50, 55, 12, -16,
                                                                67, 0, 34, 35, 39, 35, -1, 69,
                                                                24, 27, -30, -35, -4, -70, 2, -44,
                                                                -7, -6, 19, -9, 60, 44, -21, -10,
                                                                37, 43, -16, -3, 30, -15, -65, 31,
                                                                -55, 18, -98, 76, 64, 25, 24, -18,
                                                                -7, -68, -10, 38, 27, -60, 36, 33,
                                                                16, 30, 34, -39, -37, 31, 12, 53,
                                                                -54, 14, -26, -49, -128, -13, -5, -22,
                                                                -11, -85, 55, -8, -51, -11, -33, -10,
                                                                -31, -76, -41, 23, 44, -40, -54, -127,
                                                                -101, 19, -23, -15, 15, 27, 58, -60,
                                                                8, 14, -33, 1, 48, -9, -11, -123,
                                                                3, 53, 23, 4, -28, 22, 2, -29,
                                                                -67, 36, 12, 7, 55, -21, 88, 20,
                                                                -1, -21, -17, 3, 41, 32, -10, -14,
                                                                -5, -57, 67, 57, 21, 23, -2, -27,
                                                                -73, -24, 120, 21, 18, -35, 42, -7,
                                                                3, -45, -25, 76, -34, 50, 11, -54,
                                                                -91, 3, -113, -20, -5, 47, 15, -47,
                                                                17, 27, -3, -26, -7, 10, 7, 74,
                                                                -40, 64, -7, -5, -24, -49, -24, -3,
                                                                -10, 27, -17, -8, -3, 14, -27, 33,
                                                                13, 39, 28, -7, -38, 29, 16, 44,
                                                                19, 55, -3, 9, -13, -57, 43, 43,
                                                                31, 0, -93, -17, 19, -56, 4, -12,
                                                                -25, 37, -85, -13, -118, 33, -17, 56,
                                                                71, -80, -4, 6, -11, -18, 47, -52,
                                                                25, 9, 48, -107, 1, 21, 20, -3,
                                                                10, -16, -4, 24, 17, 31, -61, -18,
                                                                -50, 24, -10, 12, 71, 26, 11, -3,
                                                                4, 1, 0, -7, -40, 18, 38, -34,
                                                                38, 17, 8, -34, 2, 21, 123, -32,
                                                                -26, 43, 14, -34, -1, -9, 37, -16,
                                                                6, -17, -62, 68, 22, 17, 11, -75,
                                                                33, -80, 62, -9, -75, 76, 36, -41,
                                                                -8, -40, -11, -71, 40, -39, 62, -49,
                                                                -81, 16, -9, -52, 52, 61, 17, -103,
                                                                -27, -10, -8, -54, -57, 21, 23, -16,
                                                                -52, 36, 18, 10, -5, 8, 15, -29,
                                                                5, -19, -37, 8, -53, 6, 19, -37,
                                                                38, -17, 48, 10, 0, 81, 46, 70,
                                                                -29, 101, 11, 44, -44, -3, 24, 11,
                                                                3, 14, -9, 11, 14, -45, 13, 46,
                                                                -3, -57, 68, 44, 63, 98, 25, -28,
                                                                -23, 15, 32, -10, 53, -6, -2, -9,
                                                                -6, 16, -107, -11, -11, -28, 59, 57,
                                                                -22, 38, 42, 83, 27, 5, 29, -30,
                                                                12, -21, -13, 31, 38, -21, 58, -10,
                                                                -10, -15, -2, -5, 11, 12, -73, -28,
                                                                -38, 22, 2, -25, 73, -52, -12, -55,
                                                                32, -63, 21, 51, 33, 52, -26, 55,
                                                                -26, -26, 57, -32, -4, -52, -61, 21,
                                                                -33, -91, -51, 69, -90, -53, -38, -44,
                                                                12, -76, -20, 77, -45, -7, 86, 43,
                                                                -109, -33, -105, -40, -121, -10, 0, -72,
                                                                45, -51, -75, -49, -38, -1, -62, 18,
                                                                -1, 30, -44, -14, -10, -67, 40, -10,
                                                                -34, 46, -64, -32, 29, -13, 33, 3,
                                                                -32, -5, 28, -27, -25, 93, 24, 68,
                                                                -40, 57, 23, -3, -21, -58, 17, -39,
                                                                -17, -22, -89, 11, 18, -46, 27, 24,
                                                                46, 127, 61, 87, 31, 127, -36, 47,
                                                                -23, 47, 127, -24, 110, 122, 30, 100,
                                                                0, 96, -12, 6, 50, 44, -13, 73,
                                                                4, 55, -11, -15, 49, 42, -6, 20,
                                                                -35, 58, 18, 38, 42, 72, 19, -21,
                                                                11, 9, -37, 7, 29, 31, 16, -17,
                                                                13, -50, 19, 5, -23, 51, -16, -5,
                                                                4, -24, 76, 10, -53, -28, -7, -65,
                                                                74, 40, -16, -29, 32, -16, -49, -35,
                                                                -3, 59, -96, -50, -43, -43, -61, -15,
                                                                -8, -36, -34, -33, -14, 11, -3, -39,
                                                                4, -114, -123, -11, -49, -21, 14, -56,
                                                                1, 43, -63, 26, 40, 18, -10, -26,
                                                                -14, -15, -35, -35, -11, 32, -44, -67,
                                                                2, 22, 7, 3, -9, -30, -51, -28,
                                                                28, 6, -22, 16, 34, -25, -52, -54,
                                                                -8, -6, 5, 8, 20, -16, -17, -44,
                                                                27, 3, 31, -5, -48, -1, -3, 116,
                                                                11, 71, -31, -47, 109, 50, -22, -12,
                                                                -57, 32, 66, 8, -25, -93, -54, -10,
                                                                19, -76, -34, 97, 48, -36, -18, -30,
                                                                -39, -26, -12, 28, 14, 12, -12, -31,
                                                                38, 2, 10, 4, -40, 20, 16, -61,
                                                                2, 64, 39, 5, 15, 33, 40, -61,
                                                                -49, 93, -10, 33, 28, -11, -27, -18,
                                                                39, -62, -6, -6, 62, 11, -8, 38,
                                                                -67, 12, 27, 39, -27, 123, -18, -6,
                                                                -65, 83, -64, 20, 19, -11, 33, 24,
                                                                17, 56, 78, 7, -15, 54, -101, -9,
                                                                115, -96, 50, 51, 35, 34, 27, 37,
                                                                -40, -11, 8, -36, 42, -45, 2, -23,
                                                                0, 67, -8, -9, -13, 50, -14, -27,
                                                                4, 0, -8, -14, 30, -9, 29, 15,
                                                                9, -38, 37, -8, 50, -46, 54, 41,
                                                                -11, -8, -11, -26, 39, 45, 14, -26,
                                                                -17, -27, 69, 38, 39, 98, 66, 0,
                                                                42, 123, -101, -19, -83, 117, -32, 56,
                                                                10, 12, -88, 79, -53, 56, 63, 95,
                                                                -62, 9, 36, -13, -79, -16, 37, -46,
                                                                35, -34, 14, 17, -54, 5, 21, -7,
                                                                7, 63, 56, 15, 27, -76, -25, 4,
                                                                -26, -63, 28, -67, -52, 43, -47, -70,
                                                                40, -12, 40, -66, -37, 0, 35, 37,
                                                                -53, 4, -17, -51, 11, 21, 14, -34,
                                                                -4, 24, -42, 29, 22, 7, 28, 12,
                                                                37, 39, -39, -19, 65, -60, -50, -2,
                                                                1, 82, 39, 19, -23, -43, -22, -67,
                                                                -35, -34, 32, 102, 81, 127, 36, 67,
                                                                -45, 1, -67, -52, -4, 35, 20, 28,
                                                                71, 86, -35, -9, -83, -34, 12, 9,
                                                                -23, 2, 14, 28, -23, 7, -25, 45,
                                                                7, 17, -37, 0, -19, 31, 26, 40,
                                                                -27, -16, 17, 5, -21, 23, 24, 96,
                                                                -55, 52, -19, -14, -6, 1, 50, -34,
                                                                86, -53, 38, 2, -52, -36, -13, 60,
                                                                -85, -120, 32, 7, -12, 22, 70, -7,
                                                                -94, 38, -76, -31, -20, 15, -28, 7,
                                                                6, 40, 53, 88, 3, 38, 18, -8,
                                                                -22, -23, 51, 37, -9, 13, -32, 25,
                                                                -21, 27, 31, 20, 18, -9, -13, 1,
                                                                21, -24, -13, 39, 15, -11, -29, -36,
                                                                18, 15, 8, 27, 21, -94, -1, -22,
                                                                49, 66, -1, 6, -3, -40, -18, 6,
                                                                28, 12, 33, -59, 62, 60, -48, 90,
                                                                -1, 108, 9, 18, -2, 27, 77, -65,
                                                                82, -48, -38, -19, -11, 127, 50, 66,
                                                                18, -13, -22, 60, -38, 40, -14, -26,
                                                                -13, 38, 67, 57, 30, 33, 26, 36,
                                                                38, -17, 27, -28, 20, 12, -64, 18,
                                                                5, -33, -27, 13, -26, 32, 35, -5,
                                                                -48, -14, 92, 43, -47, -14, 40, 11,
                                                                51, 66, 22, -63, -16, -61, 4, -28,
                                                                27, 20, -33, -30, -21, -29, -53, 31,
                                                                -40, 24, 43, -4, -19, 21, 67, 20,
                                                                100, -16, -93, 78, -6, -18, -52, -37,
                                                                -9, 66, -31, -8, 26, 18, 4, 24,
                                                                -22, 17, -2, -13, 27, 0, 8, -18,
                                                                -25, 5, -21, -24, -7, 18, -93, 21,
                                                                7, 2, -75, 69, 50, -5, -15, -17,
                                                                60, -42, 55, 1, -4, 3, 10, 46,
                                                                16, -13, 45, -7, -10, -44, -108, 49,
                                                                2, -15, -64, -12, -72, 32, -38, -45,
                                                                10, -54, 13, -13, -27, -36, -64, 58,
                                                                -62, -101, 88, -86, -71, -39, -9, -128,
                                                                32, 15, -4, 54, -16, -39, -26, -36,
                                                                46, 48, -64, -10, 19, 30, -13, 34,
                                                                -8, 50, 60, -22, -6, -11, -30, 5,
                                                                50, 32, 56, 0, 25, 6, 68, 11,
                                                                -29, 45, -9, -12, 4, 1, 18, -49,
                                                                0, -38, -19, 90, 29, 35, 51, 8,
                                                                -48, 96, -1, -12, -9, -32, -63, -65,
                                                                -7, 38, 89, 28, -85, -28, -23, -25,
                                                                -128, 56, 79, -36, 99, -6, -37, 7,
                                                                -13, -69, -46, -29, 25, 64, -21, 17,
                                                                1, 42, -66, 1, 80, 26, -32, 21,
                                                                15, 15, 6, 6, -10, 15, 127, 5,
                                                                38, 27, 87, -57, -25, 11, 72, -21,
                                                                -5, 11, -13, -66, 78, 36, -3, 41,
                                                                -21, 8, -33, 23, 73, 28, 57, -25,
                                                                -5, 4, -22, -47, 15, 4, -57, -72,
                                                                33, 1, 18, 2, 53, -71, -99, -21,
                                                                -3, -111, 108, 71, -14, 82, 25, 61,
                                                                -48, 5, 9, -51, -20, -25, -3, 14,
                                                                -33, 14, -3, -34, 22, 12, -19, -38,
                                                                -16, 2, 21, 16, 26, -31, 75, 44,
                                                                -31, 16, 26, 66, 17, -9, -22, -22,
                                                                22, -44, 22, 27, 2, 58, -14, 10,
                                                                -73, -42, 55, -25, -61, 72, -1, 30,
                                                                -58, -25, 63, 26, -48, -40, 26, -30,
                                                                60, 8, -17, -1, -18, -20, 43, -20,
                                                                -4, -28, 127, -106, 29, 70, 64, -27,
                                                                39, -33, -5, -88, -40, -52, 26, 44,
                                                                -17, 23, 2, -49, 22, -9, -8, 86,
                                                                49, -43, -60, 1, 10, 45, 36, -53,
                                                                -4, 33, 38, 48, -72, 1, 19, 21,
                                                                -65, 4, -5, -62, 27, -25, 17, -6,
                                                                6, -45, -39, -46, 4, 26, 127, -9,
                                                                18, -33, -18, -3, 33, 2, -5, 15,
                                                                -26, -22, -117, -63, -17, -59, 61, -74,
                                                                7, -47, -58, -128, -67, 15, -16, -128,
                                                                12, 2, 20, 9, -48, -40, 43, 3,
                                                                -40, -16, -38, -6, -22, -28, -16, -59,
                                                                -22, 6, -5, 11, -12, -66, -40, 27,
                                                                -62, -44, -19, 38, -3, 39, -8, 40,
                                                                -24, 13, 21, 50, -60, -22, 53, -29,
                                                                -6, 1, 22, -59, 0, 17, -39, 115};

static const opus_int8 classifier_layer1_bias[72] = {-42, 20, 16, 0, 105, 60, 1, -97,
                                                     24, 60, 18, 13, 62, 25, 127, 34,
                                                     79, 55, 118, 127, 95, 31, -4, 87,
                                                     21, 12, 2, -14, 18, 23, 8, 17,
                                                     -1, -8, 5, 4, 24, 37, 21, 13,
                                                     36, 13, 17, 18, 37, 30, 33, 1,
                                                     8, -16, -11, -5, -31, -3, -5, 0,
                                                     6, 3, 58, -7, -1, -16, 5, -13,
                                                     16, 10, -2, -14, 11, -4, 3, -11};

static const opus_int8 classifier_layer2_weights[48] = {-113, -88, 31, -128, -126, -61, 85, -35,
                                                        118, -128, -61, 127, -128, -17, -128, 127,
                                                        104, -9, -128, 33, 45, 127, 5, 83,
                                                        84, -128, -85, -128, -45, 48, -53, -128,
                                                        46, 127, -17, 125, 117, -41, -117, -91,
                                                        -127, -68, -1, -89, -80, 32, 106, 7};

static const opus_int8 classifier_layer2_bias[2] = {14, 117};

static constexpr float classifier_weights_scale = 1.f / 128.f;

static float classifier_tansig_approx(float x) {
  const float N0 = 952.52801514f;
  const float N1 = 96.39235687f;
  const float N2 = 0.60863042f;
  const float D0 = 952.72399902f;
  const float D1 = 413.36801147f;
  const float D2 = 11.88600922f;
  float X2, num, den;
  X2 = x * x;
  num = ((N2 * X2 + N1) * X2 + N0);
  den = ((D2 * X2 + D1) * X2 + D0);
  num = num * x / den;
  return std::max(-1.f, std::min(1.f, num));
}

static float classifier_sigmoid_approx(float x) {
  return .5f + .5f * classifier_tansig_approx(.5f * x);
}

static void classifier_gemm_accum(float* out, const opus_int8* weights, auto rows, auto cols, auto col_stride, const float* x) {
  for (int j = 0; j < cols; ++j) {
    const float xj = x[j];
    const opus_int8* column = weights + j * col_stride;
    for (int i = 0; i < rows; ++i) {
      out[i] += column[i] * xj;
    }
  }
}

static void classifier_compute_dense(float* output, const float* input, const opus_int8* weights,
                                     const opus_int8* bias, int nb_inputs, int nb_neurons, bool sigmoid) {
  for (int i = 0; i < nb_neurons; ++i) {
    output[i] = bias[i];
  }
  classifier_gemm_accum(output, weights, nb_neurons, nb_inputs, nb_neurons, input);
  for (int i = 0; i < nb_neurons; ++i) {
    output[i] *= classifier_weights_scale;
    output[i] = sigmoid ? classifier_sigmoid_approx(output[i]) : classifier_tansig_approx(output[i]);
  }
}

static void classifier_compute_gru(float* state, const float* input, const opus_int8* weights,
                                   const opus_int8* recur_weights, const opus_int8* bias) {
  constexpr std::integral_constant<int, 24> rows{};
  constexpr std::integral_constant<int, 32> input_columns{};
  constexpr std::integral_constant<int, 3 * rows> stride{};
  std::array<float, rows> gate, z, reset_state;
  for (int offset = 0; offset < stride; offset += rows) {
    for (int i = 0; i < rows; ++i)
      gate[i] = bias[offset + i];
    classifier_gemm_accum(gate.data(), weights + offset, rows, input_columns, stride, input);
    classifier_gemm_accum(gate.data(), recur_weights + offset, rows, rows, stride, offset == 2 * rows ? reset_state.data() : state);
    if (offset == 0) {
      for (int i = 0; i < rows; ++i)
        z[i] = classifier_sigmoid_approx(classifier_weights_scale * gate[i]);
    } else if (offset == rows) {
      for (int i = 0; i < rows; ++i)
        gate[i] = classifier_sigmoid_approx(classifier_weights_scale * gate[i]);
      for (int i = 0; i < rows; ++i)
        reset_state[i] = state[i] * gate[i];
    }
  }
  for (int i = 0; i < rows; ++i)
    state[i] = z[i] * state[i] + (1 - z[i]) * classifier_tansig_approx(classifier_weights_scale * gate[i]);
}

static bool classical_leak_is_digital_silence(const float* samples, int lsb_depth) {
  const auto threshold = 1.0f / static_cast<float>(1 << lsb_depth);
  return std::none_of(samples, samples + 720, [threshold](float value) {
    return std::fabs(value) > threshold;
  });
}

static inline float classifier_mix_sample(const float* frame, int channels, bool bounded, float scale) {
  float y = frame[0] * scale;
  if (channels == 2) {
    y += frame[1] * scale;
  }
  if (!bounded) {
    y = std::clamp(y, -65536.f, 65536.f);
    y = std::isnan(y) ? 0.f : y;
  }
  return channels == 2 ? y * .5f : y;
}

template <int Repeat>
static float classical_leak_down2_hp_pcm(float* S, float* out, const float* pcm, int count, int channels, bool bounded, float scale) {
  float state0 = S[0], state1 = S[1], state2 = S[2];
  float hp = 0;
  for (int k = 0; k < count; ++k) {
    float in32 = classifier_mix_sample(pcm + 2 * k / Repeat * channels, channels, bounded, scale);
    float Y = in32 - state0;
    float X = Y * 0.6074371f;
    float out32 = state0 + X;
    state0 = in32 + X;
    float hp32 = out32;
    in32 = classifier_mix_sample(pcm + (2 * k + 1) / Repeat * channels, channels, bounded, scale);
    Y = in32 - state1;
    X = Y * 0.15063f;
    out32 = out32 + state1 + X;
    state1 = in32 + X;
    Y = -in32 - state2;
    X = Y * 0.15063f;
    hp32 = hp32 + state2 + X;
    state2 = -in32 + X;
    hp += hp32 * hp32;
    out[k] = 0.5f * out32;
  }
  S[0] = state0;
  S[1] = state1;
  S[2] = state2;
  return hp;
}

static float classical_leak_downmix_resample(classical_leak_state* s, const opus_res* pcm, float* out, int subframe, int offset, int channels, int Fs) {
  if (subframe <= 0) {
    return 0;
  }
  float ret = 0;
  if (Fs == 48000) {
    ret = classical_leak_down2_hp_pcm<1>(s->downmix_state, out, pcm + static_cast<std::size_t>(offset) * 2 * channels, subframe, channels, s->pcm_bounded, 32768.f);
  } else {
    if (Fs == 16000) {
      subframe = subframe * 2 / 3;
      offset = offset * 2 / 3;
    }
    float* const mixed = Fs == 16000 ? out + subframe / 2 : out;
    for (int j = 0; j < subframe; ++j) {
      mixed[j] = classifier_mix_sample(pcm + static_cast<std::size_t>(j + offset) * channels, channels, s->pcm_bounded, 32768.f);
    }
    if (Fs == 16000) {
      ret = classical_leak_down2_hp_pcm<3>(s->downmix_state, out, mixed, 3 * subframe / 2, 1, true, 1.f);
    }
  }
  return ret * (1.f / 32768.f / 32768.f);
}

static inline float classifier_select(bool condition, float a, float b) {
  const opus_uint32 mask = 0U - static_cast<opus_uint32>(condition);
  return std::bit_cast<float>((std::bit_cast<opus_uint32>(a) & mask) | (std::bit_cast<opus_uint32>(b) & ~mask));
}

static inline float classifier_atan2_lane(float y, float x) {
  constexpr float cA = 0.43157974f, cB = 0.67848403f, cC = 0.08595542f;
  constexpr float cE = static_cast<float>(3.14159265358979323846 / 2);
  const float x2 = x * x;
  const float y2 = y * y;
  const bool small = x2 + y2 < 1e-18f;
  const bool steep = x2 < y2;
  const float major = classifier_select(small, 1.f, classifier_select(steep, y2, x2));
  const float minor = classifier_select(small, 0.f, classifier_select(steep, x2, y2));
  const float den = (major + cB * minor) * (major + cC * minor);
  const float xy = classifier_select(small, 0.f, x) * y;
  const float num = classifier_select(steep, -xy, xy);
  const float first = num * (major + cA * minor) / den + classifier_select(y < 0, -cE, cE);
  const float result = classifier_select(steep, first, first - classifier_select(xy < 0, -cE, cE));
  return classifier_select(small, 0.f, result);
}

template <bool Fast> static inline float classifier_round(float x) {
  if constexpr (!Fast) {
    return std::nearbyintf(x);
  }
  constexpr float magic = 12582912.f;
  return classifier_select(std::fabs(x) < 4194304.f, (x + magic) - magic, x);
}

struct classifier_phase_output {
  float tonality[240];
  float noisiness[240];
  float tonality2[240];
};

template <bool Fast>
static void classifier_phase_pass(const float* out, classical_leak_state& history, classifier_phase_output& phase) {
  constexpr float pi4 = static_cast<float>(3.141592653 * 3.141592653 * 3.141592653 * 3.141592653);
  constexpr float angle_scale = static_cast<float>(.5f / 3.141592653);
  for (int i = 0; i < 240; ++i) {
    const float X1r = out[i] + out[480 - i];
    const float X1i = out[480 + i] - out[960 - i];
    const float X2r = out[480 + i] + out[960 - i];
    const float X2i = out[480 - i] - out[i];
    const float angle = angle_scale * (Fast ? classifier_atan2_lane(X1i, X1r) : classifier_fast_atan2f(X1i, X1r));
    const float d_angle = angle - history.angle[i];
    const float d2_angle = d_angle - history.d_angle[i];
    const float angle2 = angle_scale * (Fast ? classifier_atan2_lane(X2i, X2r) : classifier_fast_atan2f(X2i, X2r));
    const float d_angle2 = angle2 - angle;
    const float d2_angle2 = d_angle2 - d_angle;
    float mod1 = d2_angle - classifier_round<Fast>(d2_angle);
    float noisy = std::fabs(mod1);
    mod1 *= mod1;
    mod1 *= mod1;
    float mod2 = d2_angle2 - classifier_round<Fast>(d2_angle2);
    noisy += std::fabs(mod2);
    mod2 *= mod2;
    mod2 *= mod2;
    const float avg_mod = .25f * (history.d2_angle[i] + mod1 + 2 * mod2);
    phase.noisiness[i] = noisy;
    phase.tonality[i] = 1.f / (1.f + 40.f * 16.f * pi4 * avg_mod) - .015f;
    phase.tonality2[i] = 1.f / (1.f + 40.f * 16.f * pi4 * mod2) - .015f;
    history.angle[i] = angle2;
    history.d_angle[i] = d_angle2;
    history.d2_angle[i] = mod2;
  }
}

static void classical_leak_features(classical_leak_state* tonal, classical_leak_record* info, const float* out,
                                    const float* tonality, const float* noisiness, int lsb_depth, int Fs, float hp_ener, bool nearest) {
  const bool reuse_history = nearest && tonal->nearest_history_valid;
  tonal->nearest_history_valid = false;
  const int N = 480;
  float band_tonality[18];
  std::array<float, 18> raw_band_energy;
  float logE[18];
  float BFCC[4];
  float features[25];
  float slope = 0;
  float frame_probs[2];
  int is_masked[19];
  float midE[4];
  float spec_variability = 0;
  float layer_out[32];

  const float alpha = 1.f / std::min(10, 1 + tonal->count);
  const float alphaE = 1.f / std::min(25, 1 + tonal->count);
  const float alphaE2 = tonal->count <= 1 ? 1.f : 1.f / std::min(100, 1 + tonal->count);

  float frame_tonality = 0;
  float max_frame_tonality = 0;
  float frame_noisiness = 0;
  float frame_stationarity = 0;
  float relativeE = 0;
  float frame_loudness = 0;
  float low_band_E;
  {
    const float X1r = 2 * out[0];
    const float X2r = 2 * out[N];
    float E = X1r * X1r + X2r * X2r;
    for (int i = 1; i < 4; ++i) {
      float binE = out[(i)] * out[(i)] + out[(N - i)] * out[(N - i)] + out[N + (i)] * out[N + (i)] + out[N + (N - i)] * out[N + (N - i)];
      E += binE;
    }
    E = (1.f / 32768.f / 32768.f) * E;
    low_band_E = E;
    [[maybe_unused]] const volatile float scaled_log = .5f * 1.442695f * static_cast<float>(std::log(static_cast<double>(E + 1e-10f)));
  }
  for (int b = 0; b < 18; ++b) {
    float E = 0, tE = 0, nE = 0;
    raw_band_energy[b] = 0;
    for (int i = classical_tbands[b]; i < classical_tbands[b + 1]; ++i) {
      float binE = out[(i)] * out[(i)] + out[(N - i)] * out[(N - i)] + out[N + (i)] * out[N + (i)] + out[N + (N - i)] * out[N + (N - i)];
      raw_band_energy[b] += binE;
      binE = (1.f / 32768.f / 32768.f) * binE;
      E += binE;
      tE += binE * std::max(0.f, tonality[i]);
      nE += binE * 2.f * (.5f - noisiness[i]);
    }
    if (!(E < 1e9f) || std::isnan(E)) {
      info->valid = 0;
      return;
    }

    tonal->E[tonal->E_count][b] = E;
    frame_noisiness += nE / (1e-15f + E);

    frame_loudness += classifier_sqrt_d(E + 1e-10f);
    logE[b] = static_cast<float>(std::log(static_cast<double>(E + 1e-10f)));
    [[maybe_unused]] const volatile float scaled_log = .5f * 1.442695f * logE[b];
    tonal->logE[tonal->E_count][b] = logE[b];
    if (tonal->count == 0) {
      tonal->highE[b] = tonal->lowE[b] = logE[b];
    }
    if (tonal->highE[b] > tonal->lowE[b] + 7.5) {
      if (tonal->highE[b] - logE[b] > logE[b] - tonal->lowE[b]) {
        tonal->highE[b] -= .01f;
      } else {
        tonal->lowE[b] += .01f;
      }
    }
    if (logE[b] > tonal->highE[b]) {
      tonal->highE[b] = logE[b];
      tonal->lowE[b] = std::max(tonal->highE[b] - 15, tonal->lowE[b]);
    } else if (logE[b] < tonal->lowE[b]) {
      tonal->lowE[b] = logE[b];
      tonal->highE[b] = std::min(tonal->lowE[b] + 15, tonal->highE[b]);
    }
    relativeE += (logE[b] - tonal->lowE[b]) / (1e-5f + (tonal->highE[b] - tonal->lowE[b]));

    float L1 = 0;
    float L2 = 0;
    for (int i = 0; i < 8; ++i) {
      if (nearest && (!reuse_history || i == tonal->E_count)) {
        tonal->E_root[i][b] = classifier_sqrt_d(tonal->E[i][b]);
      }
      L1 += nearest ? tonal->E_root[i][b] : classifier_sqrt_d(tonal->E[i][b]);
      L2 += tonal->E[i][b];
    }

    float stationarity = std::min(0.99f, L1 / classifier_sqrt_d(1e-15 + 8 * L2));
    stationarity *= stationarity;
    stationarity *= stationarity;
    frame_stationarity += stationarity;
    band_tonality[b] = std::max(tE / (1e-15f + E), stationarity * tonal->prev_band_tonality[b]);
    frame_tonality += band_tonality[b];
    if (b >= 18 - 9) {
      frame_tonality -= band_tonality[b - 18 + 9];
    }
    max_frame_tonality = std::max(max_frame_tonality, (1.f + .03f * (b - 18)) * frame_tonality);
    slope += band_tonality[b] * (b - 8);
    tonal->prev_band_tonality[b] = band_tonality[b];
  }

  const auto history_distance = [&](int first, int second) {
    float distance = 0;
    for (int band = 0; band < 18; ++band) {
      const float difference = tonal->logE[first][band] - tonal->logE[second][band];
      distance += difference * difference;
    }
    return distance;
  };
  for (int i = 0; i < 8; ++i) {
    float minimum = 1e15f;
    for (int j = 0; j < 8; ++j) {
      const int lo = std::min(i, j), pair = lo * (13 - lo) / 2 + std::max(i, j) - 1;
      if (nearest && j > i && (!reuse_history || i == tonal->E_count || j == tonal->E_count)) {
        tonal->pair_distance[pair] = history_distance(i, j);
      }
      if (j != i) {
        minimum = std::min(minimum, nearest ? tonal->pair_distance[pair] : history_distance(i, j));
      }
    }
    spec_variability += minimum;
  }
  tonal->nearest_history_valid = nearest;
  spec_variability = classifier_sqrt_d(spec_variability / 8 / 18);
  float bandwidth_mask = 0;
  int bandwidth = 0;
  float maxE = 0;
  float noise_floor = 5.7e-4f / (1 << (std::max(0, lsb_depth - 8)));
  noise_floor *= noise_floor;
  for (int b = 0; b < 18; ++b) {
    float E = (1.f / 32768.f / 32768.f) * raw_band_energy[b];
    const int band_start = classical_tbands[b];
    const int band_end = classical_tbands[b + 1];
    maxE = std::max(maxE, E);
    tonal->meanE[b] = std::max((1 - alphaE2) * tonal->meanE[b], E);
    const float Em = std::max(E, tonal->meanE[b]);
    if (E * 1e9f > maxE && (Em > 3 * noise_floor * (band_end - band_start) || E > noise_floor * (band_end - band_start))) {
      bandwidth = b + 1;
    }
    is_masked[b] = E < (tonal->prev_bandwidth >= b + 1 ? .01f : .05f) * bandwidth_mask;
    bandwidth_mask = std::max(.05f * bandwidth_mask, E);
  }
  if (Fs == 48000) {
    const float E = hp_ener * (1.f / (60 * 60));
    const float noise_ratio = tonal->prev_bandwidth == 20 ? 10.f : 30.f;
    tonal->meanE[18] = std::max((1 - alphaE2) * tonal->meanE[18], E);
    const float Em = std::max(E, tonal->meanE[18]);
    if (Em > 3 * noise_ratio * noise_floor * 160 || E > noise_ratio * noise_floor * 160) {
      bandwidth = 20;
    }
    is_masked[18] = E < (tonal->prev_bandwidth == 20 ? .01f : .05f) * bandwidth_mask;
  }
  if (bandwidth == 20 && is_masked[18]) {
    bandwidth -= 2;
  } else if (bandwidth > 0 && bandwidth <= 18 && is_masked[bandwidth - 1]) {
    bandwidth--;
  }
  if (tonal->count <= 2) {
    bandwidth = 20;
  }
  frame_loudness = 20 * static_cast<float>(std::log10(static_cast<double>(frame_loudness)));
  tonal->Etracker = std::max(tonal->Etracker - .003f, frame_loudness);
  tonal->lowECount *= (1 - alphaE);
  if (frame_loudness < tonal->Etracker - 30) {
    tonal->lowECount += alphaE;
  }

  for (int i = 0; i < 4; ++i) {
    float sum = 0, mid = 0;
    for (int b = 0; b < 16; ++b) {
      sum += classifier_dct_table[i * 16 + b] * logE[b];
      mid += classifier_dct_table[i * 16 + b] * .5f * (tonal->highE[b] + tonal->lowE[b]);
    }
    BFCC[i] = sum;
    midE[i] = mid;
  }

  frame_stationarity /= 18;
  relativeE /= 18;
  if (tonal->count < 10) {
    relativeE = .5f;
  }
  frame_noisiness /= 18;
  const float activity = frame_noisiness + (1 - frame_noisiness) * relativeE;
  frame_tonality = max_frame_tonality / (18 - 9);
  frame_tonality = std::max(frame_tonality, tonal->prev_tonality * .8f);
  tonal->prev_tonality = frame_tonality;

  slope /= 8 * 8;

  tonal->E_count = (tonal->E_count + 1) % 8;
  tonal->count = std::min(tonal->count + 1, 10000);
  {
    // Plucked/struck evidence for the mono music lower arm: a tonal, non-stationary frame (a struck or plucked decay) whose
    // analysed energy lies mostly above 200 Hz. CELT's lowest band carries DC and bass together; frames dominated by it
    // (bass lines, hum, a DC pedestal under speech) are not evidence. Reads only this frame's finished analysis.
    float band_E = 0;
    for (int b = 0; b < 18; ++b) {
      band_E += tonal->E[(tonal->E_count + 7) % 8][b];
    }
    const bool evidence = tonal->count >= 8 && tonal->prev_tonality >= .4f && frame_stationarity <= .6f && low_band_E <= band_E;
    auto& score = tonal->plucked_evidence_Q7;
    score = std::clamp(evidence ? score + std::max(1, (115 - score) / 8) : (score * 104) >> 7, 0, 115);
  }

  for (int i = 0; i < 4; ++i) {
    features[i] = -0.12299f * (BFCC[i] + tonal->bfcc_history[3][i]) + 0.49195f * (tonal->bfcc_history[0][i] + tonal->bfcc_history[2][i]) + 0.69693f * tonal->bfcc_history[1][i] - 1.4349f * tonal->cmean[i];
    tonal->cmean[i] = (1 - alpha) * tonal->cmean[i] + alpha * BFCC[i];
    features[4 + i] = 0.63246f * (BFCC[i] - tonal->bfcc_history[3][i]) + 0.31623f * (tonal->bfcc_history[0][i] - tonal->bfcc_history[2][i]);
    if (i < 3)
      features[8 + i] = 0.53452f * (BFCC[i] + tonal->bfcc_history[3][i]) - 0.26726f * (tonal->bfcc_history[0][i] + tonal->bfcc_history[2][i]) - 0.53452f * tonal->bfcc_history[1][i];
    tonal->bfcc_history[3][i] = tonal->bfcc_history[2][i];
    tonal->bfcc_history[2][i] = tonal->bfcc_history[1][i];
    tonal->bfcc_history[1][i] = tonal->bfcc_history[0][i];
    tonal->bfcc_history[0][i] = BFCC[i];
  }

  if (tonal->count > 5) {
    for (int i = 0; i < 9; ++i) {
      tonal->std[i] = (1 - alpha) * tonal->std[i] + alpha * features[i] * features[i];
    }
  }
  for (int i = 0; i < 4; ++i)
    features[i] = BFCC[i] - midE[i];
  for (int i = 0; i < 7; ++i) {
    features[11 + i] = classifier_sqrt_d(tonal->std[i]) - classifier_std_feature_bias[i];
  }
  features[19] = classifier_sqrt_d(tonal->std[8]) - classifier_std_feature_bias[8];
  features[18] = spec_variability - 0.78f;
  features[20] = frame_tonality - 0.154723f;
  features[21] = activity - 0.724643f;
  features[22] = frame_stationarity - 0.743717f;
  features[23] = slope + 0.069216f;
  features[24] = tonal->lowECount - 0.067930f;

  classifier_compute_dense(layer_out, features, classifier_layer0_weights, classifier_layer0_bias, 25, 32, false);
  classifier_compute_gru(tonal->rnn_state, layer_out, classifier_layer1_weights, classifier_layer1_recur_weights, classifier_layer1_bias);
  classifier_compute_dense(frame_probs, tonal->rnn_state, classifier_layer2_weights, classifier_layer2_bias, 24, 2, true);

  info->activity_probability = frame_probs[1];
  info->music_prob = frame_probs[0];

  info->bandwidth = static_cast<opus_uint8>(bandwidth);
  tonal->prev_bandwidth = bandwidth;
  info->valid = 1;
}

static void classical_leak_analyze(classical_leak_state* tonal, const opus_res* pcm, int len, int offset,
                                   int channels, int lsb_depth, int Fs) {
  int i;
  const int N = 480, N2 = 240;
  int remaining;
  classical_leak_record* info;
  float hp_ener;
  auto* mem = tonal->inmem;

  hp_ener = tonal->hp_ener_accum;
  info = &tonal->info[tonal->write_pos++];
  if (tonal->write_pos >= 100)
    tonal->write_pos -= 100;

  const bool is_silence = classical_leak_is_digital_silence(mem, lsb_depth);

  union {
    std::array<float, 964> input;
    classifier_phase_output phase;
  } analysis;
  auto* in = (::new (static_cast<void*>(&analysis.input)) std::array<float, 964>)->data();
  for (i = 0; i < N2; ++i) {
    const float w = classical_analysis_window[i] * (1.f / 480);
    in[(i)] = w * mem[i];
    in[N + (i)] = w * mem[N2 + i];
    in[(N - i - 1)] = w * mem[N - i - 1];
    in[N + (N - i - 1)] = w * mem[N + N2 - i - 1];
  }
  std::copy_n(mem + 480, 240, mem);
  remaining = len - (720 - tonal->mem_fill);
  tonal->hp_ener_accum = classical_leak_downmix_resample(tonal, pcm, mem + 240, remaining,
                                                         offset + 720 - tonal->mem_fill, channels, Fs);
  tonal->mem_fill = 240 + remaining;
  if (is_silence) {
    int prev_pos = tonal->write_pos - 2;
    if (prev_pos < 0)
      prev_pos += 100;
    *info = tonal->info[prev_pos];
    return;
  }
  std::array<float, 964> spectrum;
  auto* out = spectrum.data();
  static_assert((std::ranges::find(fft_radices[0], 0) - fft_radices[0]) % 2 == 1);
  celt_fft(in, out, 0);
  out[960] = 0;
  if (std::isnan(out[(0)])) {
    info->valid = 0;
    return;
  }

  auto& phase = *::new (static_cast<void*>(&analysis.phase)) classifier_phase_output;
  constexpr bool fast_phase_format = std::numeric_limits<float>::is_iec559 && std::numeric_limits<float>::radix == 2 &&
                                     std::numeric_limits<float>::digits == 24 && std::numeric_limits<float>::max_exponent == 128 &&
                                     FLT_EVAL_METHOD == 0;
  const bool nearest = fast_phase_format && std::fegetround() == FE_TONEAREST && std::fetestexcept(FE_INEXACT) != 0;
  if (nearest) {
    classifier_phase_pass<true>(out, *tonal, phase);
  } else {
    classifier_phase_pass<false>(out, *tonal, phase);
  }
  for (i = 2; i < N2 - 1; ++i) {
    const float tt = std::min(phase.tonality2[i], std::max(phase.tonality2[i - 1], phase.tonality2[i + 1]));
    phase.tonality[i] = .9f * std::max(phase.tonality[i], tt - .1f);
  }
  classical_leak_features(tonal, info, out, phase.tonality, phase.noisiness, lsb_depth, Fs, hp_ener, nearest);
}

static void classical_leak_get_info(classical_leak_state* tonal, classical_leak_info* info_out, int Fs, int len) {
  int pos = tonal->read_pos;
  const int curr_lookahead = (tonal->write_pos - pos + 100) % 100;
  const int subframes = tonal->read_subframe + len / (Fs / 400);
  tonal->read_subframe = subframes % 8;
  tonal->read_pos = (tonal->read_pos + subframes / 8) % 100;

  if (len > Fs / 50 && pos != tonal->write_pos) {
    pos = (pos + 1) % 100;
  }
  if (pos == tonal->write_pos) {
    pos = (pos + 99) % 100;
  }
  const int pos0 = pos;
  const auto& record = tonal->info[pos];
  *info_out = {.music_prob = record.music_prob, .music_prob_min = 0, .music_prob_max = 0, .activity_probability = record.activity_probability, .valid = record.valid, .bandwidth = record.bandwidth};
  if (!info_out->valid) {
    return;
  }
  const int distance = (tonal->write_pos - pos0 + 100) % 100;
  const int future = std::min(3, distance - 1);
  const int past = std::min(6 - future, 99 - distance);
  opus_uint8 max_bandwidth = info_out->bandwidth;
  for (int offset = -past; offset <= future; ++offset) {
    max_bandwidth = std::max(max_bandwidth, static_cast<opus_uint8>(tonal->info[(pos0 + offset + 100) % 100].bandwidth));
  }
  info_out->bandwidth = max_bandwidth;

  int mpos = (pos0 + (curr_lookahead > 15 ? 5 : 0)) % 100;
  int vpos = (pos0 + (curr_lookahead > 15 ? 1 : 0)) % 100;
  float prob_min = 1.f;
  float prob_max = 0.f;
  const float vad_prob = tonal->info[vpos].activity_probability;
  float prob_count = std::max(.1f, vad_prob);
  float prob_avg = prob_count * tonal->info[mpos].music_prob;
  while (1) {
    mpos = (mpos + 1) % 100;
    if (mpos == tonal->write_pos) {
      break;
    }
    vpos = (vpos + 1) % 100;
    if (vpos == tonal->write_pos) {
      break;
    }
    const float pos_vad = tonal->info[vpos].activity_probability;
    prob_min = std::min((prob_avg - 10.f * (vad_prob - pos_vad)) / prob_count, prob_min);
    prob_max = std::max((prob_avg + 10.f * (vad_prob - pos_vad)) / prob_count, prob_max);
    prob_count += std::max(.1f, pos_vad);
    prob_avg += std::max(.1f, pos_vad) * tonal->info[mpos].music_prob;
  }
  info_out->music_prob = prob_avg / prob_count;
  prob_min = std::min(info_out->music_prob, prob_min);
  prob_max = std::max(info_out->music_prob, prob_max);
  prob_min = std::max(prob_min, 0.f);
  prob_max = std::min(prob_max, 1.f);

  if (curr_lookahead < 10) {
    float pmin = prob_min;
    float pmax = prob_max;
    for (int i = 0; i < std::min(tonal->count - 1, 15); ++i) {
      pos = (pos + 99) % 100;
      if (pos == tonal->write_pos) {
        break;
      }
      pmin = std::min(pmin, tonal->info[pos].music_prob);
      pmax = std::max(pmax, tonal->info[pos].music_prob);
    }
    pmin = std::max(0.f, pmin - .1f * vad_prob);
    pmax = std::min(1.f, pmax + .1f * vad_prob);
    prob_min += (1.f - .1f * curr_lookahead) * (pmin - prob_min);
    prob_max += (1.f - .1f * curr_lookahead) * (pmax - prob_max);
  }
  info_out->music_prob_min = prob_min;
  info_out->music_prob_max = prob_max;
}

static void classical_leak_reset(classical_leak_state* s) {
  zero_object(*s);
  s->analysis_read_pos_bak = -1;
}

static void classical_leak_ingest_pcm(classical_leak_state* s, const opus_res* pcm, int frame_size, int channels, int Fs, int lsb_depth) {
  if (!s->initialized) {
    s->mem_fill = 240;
    s->initialized = 1;
  }
  int pcm_len = frame_size;
  int analysis_offset = 0;
  const int step = Fs / 50;
  while (pcm_len > 0) {
    const int chunk = std::min(step, pcm_len);
    const int analysis_len = Fs == 48000 ? chunk / 2 : Fs == 16000 ? 3 * chunk / 2
                                                                   : chunk;
    const int fill = s->mem_fill;
    s->hp_ener_accum += classical_leak_downmix_resample(s, pcm, s->inmem + fill,
                                                        std::min(analysis_len, 720 - fill), analysis_offset, channels, Fs);
    if (analysis_len < 720 - fill) {
      s->mem_fill += analysis_len;
    } else {
      classical_leak_analyze(s, pcm, analysis_len, analysis_offset, channels, lsb_depth, Fs);
    }
    analysis_offset += analysis_len;
    pcm_len -= step;
  }
}

static void pitch_downsample(celt_sig* const* x, int channels, opus_val16* x_lp, int len, celt_sig* const* tail, int split) {
  if constexpr (FLT_EVAL_METHOD != 0) {

    constexpr int factor = 2, offset = 1;
    for (int i = 1; i < len; i++) {
      x_lp[i] = .25f * x[0][(factor * i - offset)] + .25f * x[0][(factor * i + offset)] + .5f * x[0][factor * i];
    }
    x_lp[0] = .25f * x[0][offset] + .5f * x[0][0];
    if (channels == 2) {
      for (int i = 1; i < len; i++) {
        x_lp[i] += .25f * x[1][(factor * i - offset)] + .25f * x[1][(factor * i + offset)] + .5f * x[1][factor * i];
      }
      x_lp[0] += .25f * x[1][offset] + .5f * x[1][0];
    }
    pitch_whiten(x_lp, len);

    return;
  }
  const auto lowpass_channel = [&](int channel, auto store) {
    const auto* head = x[channel];
    const auto segment = [&](const celt_sig* data, int first, int last, int base, opus_val16 previous_odd) {
      for (int i = first; i < last; ++i) {
        const opus_val16 next_odd = .25f * data[2 * i + 1];
        store(x_lp[base + i], previous_odd + next_odd + .5f * data[2 * i]);
        previous_odd = next_odd;
      }
      return previous_odd;
    };
    segment(tail[channel], 0, len - split, split, segment(head, 1, split, 0, .25f * head[1]));
    store(x_lp[0], .25f * head[1] + .5f * head[0]);
  };
  lowpass_channel(0, [](opus_val16& out, opus_val16 value) {
    out = value;
  });
  if (channels == 2)
    lowpass_channel(1, [](opus_val16& out, opus_val16 value) {
      out += value;
    });
  pitch_whiten(x_lp, len);
}

static opus_val16 compute_pitch_gain(opus_val32 xy, opus_val32 xx, opus_val32 yy) {
  return xy / (std::sqrt(1 + xx * yy));
}

constexpr std::array<opus_uint8, 16> second_check{0, 0, 3, 2, 3, 2, 5, 2, 3, 2, 3, 2, 5, 2, 3, 2};
static void celt_pitch_interpolation3(const opus_val16* x, int period, int length, std::span<opus_val32, 3> correlation) {
  opus_val32 sum0 = 0, sum1 = 0, sum2 = 0;
  if (length > 0) {
    const auto* y = x - period - 1;
    opus_val32 y0 = y[0], y1 = y[1];
    for (int i = 0; i < length; ++i) {
      const opus_val32 y2 = y[i + 2];
      const opus_val32 sample = x[i];
      sum0 += sample * y2;
      sum1 += sample * y1;
      sum2 += sample * y0;
      y0 = y1;
      y1 = y2;
    }
  }
  correlation[0] = sum0;
  correlation[1] = sum1;
  correlation[2] = sum2;
}

static opus_val16 refine_pitch(const opus_val16* x, int N, int* T0_, int prev_period, opus_val16 prev_gain,
                               pitch_window_power& power, const pitch_fine_correlations& fine) {
  const bool strict = FLT_EVAL_METHOD != 0 || !std::numeric_limits<float>::is_iec559 || std::numeric_limits<float>::digits != 24 ||
                      N < 0 || N > celt_max_frame_samples || *T0_ < celt_min_pitch_period;
  const bool shared_power = !strict && power.active;
  const auto* reusable_fine = shared_power ? &fine : nullptr;

  constexpr int maxperiod = celt_max_pitch_period / 2;
  constexpr int minperiod = celt_min_pitch_period / 2;
  constexpr int minperiod0 = celt_min_pitch_period;
  opus_val32 xy, xx;
  std::array<opus_val32, 3> xcorr;
  *T0_ /= 2;
  prev_period /= 2;
  N /= 2;
  x += maxperiod;
  if (*T0_ >= maxperiod) {
    *T0_ = maxperiod - 1;
  }
  int T = *T0_;
  const int T0 = T;
  if (shared_power) {
    xx = power.lookup[0];
    if (!pitch_fine_correlation_lookup(reusable_fine, T0, xy))
      xy = celt_inner_prod_c(x, x - T0, N);
  } else {
    dual_inner_prod_c(x, x, x - T0, N, xx, xy);
    prepare_pitch_window_power(x, N, xx, power);
  }
  const auto* yy_lookup = power.lookup.data();
  auto yy = power.terminal;
  const bool finite_interpolation = !strict && ((std::bit_cast<opus_uint32>(xx) & 0x7f800000U) != 0x7f800000U) && ((std::bit_cast<opus_uint32>(yy) & 0x7f800000U) != 0x7f800000U) && ((std::bit_cast<opus_uint32>(prev_gain) & 0x7f800000U) != 0x7f800000U);
  yy = yy_lookup[T0];
  opus_val32 best_xy = xy;
  opus_val32 best_yy = yy;
  opus_val16 g = compute_pitch_gain(xy, xx, yy);
  const opus_val16 g0 = g;
  for (int group = 2; group <= 15; group += 4) {
    int periods[4], second_periods[4];
    int count = 0;
    for (; count < 4 && group + count <= 15; ++count) {
      const int k = group + count;
      const int T1 = celt_udiv(2 * T0 + k, 2 * k);
      if (T1 < minperiod)
        break;
      periods[count] = T1;
      second_periods[count] = k == 2 ? (T1 + T0 > maxperiod ? T0 : T0 + T1) : celt_udiv(2 * second_check[k] * T0 + k, 2 * k);
    }
    if (count == 0)
      break;
    const opus_val16 *a[4], *b[4];
    for (int lane = 0; lane < 4; ++lane) {
      a[lane] = x - periods[lane < count ? lane : 0];
      b[lane] = x - second_periods[lane < count ? lane : 0];
    }
    opus_val32 sa[4] = {}, sb[4] = {};
    if (count == 4) {
      opus_val32 sa0 = 0, sb0 = 0, sa1 = 0, sb1 = 0, sa2 = 0, sb2 = 0, sa3 = 0, sb3 = 0;
      for (int index = 0; index < N; ++index) {
        const auto sample = static_cast<opus_val32>(x[index]);
        sa0 += sample * static_cast<opus_val32>(a[0][index]);
        sb0 += sample * static_cast<opus_val32>(b[0][index]);
        sa1 += sample * static_cast<opus_val32>(a[1][index]);
        sb1 += sample * static_cast<opus_val32>(b[1][index]);
        sa2 += sample * static_cast<opus_val32>(a[2][index]);
        sb2 += sample * static_cast<opus_val32>(b[2][index]);
        sa3 += sample * static_cast<opus_val32>(a[3][index]);
        sb3 += sample * static_cast<opus_val32>(b[3][index]);
      }
      sa[0] = sa0, sb[0] = sb0, sa[1] = sa1, sb[1] = sb1, sa[2] = sa2, sb[2] = sb2, sa[3] = sa3, sb[3] = sb3;
    } else {
      for (int lane = 0; lane < count; ++lane)
        dual_inner_prod_c(x, a[lane], b[lane], N, sa[lane], sb[lane]);
    }
    for (int lane = 0; lane < count; ++lane) {
      const int k = group + lane;
      const int T1 = periods[lane];
      xy = (.5f * (sa[lane] + sb[lane]));
      yy = (.5f * (yy_lookup[T1] + yy_lookup[second_periods[lane]]));
      const opus_val16 g1 = compute_pitch_gain(xy, xx, yy);
      const opus_val16 cont = std::abs(T1 - prev_period) <= 1                     ? prev_gain
                              : std::abs(T1 - prev_period) <= 2 && 5 * k * k < T0 ? .5f * prev_gain
                                                                                  : 0;
      opus_val16 thresh = std::max(.3f, .7f * g0 - cont);
      if (T1 < 3 * minperiod) {
        thresh = std::max(.4f, .85f * g0 - cont);
      }
      if (g1 > thresh) {
        best_xy = xy;
        best_yy = yy;
        T = T1;
        g = g1;
      }
    }
    if (count < 4)
      break;
  }
  if (T < minperiod * 2) {
    const int T1 = T * 5 / 8;
    const int T2 = T * 6 / 8;
    opus_val32 xy2;
    dual_inner_prod_c(x, &x[-T1], &x[-T2], N, xy, xy2);
    const opus_val16 g1 = compute_pitch_gain(xy, xx, yy_lookup[T1]);
    const opus_val16 g2 = compute_pitch_gain(xy2, xx, yy_lookup[T2]);
    if (g1 >= g || g2 >= g) {
      g = 0;
    }
  }
  best_xy = std::max(0.f, best_xy);
  const opus_val16 pg = std::min(g, best_yy <= best_xy ? 1.0f : static_cast<float>(best_xy) / (best_yy + 1));
  const bool reused_interpolation = finite_interpolation &&
                                    pitch_fine_correlation_lookup(reusable_fine, T - 1, xcorr[0]) &&
                                    pitch_fine_correlation_lookup(reusable_fine, T, xcorr[1]) &&
                                    pitch_fine_correlation_lookup(reusable_fine, T + 1, xcorr[2]);
  if (!reused_interpolation) {
    if (finite_interpolation) {
      celt_pitch_interpolation3(x, T, N, xcorr);
    } else {
      for (int k = 0; k < 3; ++k)
        xcorr[static_cast<std::size_t>(k)] = celt_inner_prod_c(x, x - (T + k - 1), N);
    }
  }
  *T0_ = 2 * T + pitch_parabolic_offset(xcorr[0], xcorr[1], xcorr[2]);
  if (*T0_ < minperiod0) {
    *T0_ = minperiod0;
  }
  return pg;
}

namespace {
template <std::size_t Count>
  requires(Count >= celt_default_nb_ebands)
[[nodiscard]] consteval auto make_celt_noise_floor_base(const std::array<opus_int16, Count>& logN) noexcept {
  std::array<opus_val16, celt_default_nb_ebands> base{};
  for (std::size_t i = 0; i < base.size(); ++i) {
    base[i] = (0.0625f) * logN[i] + (.5f) - eMeans[i] + (.0062f) * static_cast<opus_val16>((i + 5) * (i + 5));
  }
  return base;
}

constinit const std::array<opus_val16, celt_default_nb_ebands> celt_noise_floor_base = make_celt_noise_floor_base(logN400);
}

constexpr std::array<opus_val16, 4> pred_coef = numeric_blob_array<opus_val16>(R"blob(3F6600003F4C00003F2600003F000000)blob");
constexpr std::array<opus_val16, 4> beta_coef = numeric_blob_array<opus_val16>(R"blob(3F6B86003F2E14003EBD70003E4CD000)blob");
constexpr opus_val16 beta_intra = 4915 / 32768.;
constexpr std::array<std::array<unsigned char, 42>, 8> e_prob_model = numeric_blob_matrix<unsigned char, 42>(
    R"blob(487F41814280418040803E80408040805C4E5C4F5C4E5A4F742973287228841A841A9111A10CB00AB10B18B3308A3687368435863885378437843D7246604A584B58574A59425B43643B6C3278287A25612B4E32534E5451584B564A57475A495D4A5D4A6D287224752275228F1191129213A20CA50AB207BD06BE08B10917B236733F66426245634A59475B495B4E5956505C425D40663B673C683C75347B2C8A23851F61264D2D3D5A5D3C692A6B296E2D7426712670267C1A841B88138C149B0E9F109E12AA0DB10ABB08C006AF099F0A15B23B6E47564B5554535B42584957485C4B6248693A6B367334723770388133842896218C1D62234D2A2A7960426C2B6F28752C7B20782477217F2186228B15931798149E199A1AA615AD10B80DB80A960D8B0F16B23F724A5254535C52673E6048604365496B48713776347D3476347537873189279D20911D61214D28)blob");
template <bool Fine = false>
[[nodiscard]] constexpr auto floor_to_int_reference(opus_val32 value, int fine_bits = 0) noexcept -> int {
  const auto reference_floor = [fine_bits](opus_val32 input) constexpr noexcept -> int {
    const auto quantized = static_cast<int>(std::floor(static_cast<double>(input)));
    if constexpr (Fine) {
      return std::clamp(quantized, 0, (1 << fine_bits) - 1);
    }
    return quantized;
  };
  if constexpr (!std::numeric_limits<opus_val32>::is_iec559 || std::numeric_limits<opus_val32>::digits != 24 || std::numeric_limits<opus_val32>::max_exponent != 128) {
    return reference_floor(value);
  }
  const auto bits = std::bit_cast<opus_uint32>(value);
  const auto exponent = (bits >> 23) & 255u;
  const bool negative = (bits >> 31) != 0;
  if constexpr (Fine) {
    if (exponent >= 158u || (exponent == 0 && (bits & 0x7fffffu) != 0)) {
      return reference_floor(value);
    }
    if (negative || exponent < 127u) {
      return 0;
    }
    if (exponent >= 127u + static_cast<opus_uint32>(fine_bits)) {
      return (1 << fine_bits) - 1;
    }
    const auto mantissa = (bits & 0x7fffffu) | 0x800000u;
    return static_cast<int>(mantissa >> (150u - exponent));
  } else {
    if (exponent < 127u) {
      if (exponent == 0 && (bits & 0x7fffffu) != 0) {
        return reference_floor(value);
      }
      return (bits & 0x7fffffffu) == 0 ? 0 : negative ? -1
                                                      : 0;
    }
    if (exponent < 150u) {
      const auto mantissa = (bits & 0x7fffffu) | 0x800000u;
      const auto shift = 150u - exponent;
      const auto whole = static_cast<int>(mantissa >> shift);
      const auto fraction = static_cast<int>((mantissa & ((1u << shift) - 1u)) != 0);
      return negative ? -whole - fraction : whole;
    }
    if (exponent < 158u) {
      return static_cast<int>(value);
    }
    return reference_floor(value);
  }
}

OPUSCPP_COLD_NOINLINE static bool celt_eval_intra_adj_pair_cold(
    const IntraAdjPairInput& in, int end, int LM, int c, int i, opus_val16 beta,
    opus_val32 residual, opus_val32 qf0, opus_val32 res_n, int qn,
    int w_i0, int w_n0, int w_i1, int w_n1, float rec_f, double p_don, double p_rec) noexcept {
  const auto bits_from_w = [](int w) noexcept {
    return 8.0 * (15.0 - std::log2(static_cast<double>(w)));
  };
  const double dR_q3 = (bits_from_w(w_i1) + bits_from_w(w_n1)) - (bits_from_w(w_i0) + bits_from_w(w_n0));
  if (std::abs(dR_q3) > 2.0)
    return false;
  constexpr int nbEBands = celt_default_nb_ebands;
  float tot_f = 0.f;
  const celt_ener* bandE_c = in.bandE + c * nbEBands;
  for (int b = 0; b < end; ++b) {
    const float e = bandE_c[b];
    tot_f += std::isfinite(e) ? e * e : 0.f;
  }
  if (tot_f <= 0.f || rec_f < 0.01f * tot_f || p_don > 0.02 * static_cast<double>(tot_f))
    return false;
  const int r = i + 1;
  const int lo_j = static_cast<int>(eband5ms[r]) << LM;
  const int hi_j = std::min<int>(static_cast<int>(eband5ms[r + 1]) << LM, in.N);
  std::array<double, 8> eu{};
  double t = 0.0, w_max = 0.0;
  const celt_norm* Xc = in.X + c * in.N;
  for (int j = lo_j; j < hi_j; ++j) {
    const auto su = static_cast<std::size_t>(j & 7);
    const double v = static_cast<double>(Xc[j]);
    eu[su] += v * v;
    t += v * v;
  }
  if (t <= 0.0)
    return false;
  const double inv_t = 1.0 / t;
  for (int s = 0; s < 8; ++s) {
    eu[static_cast<std::size_t>(s)] *= inv_t;
    w_max = std::max(w_max, eu[static_cast<std::size_t>(s)]);
  }
  if (!(w_max > 0.25))
    return false;
  bool ql = false;
  for (int s = 0; s < 7; ++s) {
    const double cur = eu[static_cast<std::size_t>(s)];
    if (cur >= 0.03125)
      continue;
    double later = 0.0;
    for (int k = s + 1; k < 8; ++k)
      later = std::max(later, eu[static_cast<std::size_t>(k)]);
    if (later > 4.0 * cur) {
      ql = true;
      break;
    }
  }
  if (!ql)
    return false;
  const int wr = static_cast<int>(eband5ms[r + 1]) - static_cast<int>(eband5ms[r]);
  const int d_lo = std::max<int>(0, 8 - std::min<int>(wr, 8));
  const bool use_mid = in.shared_stereo && r >= in.analyzed_intensity;
  std::array<double, 8> ed{};
  double d_sum = 0.0;
  for (int d = d_lo; d < 8; ++d) {
    const int d_lo_j = static_cast<int>(eband5ms[d]) << LM;
    const int d_hi_j = std::min<int>(static_cast<int>(eband5ms[d + 1]) << LM, in.N);
    std::array<double, 8> sd{};
    double td = 0.0;
    if (use_mid) {
      for (int j = d_lo_j; j < d_hi_j; ++j) {
        const auto su = static_cast<std::size_t>(j & 7);
        const double mv = 0.5 * (static_cast<double>(in.X[j]) + static_cast<double>(in.X[in.N + j]));
        sd[su] += mv * mv;
        td += mv * mv;
      }
    } else {
      for (int j = d_lo_j; j < d_hi_j; ++j) {
        const auto su = static_cast<std::size_t>(j & 7);
        const double v = static_cast<double>(Xc[j]);
        sd[su] += v * v;
        td += v * v;
      }
    }
    if (td > 0.0) {
      for (int s = 0; s < 8; ++s) {
        const double v = sd[static_cast<std::size_t>(s)] / td;
        ed[static_cast<std::size_t>(s)] += v;
        d_sum += v;
      }
    }
  }
  if (d_sum <= 0.0)
    return false;
  const double inv_d = 1.0 / d_sum;
  double smear = 0.0, rho_amp = 0.0;
  for (int s = 0; s < 8; ++s) {
    const auto su = static_cast<std::size_t>(s);
    const double dv = ed[su] * inv_d;
    const double uv = eu[su];
    if (uv < 0.03125)
      smear += dv;
    if (uv > 0.0 && dv > 0.0)
      rho_amp += std::sqrt(uv * dv);
  }
  const float rho_f = static_cast<float>(rho_amp);
  if (!(smear >= 0.15 && rho_f > 0.f && rho_amp < 1.0))
    return false;
  const double rho = static_cast<double>(rho_f);
  const double alpha0 = std::exp2(-static_cast<double>(res_n - static_cast<opus_val32>(qn)));
  const double alpha1 = alpha0 * std::exp2(-static_cast<double>(beta));
  const double dD_recv = p_rec * ((alpha0 * alpha0 - 2.0 * alpha0 * rho) - (alpha1 * alpha1 - 2.0 * alpha1 * rho));
  const double gamma0 = std::exp2(-static_cast<double>(residual - qf0));
  const double gamma1 = 2.0 * gamma0;
  const double dD_don_raw = p_don * std::max(0.0, (gamma1 - 1.0) * (gamma1 - 1.0) - (gamma0 - 1.0) * (gamma0 - 1.0));
  const double dD_don = std::max(dD_don_raw, 0.25 * p_don * gamma0 * gamma0);
  return dD_recv > 0.0 && dD_recv >= 8.0 * dD_don;
}

template <bool Encode, bool EnableAdjPair = false>
static int process_coarse_energy_impl(int start, int end, const celt_glog* eBands, celt_glog* oldEBands, opus_int32 budget, opus_int32 tell, celt_glog* error, ec_ctx* coder, int C, int LM, int intra, celt_glog max_decay, const bool* empty_channel, const int* fine_quant, bool full_budget, bool allow_coarse_rd, [[maybe_unused]] const IntraAdjPairInput* adj_pair = nullptr) {
  const auto& prob_model = e_prob_model[static_cast<std::size_t>(LM * 2 + intra)];
  std::array<opus_val32, 2> prev{};
  [[maybe_unused]] std::array<bool, 2> adj_has_pending{};
  [[maybe_unused]] std::array<int, 2> adj_target_qi{};
  int badness = 0;
  if constexpr (Encode) {
    if (tell + 3 <= budget) {
      ec_enc_bit_logp(coder, intra, 3);
    }
  }
  const opus_val16 coef = intra ? 0 : pred_coef[LM];
  const opus_val16 beta = intra ? beta_intra : beta_coef[LM];
  for (int i = start; i < end; ++i) {
    const auto* probability = prob_model.data() + 2 * std::min(i, 20);
    for (int c = 0; c < C; ++c) {
      const int index = i + c * celt_default_nb_ebands;
      const celt_glog old_energy = std::max(-9.f, oldEBands[index]);
      int qi;
      int qi0;
      const auto available = full_budget ? std::numeric_limits<opus_int32>::max() : budget - static_cast<opus_int32>(ec_tell(coder));
      if constexpr (Encode) {
        const celt_glog input_energy = eBands[index];
        const opus_val32 residual = input_energy - coef * old_energy - prev[c];
        const opus_val32 rd_bias = fine_quant == nullptr ? .3390359525563189f : celt_coarse_fine_power_rounding[fine_quant[i]];
        qi = floor_to_int_reference(rd_bias + residual);
        const int qi_raw = qi;
        const auto decay_bound = std::max(-28.f, oldEBands[index]) - max_decay;
        if (qi < 0 && input_energy < decay_bound && !empty_channel[c]) {
          qi = std::min(0, qi + static_cast<int>(decay_bound - input_energy));
        }
        bool adj_applied_pending = false;
        if constexpr (EnableAdjPair) {
          const auto cu = static_cast<std::size_t>(c);
          if (adj_has_pending[cu]) {
            qi = adj_target_qi[cu];
            adj_has_pending[cu] = false;
            adj_applied_pending = true;
          }
        }
        if (!adj_applied_pending && allow_coarse_rd && intra == 0 && available >= 15 && fine_quant != nullptr &&
            fine_quant[i] == 0 && qi == qi_raw && std::abs(qi) >= 2) {
          const opus_val32 biased = rd_bias + residual;
          const opus_val32 margin = qi > 0 ? (biased - static_cast<opus_val32>(qi)) : (static_cast<opus_val32>(qi + 1) - biased);
          if (margin >= 0.f && margin <= .03f) {
            const auto laplace_q3 = [](int q, int p0, int p1) noexcept -> double {
              const int fs0 = p0 << 7;
              const int decay = p1 << 6;
              int fs_k = fs0;
              const int aq = std::abs(q);
              if (aq > 0) {
                const int ft = std::max(1, 32768 - 32 - fs0);
                fs_k = std::max(1, (ft * (16384 - decay)) >> 15);
                for (int s = 1; s < aq; ++s)
                  fs_k = std::max(1, (fs_k * decay) >> 14);
              }
              return 8.0 * (15.0 - std::log2(static_cast<double>(std::max(1, fs_k))));
            };
            const int qi_alt = qi > 0 ? (qi - 1) : (qi + 1);
            opus_val32 pa = prev[c], pb = prev[c];
            double bits_a = 0.0, bits_b = 0.0, d_a = 0.0, d_b = 0.0;
            bool refine_risk = false;
            for (int j = i; j < end; ++j) {
              const int idx_j = j + c * celt_default_nb_ebands;
              const celt_glog oe_j = std::max(-9.f, oldEBands[idx_j]);
              const celt_glog in_j = eBands[idx_j];
              const opus_val32 bj = celt_coarse_fine_power_rounding[fine_quant[j]];
              const celt_glog db_j = std::max(-28.f, oldEBands[idx_j]) - max_decay;
              const opus_val32 ra = in_j - coef * oe_j - pa;
              const opus_val32 rb = in_j - coef * oe_j - pb;
              int qa = (j == i) ? qi : floor_to_int_reference(bj + ra);
              int qb = (j == i) ? qi_alt : floor_to_int_reference(bj + rb);
              if (j > i && !empty_channel[c]) {
                if (qa < 0 && in_j < db_j)
                  qa = std::min(0, qa + static_cast<int>(db_j - in_j));
                if (qb < 0 && in_j < db_j)
                  qb = std::min(0, qb + static_cast<int>(db_j - in_j));
              }
              const auto* pj = prob_model.data() + 2 * std::min(j, 20);
              bits_a += laplace_q3(qa, static_cast<int>(pj[0]), static_cast<int>(pj[1]));
              bits_b += laplace_q3(qb, static_cast<int>(pj[0]), static_cast<int>(pj[1]));
              const double ua = static_cast<double>(ra + bj - .5f - static_cast<opus_val32>(qa));
              const double ub = static_cast<double>(rb + bj - .5f - static_cast<opus_val32>(qb));
              d_a += ua * ua;
              d_b += ub * ub;
              if (fine_quant[j] > 0) {
                if ((rb - static_cast<opus_val32>(qb)) + bj >= 1.f && !((ra - static_cast<opus_val32>(qa)) + bj >= 1.f))
                  refine_risk = true;
              }
              const auto qfa = static_cast<opus_val32>(qa), qfb = static_cast<opus_val32>(qb);
              pa += qfa - beta * qfa;
              pb += qfb - beta * qfb;
            }
            if (!refine_risk && (bits_a - bits_b) >= 40.0 && (d_b - d_a) <= 0.15)
              qi = qi_alt;
          }
        } else if constexpr (EnableAdjPair) {
          const auto cu = static_cast<std::size_t>(c);
          if (!adj_applied_pending && intra == 1 && adj_pair != nullptr && fine_quant != nullptr &&
              i + 1 >= adj_pair->r_start && i + 1 < end && fine_quant[i] == 0 && fine_quant[i + 1] == 0 &&
              (full_budget || (available >= 60 && (available - 3 * C * (end - i)) >= 60)) && qi == qi_raw) {
            const float e_don = adj_pair->bandE[c * celt_default_nb_ebands + i];
            const float e_rec = adj_pair->bandE[c * celt_default_nb_ebands + i + 1];
            const float don_f = std::isfinite(e_don) ? e_don * e_don : 0.f;
            const float rec_f = std::isfinite(e_rec) ? e_rec * e_rec : 0.f;
            const double p_don = static_cast<double>(don_f);
            const double p_rec = static_cast<double>(rec_f);
            if (p_rec > 0.0 && p_don <= 0.15 * p_rec) {
              const int idx_n = (i + 1) + c * celt_default_nb_ebands;
              const celt_glog oe_n = std::max(-9.f, oldEBands[idx_n]);
              const celt_glog in_n = eBands[idx_n];
              const opus_val32 bn = celt_coarse_fine_power_rounding[0];
              const opus_val32 qf0 = static_cast<opus_val32>(qi);
              const opus_val32 prev_n = prev[c] + qf0 - beta * qf0;
              const opus_val32 res_n = in_n - coef * oe_n - prev_n;
              const int qn_raw = floor_to_int_reference(bn + res_n);
              int qn = qn_raw;
              const celt_glog db_n = std::max(-28.f, oldEBands[idx_n]) - max_decay;
              if (qn < 0 && in_n < db_n && !empty_channel[c])
                qn = std::min(0, qn + static_cast<int>(db_n - in_n));
              if (qn == qn_raw && !(qn - 1 < 0 && in_n < db_n && !empty_channel[c])) {
                const auto laplace_w = [](int q, int p0, int p1, bool& exact_ok) noexcept -> int {
                  const int fs0 = p0 << 7;
                  const int decay = p1 << 6;
                  const int aq = std::abs(q);
                  if (aq == 0) {
                    exact_ok = fs0 > 0;
                    return std::max(1, fs0);
                  }
                  int fl = fs0;
                  const int ft = std::max(0, 32768 - 32 - fs0);
                  int fs_k = (ft * (16384 - decay)) >> 15;
                  for (int s = 1; fs_k > 0 && s < aq; ++s) {
                    fl += 2 * fs_k + 2;
                    fs_k = (fs_k * decay) >> 14;
                  }
                  exact_ok = (fs_k > 0 && fl + 2 * fs_k + 2 <= 32768);
                  return std::max(1, fs_k + 1);
                };
                const auto* p_i = prob_model.data() + 2 * std::min(i, 20);
                const auto* p_n = prob_model.data() + 2 * std::min(i + 1, 20);
                bool ok_i0 = false, ok_n0 = false, ok_i1 = false, ok_n1 = false;
                const int w_i0 = laplace_w(qi, static_cast<int>(p_i[0]), static_cast<int>(p_i[1]), ok_i0);
                const int w_n0 = laplace_w(qn, static_cast<int>(p_n[0]), static_cast<int>(p_n[1]), ok_n0);
                const int w_i1 = laplace_w(qi + 1, static_cast<int>(p_i[0]), static_cast<int>(p_i[1]), ok_i1);
                const int w_n1 = laplace_w(qn - 1, static_cast<int>(p_n[0]), static_cast<int>(p_n[1]), ok_n1);
                if (ok_i1 && ok_n1) {
                  const long long num = static_cast<long long>(w_i0) * w_n0;
                  const long long den = static_cast<long long>(w_i1) * w_n1;
                  if (num * 6 >= den * 5 && num * 5 <= den * 6 &&
                      celt_eval_intra_adj_pair_cold(*adj_pair, end, LM, c, i, beta, residual, qf0, res_n, qn,
                                                    w_i0, w_n0, w_i1, w_n1, rec_f, p_don, p_rec)) {
                    ++qi;
                    adj_has_pending[cu] = true;
                    adj_target_qi[cu] = qn - 1;
                  }
                }
              }
            }
          }
        }
        qi0 = qi;
        const int bits_left = available - 3 * C * (end - i);
        if (i != start && bits_left < 30) {
          if (bits_left < 24) {
            qi = std::min(1, qi);
          }
          if (bits_left < 16) {
            qi = std::max(-1, qi);
          }
        }
        if (available >= 15) {
          ec_laplace_encode(coder, &qi, probability[0] << 7, probability[1] << 6);
        } else if (available >= 2) {
          qi = std::clamp(qi, -1, 1);
          ec_enc_icdf(coder, 2 * qi ^ -(qi < 0), shared_three_step_icdf.data(), 2);
        } else if (available >= 1) {
          qi = std::min(0, qi);
          ec_enc_bit_logp(coder, -qi, 1);
        } else {
          qi = -1;
        }
        error[index] = residual - qi;
        badness += std::abs(qi0 - qi);
      } else {
        if (available >= 15) {
          qi = ec_laplace_decode(coder, probability[0] << 7, probability[1] << 6);
        } else if (available >= 2) {
          qi = ec_dec_icdf(coder, shared_three_step_icdf.data(), 2);
          qi = (qi >> 1) ^ -(qi & 1);
        } else {
          qi = available >= 1 ? -ec_dec_bit_logp(coder, 1) : -1;
        }
      }
      const auto quantized = static_cast<opus_val32>(qi);
      oldEBands[index] = coef * old_energy + prev[c] + quantized;
      prev[c] += quantized - beta * quantized;
    }
  }
  return badness;
}

template <bool Encode>
static int process_coarse_energy(int start, int end, const celt_glog* eBands, celt_glog* oldEBands, opus_int32 budget, opus_int32 tell, celt_glog* error, ec_ctx* coder, int C, int LM, int intra, celt_glog max_decay, const bool* empty_channel, const int* fine_quant, bool full_budget) {
  return process_coarse_energy_impl<Encode>(start, end, eBands, oldEBands, budget, tell, error, coder, C, LM, intra, max_decay, empty_channel, fine_quant, full_budget, false);
}

static void quant_coarse_energy_rd(int start, int end, const celt_glog* eBands, celt_glog* oldEBands, opus_uint32 budget, celt_glog* error, ec_enc* enc, int C, int LM, int nbAvailableBytes, int force_intra, opus_val32* delayedIntra, int two_pass, int loss_rate, const bool* empty_channel, const int* fine_quant, std::span<std::byte, 1275> intra_bytes, bool allow_coarse_rd, const IntraAdjPairInput* adj_pair) {
  int intra = force_intra || (!two_pass && *delayedIntra > 2 * C * (end - start) && nbAvailableBytes > (end - start) * C);
  const opus_int32 intra_bias = two_pass ? static_cast<opus_int32>((budget * *delayedIntra * loss_rate) / (C * 512)) : 0;
  opus_val32 new_distortion = 0;
  for (int c = 0; c < C; ++c) {
    for (int i = start; i < end; ++i) {
      const celt_glog d = eBands[c * celt_default_nb_ebands + i] - oldEBands[c * celt_default_nb_ebands + i];
      new_distortion = new_distortion + static_cast<opus_val32>(d) * static_cast<opus_val32>(d);
    }
  }
  new_distortion = std::min(200.0f, new_distortion);
  const opus_uint32 tell = ec_tell(enc);
  const bool full_budget = C == 2 && static_cast<opus_int64>(budget) - tell >= 18LL * C * (end - start) + 33;
  if (tell + 3 > budget) {
    two_pass = 0;
    intra = 0;
  }
  celt_glog max_decay = (16.f);
  if (end - start > 10) {
    max_decay = std::min(max_decay, .125f * nbAvailableBytes);
  }
  const ec_enc enc_start = *enc;
  const bool trial_intra = two_pass && !intra;
  std::array<celt_glog, celt_max_channels * celt_default_nb_ebands> old_intra;
  std::array<celt_glog, celt_max_channels * celt_default_nb_ebands> err_intra{};
  int badness1 = 0;
  if (trial_intra) {
    std::copy_n(oldEBands, C * celt_default_nb_ebands, old_intra.data());
    badness1 = adj_pair != nullptr
                   ? process_coarse_energy_impl<true, true>(start, end, eBands, old_intra.data(), budget, tell, err_intra.data(), enc, C, LM, 1,
                                                            max_decay, empty_channel, fine_quant, full_budget, false, adj_pair)
                   : process_coarse_energy_impl<true, false>(start, end, eBands, old_intra.data(), budget, tell, err_intra.data(), enc, C, LM, 1,
                                                             max_decay, empty_channel, fine_quant, full_budget, false, nullptr);
    std::memcpy(intra_bytes.data(), enc->buf + enc_start.offs, enc->offs - enc_start.offs);
  }
  const ec_enc enc_intra = *enc;
  *enc = enc_start;
  const int badness2 = (intra != 0 && adj_pair != nullptr)
                           ? process_coarse_energy_impl<true, true>(start, end, eBands, oldEBands, budget, tell, error, enc, C, LM, intra,
                                                                    max_decay, empty_channel, fine_quant, full_budget, allow_coarse_rd, adj_pair)
                           : process_coarse_energy_impl<true, false>(start, end, eBands, oldEBands, budget, tell, error, enc, C, LM, intra,
                                                                     max_decay, empty_channel, fine_quant, full_budget, allow_coarse_rd, nullptr);
  if (trial_intra && (badness1 < badness2 || (badness1 == badness2 && static_cast<int>(ec_tell_frac(enc)) + intra_bias > static_cast<int>(ec_tell_frac(&enc_intra))))) {
    *enc = enc_intra;
    std::memcpy(enc->buf + enc_start.offs, intra_bytes.data(), enc_intra.offs - enc_start.offs);
    std::copy_n(old_intra.data(), C * celt_default_nb_ebands, oldEBands);
    std::copy_n(err_intra.data(), C * celt_default_nb_ebands, error);
    intra = 1;
  }
  *delayedIntra = intra ? new_distortion : pred_coef[LM] * pred_coef[LM] * *delayedIntra + new_distortion;
}

constexpr std::array<float, 9> fine_power_decision_bias{0.f, 0.084962502121925354f, 0.043106608092784882f, 0.021633801981806755f, 0.010827038437128067f, 0.0054147890768945217f, 0.0027075533289462328f, 0.001353796455077827f, 0.00067690073046833277f};

template <bool Encode, bool Finalise>
static void process_fine_energy(int start, int end, celt_glog* oldEBands, celt_glog* error, const int* fine_quant, const int* fine_priority, int bits_left, ec_ctx* coder, int C) {
  for (int prio = 0; prio <= static_cast<int>(Finalise); ++prio) {
    for (int i = start; i < end && (!Finalise || bits_left >= C); ++i) {
      const int bits = Finalise ? 1 : fine_quant[i];
      if (Finalise ? fine_quant[i] >= 8 || fine_priority[i] != prio : bits <= 0 || C * bits > bits_left)
        continue;
      const int scale = 1 << (14 - fine_quant[i] - Finalise);
      for (int c = 0; c < C; ++c) {
        const int index = i + c * celt_default_nb_ebands;
        int q2 = 0;
        if constexpr (Encode) {
          if constexpr (Finalise)
            q2 = error[index] < fine_power_decision_bias[fine_quant[i] + 1] * scale * (1.f / 16384) ? 0 : 1;
          else
            q2 = floor_to_int_reference<true>((error[index] + .5f) * (1 << bits) - fine_power_decision_bias[bits], bits);
        }
        q2 = ec_code<ec_enc_bits, ec_dec_bits>(coder, Encode, q2, bits);
        const auto offset = Finalise ? (q2 - .5f) * scale * (1.f / 16384) : (q2 + .5f) * scale * (1.f / 16384) - .5f;
        oldEBands[index] += offset;
        if constexpr (Encode)
          error[index] -= offset;
      }
      bits_left -= C * bits;
    }
  }
}

constexpr std::array<unsigned char, 24> LOG2_FRAC_TABLE =
    numeric_blob_array<unsigned char>(R"blob(00080D10131517181A1B1C1D1E1F20202122222324242525)blob");

static inline int celt_base_fine_bits(int band, int bits, int C, int LM, int intensity, int dual_stereo, int* priority) noexcept {
  const int N = (eband5ms[band + 1] - eband5ms[band]) << LM;
  const int den = C * N + (C == 2 && N > 2 && !dual_stereo && band < intensity);
  const int NClogN = den * (logN400[band] + (LM << 3));
  int offset = (NClogN >> 1) - den * 21;
  if (N == 2)
    offset += den << 3 >> 2;
  if (bits + offset < (den * 2 << 3))
    offset += NClogN >> 2;
  else if (bits + offset < (den * 3 << 3))
    offset += NClogN >> 3;
  int fine = celt_udiv(std::max(0, bits + offset + (den << 2)), den) >> 3;
  if (C * fine > (bits >> 3))
    fine = bits >> (C > 1) >> 3;
  fine = std::min(fine, 8);
  if (priority != nullptr)
    *priority = fine * (den << 3) >= bits + offset;
  return fine;
}

template <bool Encode>
static int clt_compute_allocation(int start, int end, const int* offsets, const int* cap, int alloc_trim, int* intensity, int* dual_stereo, int bytes, int is_transient, int* anti_collapse_rsv, opus_int32* balance, int* bits, int* ebits, int* fine_priority, int C, int LM, ec_ctx* ec, int prev, int signalBandwidth, const celt_band_distortion* distortion, const celt_glog* coarse_error) {
  opus_int32 total = ((static_cast<opus_int32>(bytes) * 8) << 3) - static_cast<opus_int32>(ec_tell_frac(ec)) - 1;
  *anti_collapse_rsv = is_transient && LM >= 2 && total >= ((LM + 2) << 3) ? (1 << 3) : 0;
  total = std::max(total - *anti_collapse_rsv, 0);
  constexpr int len = celt_default_nb_ebands;
  const int alloc_floor = C << 3;
  const int stereo = C > 1;
  int skip_start = start;
  const int skip_rsv = total >= 1 << 3 ? 1 << 3 : 0;
  total -= skip_rsv;
  const bool intensity_coded = C == 2 && LOG2_FRAC_TABLE[end - start] <= total;
  int intensity_rsv = intensity_coded ? LOG2_FRAC_TABLE[end - start] : 0;
  total -= intensity_rsv;
  const int dual_stereo_rsv = intensity_coded && total >= 1 << 3 ? 1 << 3 : 0;
  total -= dual_stereo_rsv;
  std::array<std::array<int, celt_default_nb_ebands>, 4> allocation_workspace;
  auto& [bits1, bits2, thresh, trim_offset] = allocation_workspace;
  auto& band_channel_width = bits1;
  for (int band = start; band < end; ++band) {
    const auto band_width = eband5ms[band + 1] - eband5ms[band];
    const auto band_min_bits = ((3 * band_width) << LM << 3) >> 4;
    thresh[band] = std::max(alloc_floor, band_min_bits);
    band_channel_width[band] = C * band_width;
    trim_offset[band] = band_channel_width[band] * (alloc_trim - 5 - LM) * (end - band - 1) * (1 << (LM + 3)) >> 6;
    if ((band_width << LM) == 1) {
      trim_offset[band] -= alloc_floor;
    }
  }
  const auto vector_bits = [&](int vector, int band, bool add_offset) {
    int value = band_channel_width[band] * band_allocation[vector * len + band] << LM >> 2;
    if (value > 0) {
      value = std::max(0, value + trim_offset[band]);
    }
    return value + (add_offset ? offsets[band] : 0);
  };
  const auto sweep = [&]<bool Store>(auto value_of) {
    opus_int32 sum = 0;
    bool done = false;
    for (int band = end; band-- > start;) {
      int value = value_of(band);
      if (value < thresh[band] && !done) {
        value = value >= alloc_floor ? alloc_floor : 0;
      } else {
        done = true;
      }
      value = std::min(value, cap[band]);
      if constexpr (Store)
        bits[band] = value;
      sum += value;
    }
    return sum;
  };
  int lo = 1;
  int hi = celt_allocation_vector_count - 1;
  for (; lo <= hi;) {
    const int mid = (lo + hi) >> 1;
    if (sweep.template operator()<false>([&](int band) {
          return vector_bits(mid, band, true);
        }) > total) {
      hi = mid - 1;
    } else
      lo = mid + 1;
  }
  hi = lo--;
  for (int band = start; band < end; ++band) {
    const int bits1j = vector_bits(lo, band, lo > 0);
    const int bits2j =
        hi >= celt_allocation_vector_count ? std::max(0, cap[band] + trim_offset[band]) + offsets[band] : vector_bits(hi, band, true);
    if (offsets[band] > 0) {
      skip_start = band;
    }
    bits2[band] = std::max(0, bits2j - bits1j);
    bits1[band] = bits1j;
  }
  const auto interpolate = [&]<bool Store>(int fraction) {
    return sweep.template operator()<Store>([&](int band) {
      return bits1[band] + (fraction * static_cast<opus_int32>(bits2[band]) >> 6);
    });
  };
  lo = 0;
  hi = 1 << 6;
  for (int iteration = 0; iteration < 6; ++iteration) {
    const int mid = (lo + hi) >> 1;
    if (interpolate.template operator()<false>(mid) > total) {
      hi = mid;
    } else {
      lo = mid;
    }
  }
  opus_int32 psum = interpolate.template operator()<true>(lo);
  const auto distribute = [&](int cut, opus_int32 left, int edge, int dual, auto&& visit) {
    const int coefficients = eband5ms[cut] - eband5ms[start];
    const opus_int32 percoeff = celt_udiv(left, coefficients);
    left -= coefficients * percoeff;
    opus_int32 carry = 0;
    for (int band = start; band < cut; ++band) {
      const int N0 = eband5ms[band + 1] - eband5ms[band];
      const int remainder = static_cast<int>(std::min(left, N0));
      left -= remainder;
      const opus_int32 bit = bits[band] + static_cast<int>(percoeff) * N0 + remainder + carry;
      const bool angular = (N0 << LM) > 1;
      const int given = std::min<opus_int32>(bit, angular ? cap[band] : alloc_floor);
      int priority = 1;
      int fine = angular ? celt_base_fine_bits(band, given, C, LM, edge, dual, &priority) : 0;
      const int shape = given - (C * fine << 3);
      opus_int32 excess = bit - given;
      if (excess > 0) {
        const int extra_fine = std::min<int>(excess >> (stereo + 3), 8 - fine);
        fine += extra_fine;
        const int extra_bits = extra_fine * C << 3;
        priority = extra_bits >= excess - carry;
        excess -= extra_bits;
      }
      visit(band, shape, fine, priority);
      carry = excess;
    }
    return carry;
  };
  int codedBands = end;
  for (;; --codedBands) {
    const int band = codedBands - 1;
    if (band <= skip_start) {
      total += skip_rsv;
      break;
    }
    opus_int32 left = total - psum;
    const opus_int32 percoeff = celt_udiv(left, eband5ms[codedBands] - eband5ms[start]);
    left -= (eband5ms[codedBands] - eband5ms[start]) * percoeff;
    const int rem = std::max<opus_int32>(left - (eband5ms[band] - eband5ms[start]), 0);
    const int band_width = eband5ms[codedBands] - eband5ms[band];
    int band_bits = bits[band] + percoeff * band_width + rem;
    const int next_intensity = intensity_rsv > 0 ? LOG2_FRAC_TABLE[band - start] : 0;
    if (band_bits >= std::max(thresh[band], alloc_floor + (1 << 3))) {
      if constexpr (Encode) {
        const bool depth_eligible = (band_width << LM) > 1;
        const int depth_threshold = depth_eligible ? (band > signalBandwidth ? 9 : (band < prev ? 7 : 9)) : 0;
        const int retained_bits = std::min(band_bits, cap[band]);
        const int funded_shape = depth_eligible ? retained_bits - (C * celt_base_fine_bits(band, retained_bits, C, LM, *intensity, *intensity <= start ? 0 : *dual_stereo, nullptr) << 3) : band_bits;
        bool keep = codedBands <= start + 2 ||
                    (funded_shape > ((depth_threshold * band_width << LM << 3) >> 4) && (band <= signalBandwidth || codedBands > 17));
        if (distortion != nullptr && keep && codedBands > start + 2) {
          const auto band_loss = [&](int i, int shape_q3, int fine, int right_edge) {
            const auto& p = distortion[i];
            const int shape_channels = C == 2 && i < right_edge ? 2 : 1;
            const float rate = static_cast<float>(shape_q3) / shape_channels - p.first_pulse_q3;
            const auto direction_loss = rate < 0.f ? 1.f : (1.f - p.spike_square) * std::exp2(-2.f * rate * p.inverse_dimension_q3);
            const auto gain_loss = [&](float residual) {
              float requantised = 0.f;
              if (fine > 0) {
                const int count = 1 << fine;
                const int q = floor_to_int_reference<true>((residual + .5f) * count - fine_power_decision_bias[fine], fine);
                requantised = ((q + .5f) / count) - .5f;
              }
              const auto delta = std::exp2(std::clamp(requantised - residual, -8.f, 8.f)) - 1.f;
              return delta * delta;
            };
            auto amplitude_loss = p.left_fraction * gain_loss(coarse_error[i]);
            if (C == 2)
              amplitude_loss += (1.f - p.left_fraction) * gain_loss(coarse_error[celt_default_nb_ebands + i]);
            return p.weight * (direction_loss + amplitude_loss);
          };
          const auto loss = [&](int cut, int active, int distributed, int remaining) {
            const int available = active - distributed;
            if (available < 0)
              return std::pair{std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()};
            float sum = 0.f, worst = 0.f;
            const int right_edge = remaining > 0 ? std::min(*intensity, cut) : 0;
            distribute(cut, available, right_edge, right_edge > start ? *dual_stereo : 0, [&](int i, int shape, int fine, int) {
              const auto band_error = band_loss(i, shape, fine, right_edge);
              sum += band_error;
              worst = std::max(worst, band_error);
            });
            return std::pair{sum, worst};
          };
          const int retained_floor = band_bits - (1 << 3) >= alloc_floor ? alloc_floor : 0;
          const int skip_cost = psum + (1 << 3) - bits[band] - intensity_rsv + next_intensity + retained_floor;
          const int reclaimed = band - 1 <= skip_start ? skip_rsv : 0;
          const auto [kept, worst_kept] = loss(codedBands, total, psum, intensity_rsv);
          const auto omitted = band_loss(band, 0, retained_floor != 0, 0);
          if (std::isfinite(kept) && omitted <= worst_kept) {
            const auto [distributed, worst_distributed] = loss(band, total + reclaimed, skip_cost, next_intensity);
            const auto skipped = distributed + omitted;
            if (std::isfinite(skipped) && skipped < kept)
              keep = worst_distributed > worst_kept;
          }
        }
        ec_enc_bit_logp(ec, keep, 1);
        if (keep)
          break;
      } else if (ec_dec_bit_logp(ec, 1)) {
        break;
      }
      psum += 1 << 3;
      band_bits -= 1 << 3;
    }
    psum -= bits[band] + intensity_rsv;
    intensity_rsv = next_intensity;
    bits[band] = band_bits >= alloc_floor ? alloc_floor : 0;
    psum += intensity_rsv + bits[band];
  }
  if (intensity_rsv > 0) {
    *intensity = start + ec_code<ec_enc_uint, ec_dec_uint>(ec, Encode, Encode ? std::min(*intensity, codedBands) - start : 0, codedBands + 1 - start);
  } else
    *intensity = 0;
  if (*intensity <= start || dual_stereo_rsv == 0) {
    total += dual_stereo_rsv;
    *dual_stereo = 0;
  } else
    *dual_stereo = ec_code<ec_enc_bit_logp, ec_dec_bit_logp>(ec, Encode, *dual_stereo, 1U);
  *balance = distribute(codedBands, total - psum, *intensity, *dual_stereo, [&](int band, int shape, int fine, int priority) {
    bits[band] = shape;
    ebits[band] = fine;
    fine_priority[band] = priority;
  });
  for (int band = codedBands; band < end; ++band) {
    ebits[band] = bits[band] >> stereo >> 3;
    bits[band] = 0;
    fine_priority[band] = ebits[band] < 1;
  }
  return codedBands;
}

static opus_int32 stereo_itheta(const celt_norm* X, const celt_norm* Y, int stereo, int N) {
  opus_val32 Emid = 0;
  opus_val32 Eside = 0;
  const auto accumulate = [&]<bool Stereo>() {
    for (int i = 0; i < N; i++) {
      const celt_norm m = Stereo ? X[i] + Y[i] : X[i];
      const celt_norm s = Stereo ? X[i] - Y[i] : Y[i];
      Emid = Emid + static_cast<opus_val32>(m) * static_cast<opus_val32>(m);
      Eside = Eside + static_cast<opus_val32>(s) * static_cast<opus_val32>(s);
    }
  };
  stereo ? accumulate.template operator()<true>() : accumulate.template operator()<false>();
  const opus_val32 mid = std::sqrt(Emid);
  const opus_val32 side = std::sqrt(Eside);
  const auto angle = side * side + mid * mid < 1e-18f ? 0.0f : side < mid ? celt_atan_norm(side / mid)
                                                                          : 1.0f - celt_atan_norm(mid / side);
  return static_cast<int>(std::floor(.5f + 65536.f * 16384 * angle));
}

constexpr auto silk_max_fs_kHz = 16, silk_max_frame_length = 20 * silk_max_fs_kHz, silk_max_subfr_length = 5 * silk_max_fs_kHz,
               silk_max_ltp_mem_length = 20 * silk_max_fs_kHz, silk_max_ltp_buffer_length = silk_max_ltp_mem_length + silk_max_frame_length,
               silk_max_delayed_decision_states = 4;
constexpr auto silk_max_resampler_batch_size = 480, silk_max_resampler_fir_order = 36;
constexpr auto silk_max_resampler_reconfig_samples = 45 * silk_max_fs_kHz;
constexpr auto silk_max_resampler_api_reconfig_samples = 45 * 48;

static void silk_CNG(silk_decoder_state* psDec, silk_decoder_control* psDecCtrl, opus_int16 frame[], int length) {
  const bool updates_cng_history = psDec->lossCnt == 0 && psDec->prevSignalType == 0;
  const bool generates_cng = psDec->lossCnt != 0;
  if ((updates_cng_history || generates_cng) && psDec->sCNG == nullptr) {
    psDec->sCNG = static_cast<silk_CNG_struct*>(std::calloc(1, sizeof(silk_CNG_struct)));
    silk_CNG_Reset(psDec);
  }
  silk_CNG_struct* psCNG = psDec->sCNG;
  if (psCNG == nullptr) {
    return;
  }
  if (updates_cng_history) {
    for (int i = 0; i < psDec->LPC_order; i++) {
      psCNG->CNG_smth_NLSF_Q15[i] = silk_mla_wb(psCNG->CNG_smth_NLSF_Q15[i], psDec->prevNLSF_Q15[i] - psCNG->CNG_smth_NLSF_Q15[i], 16348);
    }
    const int subfr = static_cast<int>(
        std::max_element(psDecCtrl->Gains_Q16, psDecCtrl->Gains_Q16 + psDec->nb_subfr) - psDecCtrl->Gains_Q16);
    const auto history_length = static_cast<std::size_t>(std::min((psDec->nb_subfr - 1) * psDec->subfr_length, 256 - psDec->subfr_length));
    std::memmove(psCNG->CNG_exc_low + psDec->subfr_length, psCNG->CNG_exc_low, history_length * sizeof(opus_uint16));
    std::memmove(psCNG->CNG_exc_high + psDec->subfr_length, psCNG->CNG_exc_high, history_length * sizeof(opus_int8));
    copy_n_items(psDec->exc_low + subfr * psDec->subfr_length, static_cast<std::size_t>(psDec->subfr_length), psCNG->CNG_exc_low);
    copy_n_items(psDec->exc_high + subfr * psDec->subfr_length, static_cast<std::size_t>(psDec->subfr_length), psCNG->CNG_exc_high);
    for (int i = 0; i < psDec->nb_subfr; i++) {
      psCNG->CNG_smth_Gain_Q16 = silk_mla_wb(psCNG->CNG_smth_Gain_Q16, psDecCtrl->Gains_Q16[i] - psCNG->CNG_smth_Gain_Q16, 4634);
      if (multiply_q16(psCNG->CNG_smth_Gain_Q16, 46396) > psDecCtrl->Gains_Q16[i]) {
        psCNG->CNG_smth_Gain_Q16 = psDecCtrl->Gains_Q16[i];
      }
    }
  }
  if (generates_cng) {
    opus_int32 CNG_sig_Q14[silk_max_frame_length + 16];
    opus_int16 A_Q12[16];
    opus_int32 gain_Q16 = multiply_q16(psDec->sPLC.randScale_Q14, psDec->sPLC.prevGain_Q16[1]);
    if (gain_Q16 >= (1 << 21) || psCNG->CNG_smth_Gain_Q16 > (1 << 23)) {
      const auto gain = gain_Q16 >> 16;
      const auto cng_gain = psCNG->CNG_smth_Gain_Q16 >> 16;
      gain_Q16 = wrap_shift_left(silk_SQRT_APPROX(wrap_subtract(cng_gain * cng_gain, wrap_shift_left(gain * gain, 5))), 16);
    } else {
      gain_Q16 = wrap_shift_left(silk_SQRT_APPROX(wrap_subtract(multiply_q16(psCNG->CNG_smth_Gain_Q16, psCNG->CNG_smth_Gain_Q16),
                                                                wrap_shift_left(multiply_q16(gain_Q16, gain_Q16), 5))),
                                 8);
    }
    const opus_int32 gain_Q10 = ((gain_Q16) >> (6));
    const int exc_mask = static_cast<int>(std::bit_floor(static_cast<unsigned>(length) + 1U) - 1U);
    silk_NLSF2A(A_Q12, psCNG->CNG_smth_NLSF_Q15, psDec->LPC_order);
    for (int i = 0; i < length; ++i) {
      psCNG->rand_seed = silk_next_rand_seed(psCNG->rand_seed);
      const int index = (psCNG->rand_seed >> 24) & exc_mask;
      CNG_sig_Q14[16 + i] = silk_read_excitation(psCNG->CNG_exc_low[index], psCNG->CNG_exc_high[index]);
    }
    silk_lpc_synth_q14<true>(CNG_sig_Q14 + 16, psCNG->CNG_synth_state, A_Q12, psDec->LPC_order, frame, length, gain_Q10);
  } else {
    std::memset(psCNG->CNG_synth_state, 0, static_cast<std::size_t>(psDec->LPC_order * sizeof(opus_int32)));
  }
}

template <bool Encode, typename Coder, typename PulseSpan>
void silk_process_signs(Coder* coder, PulseSpan pulses, const int signalType, const int quantOffsetType,
                        std::span<const int> sum_pulses, bool reconstruct_signs = true) {
  const auto* icdf_ptr = silk_sign_iCDF.data() + 7 * (quantOffsetType + (signalType << 1));
  for (auto block_index = std::size_t{}; block_index < sum_pulses.size(); ++block_index) {
    const auto pulse_count = sum_pulses[block_index];
    if (pulse_count <= 0) {
      continue;
    }
    const auto cutoff = icdf_ptr[std::min(pulse_count & 0x1F, 6)];
    const auto offset = block_index * 16;
    auto pulse_block = pulses.subspan(offset, Encode ? std::min<std::size_t>(16, pulses.size() - offset) : 16);
    for (auto pulse_index = std::size_t{}; pulse_index < pulse_block.size(); ++pulse_index) {
      auto& pulse = pulse_block[pulse_index];
      if constexpr (Encode) {
        if (pulse != 0) {
          ec_enc_binary_icdf8(coder, (pulse >> 15) + 1, cutoff);
        }
      } else if (pulse > 0) {
        const int sign = ec_dec_binary_icdf8(coder, cutoff);
        if (reconstruct_signs) {
          const int sign_mask = sign - 1;
          pulse = static_cast<opus_int16>((pulse ^ sign_mask) - sign_mask);
        }
      }
    }
  }
}

[[nodiscard]] static int stable_pitch_average(const std::array<opus_uint16, 3>& history) noexcept {
  const auto [minimum, maximum] = std::minmax({history[0], history[1], history[2]});
  if (minimum == 0) {
    return 0;
  }
  const int average = (history[0] + history[1] + history[2] + 1) / 3;
  return (static_cast<int>(maximum) - minimum) * 32 <= average ? average : 0;
}

static void silk_PLC_update(silk_decoder_state* psDec, silk_decoder_control* psDecCtrl) {
  opus_int32 LTP_Gain_Q14 = 0;
  auto* psPLC = &psDec->sPLC;
  psDec->prevSignalType = psDec->indices.signalType;
  if (psDec->indices.signalType == 2) {
    for (int j = 0; j < psDec->nb_subfr && j * psDec->subfr_length < psDecCtrl->pitchL[psDec->nb_subfr - 1]; j++) {
      const auto* coefficients = psDecCtrl->LTPCoef_Q14 + (psDec->nb_subfr - 1 - j) * 5;
      const opus_int32 temp_LTP_Gain_Q14 = std::accumulate(coefficients, coefficients + 5, opus_int32{0});
      if (temp_LTP_Gain_Q14 > LTP_Gain_Q14) {
        LTP_Gain_Q14 = temp_LTP_Gain_Q14;
        psPLC->pitchL_Q8 = wrap_shift_left(psDecCtrl->pitchL[psDec->nb_subfr - 1 - j], 8);
      }
    }
    psPLC->LTPCoef_Q14 = static_cast<opus_int16>(LTP_Gain_Q14);
    if (LTP_Gain_Q14 < 11469) {
      psPLC->LTPCoef_Q14 = silk_mul_i16_shift<10>(psPLC->LTPCoef_Q14, (11469 << 10) / std::max(LTP_Gain_Q14, 1));
    } else if (LTP_Gain_Q14 > 15565) {
      psPLC->LTPCoef_Q14 = silk_mul_i16_shift<14>(psPLC->LTPCoef_Q14, (15565 << 14) / LTP_Gain_Q14);
    }
  } else {
    psPLC->pitchL_Q8 = wrap_shift_left(18 * psDec->fs_kHz, 8);
    psPLC->LTPCoef_Q14 = 0;
  }
  std::memcpy(psPLC->prevLPC_Q12, psDecCtrl->PredCoef_Q12[1], static_cast<std::size_t>(psDec->LPC_order * sizeof(opus_int16)));
  psPLC->prevLTP_scale_Q14 = psDecCtrl->LTP_scale_Q14;
  std::memcpy(psPLC->prevGain_Q16, psDecCtrl->Gains_Q16 + psDec->nb_subfr - 2, static_cast<std::size_t>(2 * sizeof(opus_int32)));
  psPLC->subfr_length = psDec->subfr_length;
  psPLC->nb_subfr = psDec->nb_subfr;
  psPLC->pitch_history[static_cast<std::size_t>(psPLC->pitch_history_index)] =
      psDec->indices.signalType == 2 ? static_cast<opus_uint16>(rounded_rshift(psPLC->pitchL_Q8, 8)) : 0;
  psPLC->pitch_history_index = (psPLC->pitch_history_index + 1) & 3;
}

static void silk_PLC_energy(opus_int32* energy1, int* shift1, opus_int32* energy2, int* shift2, std::span<const opus_uint16> exc_low, std::span<const opus_int8> exc_high, std::span<const opus_int32> prevGain_Q10, int subfr_length, int nb_subfr) {
  opus_int16 exc_buf[2 * silk_max_subfr_length];
  for (int k = 0; k < 2; k++) {
    for (int i = 0; i < subfr_length; i++) {
      const int index = i + (k + nb_subfr - 2) * subfr_length;
      exc_buf[k * subfr_length + i] = saturate_int16_from_int32(multiply_q16(silk_read_excitation(exc_low[index], exc_high[index]), prevGain_Q10[k]) >> 8);
    }
  }
  silk_sum_sqr_shift(energy1, shift1, exc_buf, subfr_length);
  silk_sum_sqr_shift(energy2, shift2, exc_buf + subfr_length, subfr_length);
}

static void silk_PLC_conceal(silk_decoder_state* psDec, silk_decoder_control* psDecCtrl, std::span<opus_int16> frame) {
  silk_PLC_struct* psPLC = &psDec->sPLC;
  const auto* A_Q12 = psPLC->prevLPC_Q12;
  const opus_int32 prevGain_Q10[2]{((psPLC->prevGain_Q16[0]) >> (6)), ((psPLC->prevGain_Q16[1]) >> (6))};
  std::array<opus_int32, silk_max_ltp_buffer_length> sLTP_Q14;
  if (psDec->first_frame_after_reset) {
    zero_n_items(psPLC->prevLPC_Q12, static_cast<std::size_t>(16));
  }
  if (psDec->lossCnt == 0 && psDec->prevSignalType == 2) {
    const auto next = static_cast<std::size_t>(psPLC->pitch_history_index);
    const std::array<opus_uint16, 3> previous_pitch{psPLC->pitch_history[next], psPLC->pitch_history[(next + 1) & 3],
                                                    psPLC->pitch_history[(next + 2) & 3]};
    const int history_pitch = stable_pitch_average(previous_pitch);
    const int current_pitch = rounded_rshift(psPLC->pitchL_Q8, 8);
    const int pitch_delta = std::abs(history_pitch - current_pitch);
    if (history_pitch > 0 && pitch_delta * 4 >= current_pitch && pitch_delta <= current_pitch) {
      psPLC->pitchL_Q8 = static_cast<opus_int32>(history_pitch << 8);
    }
  }
  opus_int32 energy1;
  opus_int32 energy2;
  int shift1;
  int shift2;
  silk_PLC_energy(&energy1, &shift1, &energy2, &shift2, {psDec->exc_low, static_cast<std::size_t>(psDec->subfr_length * psDec->nb_subfr)},
                  {psDec->exc_high, static_cast<std::size_t>(psDec->subfr_length * psDec->nb_subfr)}, prevGain_Q10, psDec->subfr_length, psDec->nb_subfr);
  const bool fade_collapsed_unvoiced =
      psDec->lossCnt == 0 && psDec->prevSignalType != 2 && (energy2 >> shift1) <= ((energy1 >> shift2) >> 4);
  const opus_int32 conceal_gain_step_Q16 = fade_collapsed_unvoiced ? (1 << 11) / static_cast<int>(psDec->frame_length) : 0;
  const int rand_subframes = ((energy1) >> (shift2)) < ((energy2) >> (shift1)) ? psPLC->nb_subfr - 1 : psPLC->nb_subfr;
  const int rand_offset = std::max(0, rand_subframes * psPLC->subfr_length - 128);
  opus_int16 rand_scale_Q14 = psPLC->randScale_Q14;
  const opus_int32 harm_Gain_Q15 = psDec->lossCnt == 0 ? 31948 : 28672;
  opus_int32 rand_Gain_Q15 = psDec->prevSignalType == 2 ? psDec->lossCnt == 0 ? 31130 : 26214 : psDec->lossCnt == 0 ? 32440
                                                                                                                    : 29491;
  silk_bwexpander(psPLC->prevLPC_Q12, static_cast<std::size_t>(psDec->LPC_order), fixed_q<16>(0.99));
  if (psDec->lossCnt == 0) {
    rand_scale_Q14 = 1 << 14;
    if (psDec->prevSignalType == 2) {
      rand_scale_Q14 -= psPLC->LTPCoef_Q14;
      rand_scale_Q14 = std::max(static_cast<opus_int16>(3277), rand_scale_Q14);
      rand_scale_Q14 = static_cast<opus_int16>(silk_mul_i16_shift<14>(rand_scale_Q14, psPLC->prevLTP_scale_Q14));
    } else {
      const opus_int32 invGain_Q30 = silk_LPC_inverse_pred_gain_c(psPLC->prevLPC_Q12, psDec->LPC_order);
      const opus_int32 down_scale_Q30 = wrap_shift_left(std::clamp(invGain_Q30, ((static_cast<opus_int32>(1) << 30) >> (8)), ((static_cast<opus_int32>(1) << 30) >> (3))), 3);
      rand_Gain_Q15 = silk_mul_wb(down_scale_Q30, rand_Gain_Q15) >> 14;
    }
  }
  opus_int32 rand_seed = psPLC->rand_seed;
  const opus_int32 max_pitch_Q8 = wrap_shift_left(18 * psDec->fs_kHz, 8);
  int lag = rounded_rshift(psPLC->pitchL_Q8, 8);
  int sLTP_buf_idx = psDec->ltp_mem_length;
  const bool has_harmonic = psPLC->LTPCoef_Q14 != 0;
  if (has_harmonic) {
    std::array<opus_int16, silk_max_ltp_mem_length> sLTP;
    silk_rewhiten_ltp_history(sLTP_Q14.data() + psDec->ltp_mem_length, sLTP.data() + psDec->ltp_mem_length, psDec->outBuf + psDec->ltp_mem_length, A_Q12, lag, psDec->LPC_order,
                              std::min(silk_INVERSE32_varQ(psPLC->prevGain_Q16[1], 46), std::numeric_limits<opus_int32>::max() >> 1));
  }
  for (int k = 0; k < psDec->nb_subfr; k++) {
    for (int i = 0; i < psDec->subfr_length; i++) {
      const opus_int32 LTP_pred_Q12 = 2 + (has_harmonic ? silk_mul_wb(sLTP_Q14[sLTP_buf_idx - lag], psPLC->LTPCoef_Q14) : 0);
      rand_seed = silk_next_rand_seed(rand_seed);
      const int idx = ((rand_seed) >> (25)) & (128 - 1);
      sLTP_Q14[sLTP_buf_idx++] = wrap_shift_left(silk_mla_wb(LTP_pred_Q12, silk_read_excitation(psDec->exc_low[rand_offset + idx], psDec->exc_high[rand_offset + idx]), rand_scale_Q14), 2);
    }
    psPLC->LTPCoef_Q14 = silk_mul_i16_shift<15>(harm_Gain_Q15, psPLC->LTPCoef_Q14);
    rand_scale_Q14 = silk_mul_i16_shift<15>(rand_scale_Q14, rand_Gain_Q15);
    psPLC->pitchL_Q8 = std::min(silk_mla_wb(psPLC->pitchL_Q8, psPLC->pitchL_Q8, 655), max_pitch_Q8);
    lag = rounded_rshift(psPLC->pitchL_Q8, 8);
  }
  silk_lpc_synth_q14<false>(&sLTP_Q14[psDec->ltp_mem_length], psDec->sLPC_Q14_buf, A_Q12, psDec->LPC_order, frame.data(), psDec->frame_length, prevGain_Q10[1],
                            conceal_gain_step_Q16);
  psPLC->rand_seed = rand_seed;
  psPLC->randScale_Q14 = rand_scale_Q14;
  std::fill_n(psDecCtrl->pitchL, static_cast<std::size_t>(4), lag);
}

static void silk_PLC_glue_frames(silk_decoder_state* psDec, std::span<opus_int16> frame) {
  const auto length = static_cast<int>(frame.size());
  auto* psPLC = &psDec->sPLC;
  if (psDec->lossCnt) {
    silk_sum_sqr_shift(&psPLC->conc_energy, &psPLC->conc_energy_shift, frame.data(), length);
    psPLC->last_frame_lost = 1;
  } else if (psPLC->last_frame_lost) {
    opus_int32 energy;
    int energy_shift;
    silk_sum_sqr_shift(&energy, &energy_shift, frame.data(), length);
    if (energy_shift > psPLC->conc_energy_shift) {
      psPLC->conc_energy = ((psPLC->conc_energy) >> (energy_shift - psPLC->conc_energy_shift));
    } else if (energy_shift < psPLC->conc_energy_shift) {
      energy = ((energy) >> (psPLC->conc_energy_shift - energy_shift));
    }
    if (energy > psPLC->conc_energy) {
      const opus_int32 LZ = silk_CLZ32(psPLC->conc_energy) - 1;
      psPLC->conc_energy = wrap_shift_left(psPLC->conc_energy, LZ);
      energy = ((energy) >> (std::max(24 - LZ, 0)));
      const opus_int32 frac_Q24 = psPLC->conc_energy / std::max(energy, 1);
      opus_int32 gain_Q16 = wrap_shift_left(silk_SQRT_APPROX(frac_Q24), 4);
      const opus_int32 slope_Q16 = wrap_shift_left(((static_cast<opus_int32>(1) << 16) - gain_Q16) / length, 2);
      for (int i = 0; i < length; i++) {
        frame[i] = silk_mul_wb(gain_Q16, frame[i]);
        gain_Q16 += slope_Q16;
        if (gain_Q16 > static_cast<opus_int32>(1) << 16) {
          break;
        }
      }
    }
    psPLC->last_frame_lost = 0;
  }
}

static void silk_reset_prediction_history(silk_decoder_state* psDec) noexcept {
  psDec->first_frame_after_reset = 1;
  psDec->lagPrev = 100;
  psDec->LastGainIndex = 10;
  psDec->prevSignalType = 0;
  zero_object(psDec->outBuf);
  zero_object(psDec->sLPC_Q14_buf);
}

static void silk_reset_decoder(silk_decoder_state* psDec) {
  std::free(psDec->sCNG);
  *psDec = {};
  psDec->first_frame_after_reset = 1;
  psDec->prev_gain_Q16 = 65536;
  silk_PLC_Reset(psDec);
}

static void silk_decode_core(silk_decoder_state& state, silk_decoder_control& control, opus_int16 xq[], const opus_int16 pulses[((5 * 4) * 16)], const bool store_state) {
  opus_int16 sLTP[silk_max_ltp_mem_length];
  opus_int32 sLTP_Q15[silk_max_ltp_buffer_length], sLPC_Q14[silk_max_subfr_length + 16];
  constexpr const auto& offsets = silk_Quantization_Offsets_Q10;
  static_assert(((offsets[0][0] | offsets[0][1] | offsets[1][0] | offsets[1][1]) & 3) == 0);
  const opus_int32 offset_Q8 = offsets[state.indices.signalType >> 1][state.indices.quantOffsetType] >> 2;
  const bool NLSF_interpolation_flag = state.indices.NLSFInterpCoef_Q2 < 1 << 2;
  auto rand_seed = static_cast<opus_int32>(state.indices.Seed);
  auto previous_gain_Q16 = state.prev_gain_Q16;
  const auto decode_excitation = [&](int index) noexcept {
    rand_seed = silk_next_rand_seed(rand_seed);
    const auto pulse = pulses[index];
    auto compact = wrap_shift_left(pulse, 8);
    if (compact > 0) {
      compact -= 20;
    } else if (compact < 0) {
      compact += 20;
    }
    compact += offset_Q8;
    if (rand_seed < 0) {
      compact = -compact;
    }
    if (store_state) {
      state.exc_low[index] = static_cast<opus_uint16>(compact);
      state.exc_high[index] = static_cast<opus_int8>(compact >> 16);
    }
    rand_seed = wrap_add(rand_seed, pulse);
    return wrap_shift_left(compact, 6);
  };
  std::memcpy(sLPC_Q14, state.sLPC_Q14_buf, static_cast<std::size_t>(16 * sizeof(opus_int32)));
  int sLTP_buf_idx = state.ltp_mem_length;
  for (int k = 0; k < state.nb_subfr; ++k) {
    const int subframe_offset = k * state.subfr_length;
    const auto* A_Q12 = control.PredCoef_Q12[static_cast<std::size_t>(k >> 1)];
    auto* B_Q14 = control.LTPCoef_Q14 + k * 5;
    int signalType = state.indices.signalType;
    const opus_int32 Gain_Q10 = ((control.Gains_Q16[k]) >> (6));
    opus_int32 gain_adj_Q16 = opus_int32{1} << 16;
    if (control.Gains_Q16[k] != previous_gain_Q16) {
      gain_adj_Q16 = silk_DIV32_varQ(previous_gain_Q16, control.Gains_Q16[k], 16);
      scale_q16_buffer(sLPC_Q14, 16, gain_adj_Q16);
    }
    previous_gain_Q16 = control.Gains_Q16[k];
    if (state.lossCnt && state.prevSignalType == 2 && state.indices.signalType != 2 && k < 4 / 2) {
      zero_n_items(B_Q14, 5);
      B_Q14[5 / 2] = 1 << 12;
      signalType = 2;
      control.pitchL[k] = state.lagPrev;
    }
    if (signalType == 2) {
      const int lag = control.pitchL[k];
      if (k == 0 || (k == 2 && NLSF_interpolation_flag)) {
        auto inv_gain_Q31 = silk_INVERSE32_varQ(control.Gains_Q16[k], 47);
        auto* filtered_end = sLTP + state.ltp_mem_length;
        const auto* input_end = state.outBuf + state.ltp_mem_length;
        if (k == 2) {
          const int current_length = 2 * state.subfr_length;
          const int history_length = lag + state.LPC_order + 5 / 2 - current_length;
          input_end = xq + current_length;
          if (history_length > 0) {
            copy_n_items(state.outBuf + state.ltp_mem_length - history_length, static_cast<std::size_t>(history_length), filtered_end - current_length - history_length);
            copy_n_items(xq, static_cast<std::size_t>(current_length), filtered_end - current_length);
            input_end = filtered_end;
          }
        } else {
          inv_gain_Q31 = wrap_shift_left(silk_mul_wb(inv_gain_Q31, control.LTP_scale_Q14), 2);
        }
        silk_rewhiten_ltp_history(sLTP_Q15 + sLTP_buf_idx, filtered_end, input_end, A_Q12, lag, state.LPC_order, inv_gain_Q31);
      } else if (gain_adj_Q16 != opus_int32{1} << 16) {
        scale_q16_buffer(sLTP_Q15 + sLTP_buf_idx - lag - 5 / 2, lag + 5 / 2, gain_adj_Q16);
      }
      auto* pred_lag_ptr = &sLTP_Q15[sLTP_buf_idx - lag + 5 / 2];
      const auto store_ltp_residual = [&](int i, opus_int32 LTP_pred_Q13) noexcept {
        const auto residual = wrap_add(decode_excitation(subframe_offset + i), wrap_shift_left(LTP_pred_Q13, 1));
        sLTP_Q15[sLTP_buf_idx++] = wrap_shift_left(residual, 1);
        sLPC_Q14[16 + i] = residual;
      };
      int i = 0;
#if defined(OPUSCPP_HAS_SIMD)
      if (lag >= 10) {
        for (; i + 8 <= state.subfr_length; i += 8) {
          std::array<opus_int32, 8> predictions;
          opuscpp_simd::ltp_prediction_5tap8(pred_lag_ptr, B_Q14, predictions.data());
          for (int lane = 0; lane < 8; ++lane)
            store_ltp_residual(i + lane, predictions[lane]);
          pred_lag_ptr += 8;
        }
      }
#endif
      for (; i < state.subfr_length; ++i)
        store_ltp_residual(i, silk_ltp_prediction_5tap(pred_lag_ptr++, B_Q14));
    } else {
      for (int i = 0; i < state.subfr_length; ++i) {
        sLPC_Q14[16 + i] = decode_excitation(subframe_offset + i);
      }
    }
    silk_decode_lpc_subframe_q14(sLPC_Q14, xq + subframe_offset, state.subfr_length, A_Q12, Gain_Q10, state.LPC_order == 16);
    if (k + 1 < state.nb_subfr) {
      std::memcpy(sLPC_Q14, &sLPC_Q14[state.subfr_length], static_cast<std::size_t>(16 * sizeof(opus_int32)));
    } else if (store_state) {
      std::memcpy(state.sLPC_Q14_buf, &sLPC_Q14[state.subfr_length], static_cast<std::size_t>(16 * sizeof(opus_int32)));
    }
  }
  if (store_state)
    state.prev_gain_Q16 = previous_gain_Q16;
}

static void silk_LTP_dequant(opus_int16 B_Q14[4 * 5], const opus_uint8 cbk_index[4], const int periodicity_index, const int nb_subfr) {
  const opus_int8* const cbk_ptr_Q7 = silk_LTP_codebook(periodicity_index).vq_q7.data();
  for (int j = 0; j < nb_subfr; j++) {
    for (int k = 0; k < 5; k++) {
      B_Q14[j * 5 + k] = wrap_shift_left(cbk_ptr_Q7[cbk_index[j] * 5 + k], 7);
    }
  }
}

static void silk_decode_parameters(silk_decoder_state& state, silk_decoder_control& control, int condCoding) {
  opus_int16 pNLSF_Q15[16];
  silk_gains_dequant(control.Gains_Q16, state.indices.GainsIndices, &state.LastGainIndex, condCoding == 2, state.nb_subfr);
  silk_NLSF_decode(pNLSF_Q15, state.indices.NLSFIndices, state.psNLSF_CB);
  if (state.first_frame_after_reset == 1) {
    state.indices.NLSFInterpCoef_Q2 = 4;
  }
  silk_NLSF2A_pair(control.PredCoef_Q12, pNLSF_Q15, state.prevNLSF_Q15, state.indices.NLSFInterpCoef_Q2,
                   state.indices.NLSFInterpCoef_Q2 < 4, state.LPC_order, state.lossCnt != 0);
  std::memcpy(state.prevNLSF_Q15, pNLSF_Q15, static_cast<std::size_t>(state.LPC_order * sizeof(opus_int16)));
  if (state.indices.signalType == 2) {
    silk_decode_pitch(state.indices.lagIndex, state.indices.contourIndex, control.pitchL, state.fs_kHz, state.nb_subfr);
    silk_LTP_dequant(control.LTPCoef_Q14, state.indices.LTPIndex, state.indices.PERIndex, state.nb_subfr);
    control.LTP_scale_Q14 = silk_LTPScales_table_Q14[state.indices.LTP_scaleIndex];
  } else {
    zero_n_items(control.pitchL, static_cast<std::size_t>(state.nb_subfr));
    control.LTP_scale_Q14 = 0;
  }
}

template <bool Encode, typename Field>
static inline void silk_process_icdf8(ec_ctx* coder, Field& field, const unsigned char* icdf) {
  if constexpr (Encode)
    ec_enc_icdf(coder, field, icdf, 8);
  else
    field = static_cast<Field>(ec_dec_icdf(coder, icdf, 8));
}

template <bool Encode, typename Field>
static inline void silk_process_split_icdf8(ec_ctx* coder, Field& field, int divisor, const unsigned char* high_icdf, const unsigned char* low_icdf) {
  int high = Encode ? field / divisor : 0;
  int low = Encode ? field % divisor : 0;
  silk_process_icdf8<Encode>(coder, high, high_icdf);
  silk_process_icdf8<Encode>(coder, low, low_icdf);
  if constexpr (!Encode)
    field = static_cast<Field>(high * divisor + low);
}

template <bool Encode, typename Flag>
static void silk_stereo_process_side_info(ec_ctx* coder, std::conditional_t<Encode, const silk_stereo_pred_indices, silk_stereo_pred_indices>& ix, bool side_coded, Flag& mid_only) {
  int joint_index = Encode ? 5 * ix[0][2] + ix[1][2] : 0;
  silk_process_icdf8<Encode>(coder, joint_index, silk_stereo_pred_joint_iCDF.data());
  for (int channel = 0; channel < 2; ++channel) {
    if constexpr (!Encode) {
      ix[channel][2] = static_cast<opus_int8>(channel == 0 ? joint_index / 5 : joint_index % 5);
    }
    silk_process_icdf8<Encode>(coder, ix[channel][0], silk_uniform3_iCDF.data());
    silk_process_icdf8<Encode>(coder, ix[channel][1], silk_uniform5_iCDF.data());
  }
  if (!side_coded) {
    silk_process_icdf8<Encode>(coder, mid_only, silk_stereo_only_code_mid_iCDF.data());
  }
}

template <bool Encode, typename Signal>
static void silk_process_index_body(ec_ctx* coder, std::conditional_t<Encode, const SideInfoIndices, SideInfoIndices>& indices, bool vad,
                                    int condCoding, int frame_subframes, int fs_kHz, const silk_NLSF_CB_struct* codebook,
                                    opus_int16& previous_lag, Signal& previous_signal) {
  opus_int16 ec_ix[16];
  const int nb_subfr = std::min(static_cast<int>(frame_subframes), 4);
  int type_offset = Encode ? 2 * indices.signalType + indices.quantOffsetType - 2 * vad : 0;
  silk_process_icdf8<Encode>(coder, type_offset, vad ? silk_type_offset_VAD_iCDF.data() : silk_type_offset_no_VAD_iCDF.data());
  if constexpr (!Encode) {
    indices.signalType = static_cast<opus_uint8>((type_offset + 2 * vad) >> 1);
    indices.quantOffsetType = static_cast<opus_uint8>((type_offset + 2 * vad) & 1);
  }
  if (condCoding == 2)
    silk_process_icdf8<Encode>(coder, indices.GainsIndices[0], silk_delta_gain_iCDF.data());
  else
    silk_process_split_icdf8<Encode>(coder, indices.GainsIndices[0], 8, silk_gain_iCDF[indices.signalType].data(), silk_uniform8_iCDF.data());
  for (int i = 1; i < nb_subfr; ++i)
    silk_process_icdf8<Encode>(coder, indices.GainsIndices[i], silk_delta_gain_iCDF.data());
  silk_process_icdf8<Encode>(coder, indices.NLSFIndices[0], silk_nlsf_cb1_icdf(codebook, indices.signalType));
  silk_NLSF_unpack<true, false>(ec_ix, nullptr, codebook, indices.NLSFIndices[0]);
  for (int i = 0; i < codebook->order; ++i) {
    const int value = Encode ? indices.NLSFIndices[i + 1] + 4 : 0;
    int base = std::clamp(value, 0, 8);
    silk_process_icdf8<Encode>(coder, base, &codebook->ec_iCDF[ec_ix[i]]);
    int extension = Encode ? std::abs(value - base) : 0;
    if (base == 0 || base == 8)
      silk_process_icdf8<Encode>(coder, extension, silk_NLSF_EXT_iCDF.data());
    if constexpr (!Encode)
      indices.NLSFIndices[i + 1] = static_cast<opus_int8>((base == 0 ? -extension : base + extension) - 4);
  }
  if (frame_subframes == 4)
    silk_process_icdf8<Encode>(coder, indices.NLSFInterpCoef_Q2, silk_NLSF_interpolation_factor_iCDF.data());
  else if constexpr (!Encode)
    indices.NLSFInterpCoef_Q2 = 4;
  if (indices.signalType == 2) {
    int delta = 0;
    if (condCoding == 2 && previous_signal == 2) {
      delta = Encode ? indices.lagIndex - previous_lag + 9 : 0;
      delta = delta < 1 || delta > 20 ? 0 : delta;
      silk_process_icdf8<Encode>(coder, delta, silk_pitch_delta_iCDF.data());
    }
    if (delta == 0)
      silk_process_split_icdf8<Encode>(coder, indices.lagIndex, fs_kHz >> 1, silk_pitch_lag_iCDF.data(), silk_pitch_lag_low_bits_icdf(fs_kHz));
    else if constexpr (!Encode)
      indices.lagIndex = static_cast<opus_int16>(previous_lag + delta - 9);
    previous_lag = indices.lagIndex;
    silk_process_icdf8<Encode>(coder, indices.contourIndex, silk_pitch_contour_icdf(fs_kHz, frame_subframes).data());
    silk_process_icdf8<Encode>(coder, indices.PERIndex, silk_LTP_per_index_iCDF.data());
    for (int k = 0; k < nb_subfr; ++k)
      silk_process_icdf8<Encode>(coder, indices.LTPIndex[k], silk_LTP_codebook(indices.PERIndex).gain_icdf.data());
    if (condCoding == 0)
      silk_process_icdf8<Encode>(coder, indices.LTP_scaleIndex, silk_LTPscale_iCDF.data());
    else if constexpr (!Encode)
      indices.LTP_scaleIndex = 0;
  }
  previous_signal = indices.signalType;
  silk_process_icdf8<Encode>(coder, indices.Seed, silk_uniform4_iCDF.data());
}

template <typename Sum>
static auto silk_combine_pulses(std::span<Sum> combined, std::span<const opus_uint8> input, int max_pulses) noexcept -> bool {
  for (std::size_t index = 0; index < combined.size(); ++index) {
    const auto sum = input[2 * index] + input[2 * index + 1];
    if (sum > max_pulses) {
      return true;
    }
    combined[index] = static_cast<Sum>(sum);
  }
  return false;
}

struct silk_shell_tree {
  std::array<opus_uint8, 8> pairs;
  std::array<opus_uint8, 4> quads;
  std::array<opus_uint8, 2> octets;
};

template <bool Encode, std::size_t Count, typename Magnitude>
  requires(Count == 2 || Count == 4 || Count == 8 || Count == 16)
static void silk_shell_code_tree(ec_ctx* coder, Magnitude* magnitudes, const silk_shell_tree* tree, int offset, int total_pulses) {
  if (total_pulses == 0) {
    if constexpr (!Encode)
      std::fill_n(magnitudes + offset, Count, Magnitude{0});
    return;
  }
  int left = 0;
  if constexpr (Encode)
    left = Count == 16  ? tree->octets[0]
           : Count == 8 ? tree->quads[offset / 4]
           : Count == 4 ? tree->pairs[offset / 2]
                        : magnitudes[offset];
  const auto* table = Count == 2   ? silk_shell_code_table0.data()
                      : Count == 4 ? silk_shell_code_table1.data()
                      : Count == 8 ? silk_shell_code_table2.data()
                                   : silk_shell_code_table3.data();
  silk_process_icdf8<Encode>(coder, left, table + silk_shell_code_table_offsets[static_cast<std::size_t>(total_pulses)]);
  if constexpr (Count > 2) {
    silk_shell_code_tree<Encode, Count / 2>(coder, magnitudes, tree, offset, left);
    silk_shell_code_tree<Encode, Count / 2>(coder, magnitudes, tree, offset + Count / 2, total_pulses - left);
  } else if constexpr (!Encode) {
    magnitudes[offset] = static_cast<Magnitude>(left);
    magnitudes[offset + 1] = static_cast<Magnitude>(total_pulses - left);
  }
}

template <bool Encode, typename Magnitude>
static void silk_process_pulse_magnitudes(ec_ctx* coder, Magnitude* magnitudes, const silk_shell_tree* trees, std::span<const opus_int8> pulses,
                                          int* pulse_sums, int block_count, int signal_type, int rate_level) {
  silk_process_icdf8<Encode>(coder, rate_level, silk_rate_levels_iCDF[signal_type >> 1].data());
  const auto* block_icdf = silk_pulses_per_block_iCDF[rate_level].data();
  for (int block_index = 0; block_index < block_count; ++block_index) {
    const auto* count_icdf = block_icdf;
    int shift = 0;
    int symbol = 0;
    do {
      if constexpr (Encode)
        symbol = shift < (pulse_sums[block_index] >> 5) ? 17 : pulse_sums[block_index] & 0x1F;
      silk_process_icdf8<Encode>(coder, symbol, count_icdf);
      count_icdf = silk_pulses_per_block_iCDF[9].data() + (++shift == 10);
    } while (symbol == 17);
    if constexpr (!Encode)
      pulse_sums[block_index] = symbol | ((shift - 1) << 5);
  }
  for (int block_index = 0; block_index < block_count; ++block_index)
    silk_shell_code_tree<Encode, 16>(coder, magnitudes + block_index * 16, Encode ? trees + block_index : nullptr, 0, pulse_sums[block_index] & 0x1F);
  for (int block_index = 0; block_index < block_count; ++block_index) {
    const int block_shift = pulse_sums[block_index] >> 5;
    for (int index = block_index * 16; block_shift > 0 && index < block_index * 16 + 16; ++index) {
      int magnitude = Encode ? (index < static_cast<int>(pulses.size()) ? std::abs(static_cast<int>(pulses[index])) : 0) : magnitudes[index];
      for (int shift = block_shift - 1; shift >= 0; --shift) {
        if constexpr (Encode)
          ec_enc_binary_icdf8(coder, (magnitude >> shift) & 1, silk_lsb_iCDF[0]);
        else
          magnitude = wrap_shift_left(magnitude, 1) + ec_dec_binary_icdf8(coder, silk_lsb_iCDF[0]);
      }
      if constexpr (!Encode)
        magnitudes[index] = static_cast<Magnitude>(magnitude);
    }
  }
}

static void silk_process_pulses(ec_ctx* coder, std::span<const opus_int8> pulses, int signal_type, int quant_offset_type, int zero_padding_blocks) {
  const auto frame_length = static_cast<int>(pulses.size());
  const int block_count = (frame_length + 15) >> 4;
  std::array<int, silk_max_frame_length / 16> pulse_sums;
  std::array<opus_uint8, silk_max_frame_length> magnitudes;
  std::array<silk_shell_tree, silk_max_frame_length / 16> shell_trees;
  for (int index = 0; index < frame_length; ++index)
    magnitudes[index] = static_cast<opus_uint8>(std::abs(static_cast<int>(pulses[index])));
  std::fill(magnitudes.begin() + frame_length, magnitudes.begin() + block_count * 16, opus_uint8{0});
  for (int block_index = block_count - 1; block_index >= 0; --block_index) {
    auto& tree = shell_trees[block_index];
    auto block_magnitudes = std::span<opus_uint8, 16>{magnitudes.data() + block_index * 16, 16};
    int shift = 0;
    while (silk_combine_pulses<opus_uint8>(tree.pairs, block_magnitudes, silk_max_pulses_table[0]) ||
           silk_combine_pulses<opus_uint8>(tree.quads, tree.pairs, silk_max_pulses_table[1]) ||
           silk_combine_pulses<opus_uint8>(tree.octets, tree.quads, silk_max_pulses_table[2]) ||
           silk_combine_pulses(std::span<int>{pulse_sums.data() + block_index, 1}, tree.octets, silk_max_pulses_table[3])) {
      ++shift;
      for (auto& magnitude : block_magnitudes)
        magnitude >>= 1;
    }
    pulse_sums[block_index] |= shift << 5;
    if (pulse_sums[block_index] == 0 && zero_padding_blocks > 0) {
      pulse_sums[block_index] = 1 << 5;
      --zero_padding_blocks;
    }
  }
  int rate_level = 0;
  auto minimum_bits = opus_int32_max;
  for (int candidate = 0; candidate < 9; ++candidate) {
    const auto* bit_cost = silk_pulses_per_block_BITS_Q5[candidate].data();
    auto bits = static_cast<opus_int32>(silk_rate_levels_BITS_Q5[signal_type >> 1][candidate]);
    for (int block_index = 0; block_index < block_count && bits < minimum_bits; ++block_index)
      bits += bit_cost[std::min(pulse_sums[block_index], 17)];
    if (bits < minimum_bits) {
      minimum_bits = bits;
      rate_level = candidate;
    }
  }
  silk_process_pulse_magnitudes<true>(coder, magnitudes.data(), shell_trees.data(), pulses, pulse_sums.data(), block_count, signal_type, rate_level);
  const auto sums = std::span<const int>{pulse_sums.data(), static_cast<std::size_t>(block_count)};
  silk_process_signs<true>(coder, pulses, signal_type, quant_offset_type, sums);
}

static void
silk_decode_symbols(silk_symbol_state* psDec, ec_dec* psRangeDec, int FrameIndex, int decode_LBRR, int condCoding,
                    std::span<opus_int16> pulses, bool reconstruct_signs) {
  silk_process_index_body<false>(psRangeDec, psDec->indices, decode_LBRR || psDec->VAD_flags[FrameIndex], condCoding, psDec->nb_subfr,
                                 psDec->fs_kHz, psDec->psNLSF_CB, psDec->ec_prevLagIndex, psDec->ec_prevSignalType);
  const int signal_type = psDec->indices.signalType;
  const int quant_offset_type = psDec->indices.quantOffsetType;
  const int block_count = (psDec->frame_length + 15) >> 4;
  std::array<int, silk_max_frame_length / 16> pulse_sums;
  auto sums = std::span{pulse_sums}.first(static_cast<std::size_t>(block_count));
  silk_process_pulse_magnitudes<false>(psRangeDec, pulses.data(), nullptr, {}, sums.data(), block_count, signal_type, 0);
  silk_process_signs<false>(psRangeDec, pulses, signal_type, quant_offset_type, sums, reconstruct_signs);
}

static void silk_decode_frame(silk_decoder_state* psDec, ec_dec* psRangeDec, opus_int16 pOut[], int lostFlag, int condCoding) {
  const std::span<opus_int16> frame{pOut, static_cast<std::size_t>(psDec->frame_length)};
  silk_decoder_control psDecCtrl;
  if (lostFlag == 0 || (lostFlag == 2 && ((psDec->LBRR_flags >> psDec->nFramesDecoded) & 1))) {
    std::array<opus_int16, silk_max_frame_length> pulse_storage;
    silk_decode_symbols(psDec, psRangeDec, psDec->nFramesDecoded, lostFlag, condCoding, pulse_storage, true);
    silk_decode_parameters(*psDec, psDecCtrl, condCoding);
    silk_decode_core(*psDec, psDecCtrl, pOut, pulse_storage.data(), true);
    silk_PLC_update(psDec, &psDecCtrl);
    psDec->lossCnt = 0;
    psDec->first_frame_after_reset = 0;
  } else {
    silk_PLC_conceal(psDec, &psDecCtrl, frame);
    psDec->lossCnt++;
  }
  const int move_length = psDec->ltp_mem_length - psDec->frame_length;
  std::memmove(psDec->outBuf, &psDec->outBuf[psDec->frame_length], static_cast<std::size_t>(move_length * sizeof(opus_int16)));
  std::ranges::copy(frame, psDec->outBuf + move_length);
  silk_CNG(psDec, &psDecCtrl, frame.data(), psDec->frame_length);
  silk_PLC_glue_frames(psDec, frame);
  psDec->lagPrev = psDecCtrl.pitchL[psDec->nb_subfr - 1];
}

static void silk_decoder_set_fs(silk_decoder_state* psDec, int fs_kHz, opus_int32 fs_API_Hz, bool InitializeResampler = true) {
  psDec->subfr_length = 5 * fs_kHz;
  psDec->frame_length = psDec->nb_subfr * psDec->subfr_length;
  if (psDec->fs_kHz != fs_kHz) {
    if (InitializeResampler) {
      silk_resampler_init(&psDec->resampler_state, fs_kHz * 1000, fs_API_Hz, 0);
    }
    psDec->ltp_mem_length = 20 * fs_kHz;
    psDec->psNLSF_CB = silk_nlsf_codebook_for_fs(fs_kHz);
    psDec->LPC_order = psDec->psNLSF_CB->order;
    silk_reset_prediction_history(psDec);
    psDec->fs_kHz = fs_kHz;
    silk_CNG_Reset(psDec);
    silk_PLC_Reset(psDec);
  }
}

[[nodiscard]] static auto silk_ensure_decoder_channel(silk_decoder_state*& channel, bool reset = false) noexcept -> silk_decoder_state* {
  auto* state = channel;
  if (state == nullptr) {
    state = static_cast<silk_decoder_state*>(std::malloc(sizeof(silk_decoder_state)));
    if (state == nullptr) {
      return nullptr;
    }
    state->sCNG = nullptr;
  } else if (!reset) {
    return state;
  }
  silk_reset_decoder(state);
  channel = state;
  return state;
}

static void silk_release_decoder_channel(silk_decoder_state*& channel) noexcept {
  if (channel != nullptr) {
    std::free(channel->sCNG);
    std::free(channel);
    channel = nullptr;
  }
}

[[nodiscard]] constexpr auto silk_decoder_get_size() noexcept -> int {
  return static_cast<int>(sizeof(silk_decoder));
}

static void silk_ResetDecoder(silk_decoder* decoder) {
  if (decoder->channel_state != nullptr) {
    silk_reset_decoder(decoder->channel_state);
  }
  silk_release_decoder_channel(decoder->side_channel_state);
  zero_object(decoder->sStereo);
  decoder->prev_decode_only_middle = 0;
}

static void silk_resampler_private_up2_HQ(opus_int32* S, opus_int16* out, const opus_int16* in, opus_int32 len);
template <int MaxBatch = silk_max_resampler_batch_size>
static void silk_resampler_private_IIR_FIR(silk_resampler_state_struct* S, opus_int16 out[], const opus_int16 in[], opus_int32 inLen, opus_int32 batch);

template <typename Process>
static void silk_resampler_segments(silk_resampler_state_struct& S, const opus_int16* in, opus_int32 inLen, Process&& process) {
  const int nSamples = S.Fs_in_kHz - S.inputDelay;
  std::memcpy(S.delayBuf + S.inputDelay, in, static_cast<std::size_t>(nSamples * sizeof(opus_int16)));
  process(S.delayBuf, &in[nSamples]);
  std::memcpy(S.delayBuf, &in[inLen - S.inputDelay], static_cast<std::size_t>(S.inputDelay * sizeof(opus_int16)));
}

static void
silk_resample_decoder_3x(silk_resampler_state_struct& resampler, std::span<opus_int16, OPUS_FRAME_SIZE_20MS> resampled,
                         const opus_int16* input, int input_samples) {
  auto* delayed = resampled.data() + resampled.size() - input_samples;
  silk_resampler_segments(resampler, input, input_samples, [&](const opus_int16* head, const opus_int16* rest) {
    copy_n_items(head, static_cast<std::size_t>(resampler.Fs_in_kHz), delayed);
    copy_n_items(rest, static_cast<std::size_t>(input_samples - resampler.Fs_in_kHz), delayed + resampler.Fs_in_kHz);
    silk_resampler_private_IIR_FIR<silk_max_frame_length>(&resampler, resampled.data(), delayed, input_samples, input_samples);
  });
}

static void
silk_store_resampled(const opus_int16* input, opus_res* output, int samples, int api_channels, int channel, bool duplicate) {
  constexpr float scale = 1.f / 32768.f;
  if (duplicate) {
    for (int i = 0; i < samples; ++i) {
      const float sample = input[i] * scale;
      output[2 * i] = sample;
      output[2 * i + 1] = sample;
    }
  } else if (api_channels == 2) {
    for (int i = 0; i < samples; ++i) {
      output[channel + 2 * i] = input[i] * scale;
    }
  } else {
    for (int i = 0; i < samples; ++i) {
      output[i] = input[i] * scale;
    }
  }
}

static inline void silk_resample_and_store_channel(silk_decoder_state& state, std::span<opus_int16, OPUS_FRAME_SIZE_20MS> resampled, const opus_int16* input, int input_samples, opus_res* samplesOut, int output_samples, int api_channels, int channel, bool duplicate) {
  auto& resampler = state.resampler_state;
  if (resampler.resampler_function == 2 && resampler.Fs_in_kHz == 16 && resampler.Fs_out_kHz == 48 && resampler.invRatio_Q16 == 43691 &&
      (input_samples == silk_max_frame_length / 2 || input_samples == silk_max_frame_length) && output_samples == 3 * input_samples)
    silk_resample_decoder_3x(resampler, resampled, input, input_samples);
  else
    silk_resampler(&resampler, resampled.data(), input, input_samples);
  silk_store_resampled(resampled.data(), samplesOut, output_samples, api_channels, channel, duplicate);
}

int silk_Decode(silk_decoder* psDec, silk_DecControlStruct* decControl, int lostFlag, int newPacketFlag, ec_dec* psRangeDec, opus_res* samplesOut, opus_int32* nSamplesOut) {
  int decode_only_middle = 0;
  std::array<opus_int32, 2> MS_pred_Q13;
  for (int channel = 0; channel < 2; ++channel) {
    const bool side = channel == 1;
    if (side && decControl->nChannelsInternal != 2 && psDec->nChannelsInternal != 2 && decControl->nChannelsAPI != 2)
      break;
    auto*& slot = side ? psDec->side_channel_state : psDec->channel_state;
    const bool reset = side && decControl->nChannelsInternal > psDec->nChannelsInternal && decControl->nChannelsInternal == 2;
    if (silk_ensure_decoder_channel(slot, reset) == nullptr)
      return -1;
  }
  auto& mid = *psDec->channel_state;
  std::array<silk_decoder_state*, 2> channel_state{&mid, psDec->side_channel_state};
  for (int n = 0; newPacketFlag && n < decControl->nChannelsInternal; ++n)
    channel_state[n]->nFramesDecoded = 0;
  const int stereo_to_mono =
      decControl->nChannelsInternal == 1 && psDec->nChannelsInternal == 2 && (decControl->internalSampleRate == 1000 * mid.fs_kHz);
  const bool mono_to_stereo = decControl->nChannelsAPI == 2 && decControl->nChannelsInternal == 2 && psDec->nChannelsInternal == 1;
  if (mid.nFramesDecoded == 0 && decControl->nChannelsInternal > 0) {
    const int payload_ms = decControl->payloadSize_ms;
    const bool short_packet = payload_ms == 0 || payload_ms == 10;
    if (!short_packet && (payload_ms < 20 || payload_ms > 60 || payload_ms % 20 != 0)) {
      return -203;
    }
    const int frames_per_packet = short_packet ? 1 : payload_ms / 20;
    const int subframes = short_packet ? 2 : 4;
    const int fs_kHz_dec = (decControl->internalSampleRate >> 10) + 1;
    for (int n = 0; n < decControl->nChannelsInternal; ++n) {
      channel_state[n]->nFramesPerPacket = frames_per_packet;
      channel_state[n]->nb_subfr = subframes;
      if (fs_kHz_dec != 8 && fs_kHz_dec != 12 && fs_kHz_dec != 16) {
        return -200;
      }
      silk_decoder_set_fs(channel_state[n], fs_kHz_dec, decControl->API_sampleRate, !(n == 1 && mono_to_stereo));
    }
  }
  if (mono_to_stereo) {
    zero_object(psDec->sStereo.pred_prev_Q13);
    zero_object(psDec->sStereo.sSide);
    std::memcpy(&channel_state[1]->resampler_state, &mid.resampler_state, static_cast<std::size_t>(sizeof(silk_resampler_state_struct)));
  }
  psDec->nChannelsInternal = decControl->nChannelsInternal;
  if (decControl->API_sampleRate > static_cast<opus_int32>(48) * 1000 || decControl->API_sampleRate < 8000) {
    return -200;
  }
  if (lostFlag != 1 && mid.nFramesDecoded == 0) {
    for (int n = 0; n < decControl->nChannelsInternal; ++n) {
      for (int i = 0; i < channel_state[n]->nFramesPerPacket; ++i) {
        channel_state[n]->VAD_flags[i] = ec_dec_bit_logp(psRangeDec, 1);
      }
      channel_state[n]->LBRR_flags = ec_dec_bit_logp(psRangeDec, 1);
    }
    for (int n = 0; n < decControl->nChannelsInternal; ++n) {
      auto& state = *channel_state[n];
      if (state.LBRR_flags && state.nFramesPerPacket > 1)
        state.LBRR_flags = ec_dec_icdf(psRangeDec, state.nFramesPerPacket == 2 ? silk_LBRR_flags_2_iCDF.data() : silk_LBRR_flags_3_iCDF.data(), 8) + 1;
    }
    if (lostFlag == 0) {
      for (int i = 0; i < mid.nFramesPerPacket; ++i) {
        for (int n = 0; n < decControl->nChannelsInternal; ++n) {
          if ((channel_state[n]->LBRR_flags >> i) & 1) {
            std::array<opus_int16, ((5 * 4) * 16)> pulses;
            if (decControl->nChannelsInternal == 2 && n == 0) {
              silk_stereo_pred_indices ix;
              int mid_only;
              silk_stereo_process_side_info<false>(psRangeDec, ix, ((channel_state[1]->LBRR_flags >> i) & 1) != 0, mid_only);
            }
            const int condCoding = i > 0 && ((channel_state[n]->LBRR_flags >> (i - 1)) & 1) ? 2 : 0;
            silk_decode_symbols(channel_state[n], psRangeDec, i, 1, condCoding, pulses, false);
          }
        }
      }
    }
  }
  if (decControl->nChannelsInternal == 2) {
    if (lostFlag == 0 || (lostFlag == 2 && ((mid.LBRR_flags >> mid.nFramesDecoded) & 1))) {
      const bool side_coded = lostFlag == 0 ? channel_state[1]->VAD_flags[mid.nFramesDecoded] != 0 : ((channel_state[1]->LBRR_flags >> mid.nFramesDecoded) & 1) != 0;
      silk_stereo_pred_indices ix;
      silk_stereo_process_side_info<false>(psRangeDec, ix, side_coded, decode_only_middle);
      silk_stereo_dequant_pred(ix, MS_pred_Q13.data());
    } else {
      std::ranges::copy(psDec->sStereo.pred_prev_Q13, MS_pred_Q13.begin());
    }
    if (decode_only_middle == 0 && psDec->prev_decode_only_middle == 1)
      silk_reset_prediction_history(channel_state[1]);
  }
  std::array<opus_int16, celt_max_channels*(silk_max_frame_length + 2)> decoded_channel_storage;
  std::array<opus_int16*, 2> samplesOut1_tmp{decoded_channel_storage.data(), decoded_channel_storage.data() + mid.frame_length + 2};
  const int has_side = lostFlag == 0 ? !decode_only_middle
                                     : !psDec->prev_decode_only_middle || (decControl->nChannelsInternal == 2 && lostFlag == 2 &&
                                                                           ((channel_state[1]->LBRR_flags >> channel_state[1]->nFramesDecoded) & 1));
  const int FrameIndex = mid.nFramesDecoded;
  const opus_int32 nSamplesOutDec = mid.frame_length;
  for (int n = 0; n < decControl->nChannelsInternal; ++n) {
    if (n == 0 || has_side) {
      const int condCoding = FrameIndex <= 0                           ? 0
                             : lostFlag == 2                           ? ((channel_state[n]->LBRR_flags >> (FrameIndex - 1)) & 1) ? 2 : 0
                             : n > 0 && psDec->prev_decode_only_middle ? 1
                                                                       : 2;
      silk_decode_frame(channel_state[n], psRangeDec, &samplesOut1_tmp[n][2], lostFlag, condCoding);
    } else {
      std::memset(&samplesOut1_tmp[n][2], 0, static_cast<std::size_t>(nSamplesOutDec * sizeof(opus_int16)));
    }
    channel_state[n]->nFramesDecoded++;
    if (lostFlag == 1)
      channel_state[n]->LastGainIndex = 10;
  }
  silk_stereo_swap_history(psDec->sStereo.sMid, samplesOut1_tmp[0], nSamplesOutDec);
  if (decControl->nChannelsAPI == 2 && decControl->nChannelsInternal == 2) {
    silk_stereo_MS_to_LR(&psDec->sStereo, samplesOut1_tmp[0], samplesOut1_tmp[1], MS_pred_Q13.data(), mid.fs_kHz, nSamplesOutDec);
  }
  *nSamplesOut = static_cast<opus_int32>((nSamplesOutDec * decControl->API_sampleRate) / (mid.fs_kHz * 1000));
  std::array<opus_int16, OPUS_FRAME_SIZE_20MS> samplesOut2_tmp;
  const int resampled_channels = decControl->nChannelsAPI == 2 && stereo_to_mono
                                     ? 2
                                     : std::min(decControl->nChannelsAPI, decControl->nChannelsInternal);
  const bool duplicate = decControl->nChannelsAPI == 2 && decControl->nChannelsInternal == 1 && !stereo_to_mono;
  for (int n = 0; n < resampled_channels; ++n) {
    const int input_channel = n < decControl->nChannelsInternal ? n : 0;
    silk_resample_and_store_channel(*channel_state[n], samplesOut2_tmp, &samplesOut1_tmp[input_channel][1], nSamplesOutDec, samplesOut,
                                    *nSamplesOut, decControl->nChannelsAPI, n, duplicate);
  }
  if (lostFlag != 1)
    psDec->prev_decode_only_middle = decode_only_middle;
  return 0;
}

static void silk_bwexpander_FLP(std::span<float> ar, const float chirp) {
  float cfac = chirp;
  for (auto index = std::size_t{}; index < ar.size(); ++index) {
    ar[index] *= cfac;
    cfac *= chirp;
  }
}

struct silk_nsq_preparation {
  std::array<opus_int16, 2 * 16> prediction;
  std::array<opus_int16, 4 * 5> ltp;
  std::array<opus_int16, 4 * 24> shaping;
  std::array<opus_int32, 4> low_frequency;
  std::array<int, 4> tilt, harmonic;
  int ltp_scale;
};

[[nodiscard]] static auto silk_squared_error(const opus_int16* target, const opus_int16* pcm, int samples) noexcept -> opus_int64 {
  opus_int64 error = 0;
  for (int i = 0; i < samples; ++i) {
    const opus_int64 difference = target[i] - pcm[i];
    error += difference * difference;
  }
  return error;
}

class silk_decoder_replay {
public:
  template <int History, int Lpc>
    requires(History >= silk_max_ltp_mem_length && Lpc >= 16)
  silk_decoder_replay(const silk_encoder_state& encoder, const silk_encoder_control_FLP& encoder_control,
                      const silk_nsq_storage<History, Lpc>& history, const SideInfoIndices& indices,
                      const silk_nsq_preparation& prepared,
                      const opus_int32 gains_Q16[4]) noexcept {
    initial_.prev_gain_Q16 = history.prev_gain_Q16;
    initial_.indices = indices;
    initial_.ltp_mem_length = static_cast<opus_uint16>(encoder.ltp_mem_length);
    initial_.frame_length = static_cast<opus_uint16>(encoder.frame_length);
    initial_.subfr_length = static_cast<opus_uint8>(encoder.subfr_length);
    initial_.nb_subfr = static_cast<opus_uint8>(encoder.nb_subfr);
    initial_.LPC_order = static_cast<opus_uint8>(encoder.predictLPCOrder);
    std::copy_n(history.xq, encoder.ltp_mem_length, initial_.outBuf);
    std::copy_n(history.sLPC_Q14, 16, initial_.sLPC_Q14_buf);
    std::copy_n(gains_Q16, encoder.nb_subfr, control_.Gains_Q16);
    std::copy_n(prepared.prediction.data() + 16, 16, control_.PredCoef_Q12[1]);
    std::copy_n(indices.NLSFInterpCoef_Q2 == 4 ? prepared.prediction.data() + 16 : prepared.prediction.data(), 16,
                control_.PredCoef_Q12[0]);
    std::copy(prepared.ltp.begin(), prepared.ltp.end(), control_.LTPCoef_Q14);
    std::copy_n(encoder_control.pitchL, encoder.nb_subfr, control_.pitchL);
    control_.LTP_scale_Q14 = prepared.ltp_scale;
  }

  [[nodiscard]] auto reconstruction_error(std::span<const opus_int8> pulses,
                                          std::span<const opus_int16> target) noexcept -> opus_int64 {
    std::copy_n(pulses.data(), initial_.frame_length, widened_pulses_.data());
    silk_decode_core(initial_, control_, decoded_.data(), widened_pulses_.data(), false);
    return silk_squared_error(target.data(), decoded_.data(), initial_.frame_length);
  }

private:
  silk_decoder_state initial_{};
  silk_decoder_control control_{};
  std::array<opus_int16, silk_max_frame_length> widened_pulses_, decoded_;
};

struct silk_pitch_analysis_result {
  std::array<int, 4> lags{};
  float correlation{};
  opus_int16 lag_index{};
  opus_uint8 contour_index{};
  bool voiced{};
};

[[nodiscard]] constexpr auto silk_sqrt_reference(float x) noexcept -> float {
  return static_cast<float>(std::sqrt(static_cast<double>(x)));
}

[[nodiscard]] constexpr auto silk_pow_reference(float base, float exponent) noexcept -> float {
  return static_cast<float>(std::pow(static_cast<double>(base), static_cast<double>(exponent)));
}

[[nodiscard]] constexpr auto silk_sigmoid(float x) noexcept -> float {
  return static_cast<float>(1.0 / (1.0 + std::exp(static_cast<double>(-x))));
}

static auto silk_float2short_array(opus_int16* out, const float* in, opus_int32 length) noexcept -> void {
  for (opus_int32 i = 0; i < length; ++i) {
    out[i] = saturate_int16_from_int32(float2int(in[i]));
  }
}

[[nodiscard]] constexpr auto silk_log2(double x) noexcept -> float {
  return static_cast<float>(3.32192809488736 * std::log10(x));
}

[[nodiscard]] constexpr auto silk_encoder_get_size(int channels) noexcept -> int {
  return static_cast<int>(align(sizeof(silk_encoder)) + static_cast<std::size_t>(channels) * sizeof(silk_encoder_state_FLP));
}

static void silk_gains_quant(opus_int8 ind[4], opus_int32 gain_Q16[4], opus_int8* prev_ind, const int conditional, const int nb_subfr, unsigned empty_subframes, const int signal_type) {
  std::array<int, 4> target{};
  for (int k = 0; k < nb_subfr; k++)
    target[k] = static_cast<int>((2251LL * static_cast<opus_int16>(silk_lin2log(gain_Q16[k]) - 2090)) >> 16);
  const auto quantize = [&](const std::array<int, 4>& goal, opus_int8* out, opus_int32* gains, opus_int8* prev) {
    for (int k = 0; k < nb_subfr; k++) {
      out[k] = static_cast<opus_int8>(goal[k]);
      if (out[k] < *prev) {
        out[k]++;
      }
      out[k] = static_cast<opus_int8>(std::clamp<int>(out[k], 0, 64 - 1));
      if (k == 0 && conditional == 0) {
        out[k] = static_cast<opus_int8>(std::max<int>(out[k], *prev - 4));
      } else {
        out[k] = out[k] - *prev;
        int double_step_size_threshold = 2 * 36 - 64 + *prev;
        if (out[k] > double_step_size_threshold) {
          out[k] = double_step_size_threshold + ((out[k] - double_step_size_threshold + 1) >> (1));
        }
        out[k] = static_cast<opus_int8>(std::clamp<int>(out[k], -4, 36));
        out[k] -= -4;
      }
      silk_gains_dequant(gains + k, out + k, prev, k == 0 ? conditional : 1, 1);
    }
  };
  const opus_int8 start_ind = *prev_ind;
  quantize(target, ind, gain_Q16, prev_ind);
  if (empty_subframes == 0)
    return;
  const auto& offsets = silk_Quantization_Offsets_Q10[signal_type >> 1];
  const opus_int32 min_offset_Q14 = (std::min(offsets[0], offsets[1]) >> 2) << 6;
  for (int k = 0; k < nb_subfr; k++)
    if (scale_and_saturate_q14<8>(min_offset_Q14, gain_Q16[k] >> 6) == 0)
      empty_subframes &= ~(1U << k);
  auto lowered = target;
  for (int k = nb_subfr - 2; k >= 0; --k)
    if ((empty_subframes >> k) & 1U)
      lowered[k] = std::min(lowered[k], (std::clamp(lowered[k + 1], 0, 64 - 1) - (2 * 36 - 64) + 1) >> 1);
  if (lowered == target)
    return;
  opus_int8 lowered_ind[4];
  opus_int32 lowered_gain[4];
  opus_int8 lowered_prev = start_ind;
  quantize(lowered, lowered_ind, lowered_gain, &lowered_prev);
  for (int k = 0; k < nb_subfr; k++)
    if (!((empty_subframes >> k) & 1U) && lowered_gain[k] != gain_Q16[k])
      return;
  std::copy_n(lowered_ind, nb_subfr, ind);
  std::copy_n(lowered_gain, nb_subfr, gain_Q16);
  *prev_ind = lowered_prev;
}

static opus_int32 silk_gains_ID(const opus_int8 ind[4], const int nb_subfr) {
  opus_int32 gainsID = 0;
  for (int k = 0; k < nb_subfr; k++) {
    gainsID = wrap_add(ind[k], wrap_shift_left(gainsID, 8));
  }
  return gainsID;
}

static void silk_LP_interpolate_filter_taps(std::span<opus_int32, 3> B_Q28, std::span<opus_int32, 2> A_Q28, const int ind, const opus_int32 fac_Q16) {
  const auto active = ind < 4 && fac_Q16 > 0;
  const auto upper_half = active && fac_Q16 >= 32768;
  const auto base = std::min(ind + upper_half, 4);
  const auto next = std::min(ind + 1, 4);
  const auto fraction = active ? static_cast<opus_int16>(fac_Q16 - (upper_half << 16)) : opus_int16{0};
  const auto interpolate = [=]<std::size_t Count>(std::span<opus_int32, Count> output, const auto& taps) {
    for (std::size_t index = 0; index < Count; ++index) {
      output[index] =
          static_cast<opus_int32>(taps[base][index] + (((taps[next][index] - taps[ind][index]) * static_cast<opus_int64>(fraction)) >> 16));
    }
  };
  interpolate(B_Q28, silk_Transition_LP_B_Q28);
  interpolate(A_Q28, silk_Transition_LP_A_Q28);
}

template <int Shift>
  requires(Shift > 0)
[[nodiscard]] static constexpr auto rounded_mul_i16_q16(opus_int32 lhs, opus_int32 rhs) noexcept -> opus_int32 {
  return rounded_rshift(
      static_cast<opus_int32>((static_cast<opus_int64>(lhs) * static_cast<opus_int64>(static_cast<opus_int16>(rhs))) >> 16), Shift);
}

struct silk_nsq_candidate_pair {
  opus_int32 q1_Q10, q2_Q10, dist1_Q20, dist2_Q20, rate1_Q20, rate2_Q20;
};

[[nodiscard]] static constexpr auto silk_signed_clamped_residual(opus_int32 residual_q10, opus_int32 seed) noexcept -> opus_int32 {
  return std::clamp(seed < 0 ? -residual_q10 : residual_q10, -(31 << 10), 30 << 10);
}

[[nodiscard]] constexpr auto silk_pack_harm_shape_gain(opus_int32 gain_q14) noexcept -> opus_int32 {
  return (gain_q14 >> 2) | wrap_shift_left(gain_q14 >> 1, 16);
}

[[nodiscard]] constexpr auto silk_square_i16(opus_int32 value) noexcept -> opus_int32 {
  return static_cast<opus_int32>(static_cast<opus_int16>(value)) * static_cast<opus_int32>(static_cast<opus_int16>(value));
}

struct silk_nsq_quant_level_pair {
  opus_int16 q1_Q10, q2_Q10;
};
[[nodiscard]] constexpr auto silk_nsq_first_level(int bin) noexcept -> int {
  const int sign = (bin > 0) - (bin < 0);
  return 1024 * bin - 80 * sign;
}

[[nodiscard]] constexpr auto silk_nsq_level_gap(int bin) noexcept -> int {
  return 1024 - 80 * (static_cast<unsigned>(bin + 1) < 2);
}

consteval bool silk_nsq_levels_match() {
  for (const auto& offsets : silk_Quantization_Offsets_Q10) {
    for (int offset : offsets) {
      for (int bin = -32; bin <= 29; ++bin) {
        const int reference_first = bin > 0     ? bin * 1024 - 80 + offset
                                    : bin == 0  ? offset
                                    : bin == -1 ? offset - 944
                                                : bin * 1024 + 80 + offset;
        const int reference_second = bin == -1 ? offset : reference_first + (bin == 0 ? 944 : 1024);
        const int first = silk_nsq_first_level(bin) + offset;
        const int second = first + silk_nsq_level_gap(bin);
        if (first != reference_first || second != reference_second ||
            static_cast<opus_int16>(first) != first || static_cast<opus_int16>(second) != second)
          return false;
      }
    }
  }
  return true;
}
static_assert(silk_nsq_levels_match());

inline constexpr auto silk_nsq_quant_levels = [] consteval {
  std::array<silk_nsq_quant_level_pair, 62> levels{};
  for (int bin = -32; bin <= 29; ++bin) {
    const int first = silk_nsq_first_level(bin);
    levels[bin + 32] = {static_cast<opus_int16>(first), static_cast<opus_int16>(first + silk_nsq_level_gap(bin))};
  }
  return levels;
}();
static_assert(sizeof(silk_nsq_quant_levels) == 248);

[[nodiscard]] static inline auto silk_quantize_candidate_pair(bool fixed, opus_int32 residual_q10, int Lambda_Q10, int offset_Q10,
                                                              int fixed_pulse = 0) noexcept -> silk_nsq_candidate_pair {
  if (fixed) {
    const auto q_Q10 = silk_nsq_first_level(fixed_pulse) + offset_Q10;
    return {q_Q10, q_Q10, 0, 0, 0, 0};
  }
  const opus_int32 q1_Q10 = residual_q10 - offset_Q10;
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
  const auto& level = silk_nsq_quant_levels[q1_Q0 + 32];
  const auto first = level.q1_Q10 + offset_Q10;
  const auto second = level.q2_Q10 + offset_Q10;
  const auto lambda_i16 = static_cast<opus_int32>(static_cast<opus_int16>(Lambda_Q10));
  return {first, second, silk_square_i16(residual_q10 - first), silk_square_i16(residual_q10 - second),
          std::abs(first) * lambda_i16, std::abs(second) * lambda_i16};
}

[[nodiscard]] static auto silk_nsq_shaping_integer(float value) noexcept -> opus_int32 {
  if (value >= 0x1p31f)
    return opus_int32_max;
  if (value <= -0x1p31f)
    return opus_int32_min;
  return static_cast<opus_int32>(value);
}

template <int lanes>
static auto silk_nsq_noise_shape_feedback(const opus_int32* diff, opus_int32* state, const opus_int16* coefficients, int order, opus_int16 warping) noexcept {
  const auto warp = [warping](opus_int32 delta) noexcept -> opus_int32 {
    if constexpr (lanes == 1)
      return silk_mul_wb(delta, warping);
    const auto low = static_cast<opus_int32>(static_cast<opus_uint16>(delta));
    return (delta >> 16) * warping + ((low * warping) >> 16);
  };
  opus_int32 odd[lanes], even[lanes], out = order >> 1;
  for (int lane = 0; lane < lanes; ++lane) {
    const auto old = state[lane];
    even[lane] = wrap_add(diff[lane], warp(old));
    odd[lane] = wrap_add(old, warp(wrap_subtract(state[lanes + lane], even[lane])));
    state[lane] = even[lane];
  }
  if constexpr (lanes == 1)
    out = silk_mla_wb(out, even[0], coefficients[0]);
  for (int index = 2; index < order; index += 2) {
    for (int lane = 0; lane < lanes; ++lane) {
      even[lane] = wrap_add(state[(index - 1) * lanes + lane], warp(wrap_subtract(state[index * lanes + lane], odd[lane])));
      state[(index - 1) * lanes + lane] = odd[lane];
    }
    if constexpr (lanes == 1)
      out = silk_mla_wb(out, odd[0], coefficients[index - 1]);
    for (int lane = 0; lane < lanes; ++lane) {
      odd[lane] = wrap_add(state[index * lanes + lane], warp(wrap_subtract(state[(index + 1) * lanes + lane], even[lane])));
      state[index * lanes + lane] = even[lane];
    }
    if constexpr (lanes == 1)
      out = silk_mla_wb(out, even[0], coefficients[index]);
  }
  for (int lane = 0; lane < lanes; ++lane)
    state[(order - 1) * lanes + lane] = odd[lane];
  if constexpr (lanes == 1)
    return wrap_shift_left(silk_mla_wb(out, odd[0], coefficients[order - 1]), 1);
}

#if defined(OPUSCPP_SIMD_AVX2) && defined(__GNUC__) && !defined(__FMA__) && !defined(__FAST_MATH__) && FLT_EVAL_METHOD == 0
[[nodiscard]] static inline auto silk_nsq_shaping_integer4(__m128 value) noexcept -> std::array<opus_int32, 4> {
  const auto high = _mm_set1_ps(0x1.fffffep30f);
  const auto clamped = _mm_min_ps(_mm_max_ps(value, _mm_set1_ps(-0x1p31f)), high);
  const auto above = _mm_srli_epi32(_mm_castps_si128(_mm_cmpgt_ps(value, high)), 1);
  std::array<opus_int32, 4> result;
  _mm_storeu_si128(reinterpret_cast<__m128i*>(result.data()), _mm_or_si128(_mm_cvttps_epi32(clamped), above));
  return result;
}

// Same per-lane operations, parenthesization, accumulation order and load/store order as the scalar form below;
// odd, carried and the accumulator stay __m128 values for the whole loop.
static auto silk_nsq_noise_shape_float(const opus_int32* diff, float* state, const float* coefficients, int order, float warping) noexcept {
  const auto warp = _mm_set1_ps(warping);
  const auto warp_squared = _mm_set1_ps(warping * warping);
  const auto old = _mm_loadu_ps(state);
  auto carried = _mm_loadu_ps(state + 4);
  auto even = _mm_add_ps(_mm_cvtepi32_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(diff))), _mm_mul_ps(warp, old));
  _mm_storeu_ps(state, even);
  auto odd = _mm_add_ps(old, _mm_mul_ps(warp, _mm_sub_ps(carried, even)));
  auto out = _mm_mul_ps(even, _mm_set1_ps(coefficients[0]));
  for (int index = 2; index < order; index += 2) {
    even = carried;
    const auto current = _mm_loadu_ps(state + index * 4);
    const auto difference = _mm_sub_ps(current, odd);
    carried = _mm_loadu_ps(state + (index + 1) * 4);
    const auto ahead = _mm_add_ps(current, _mm_mul_ps(warp, _mm_sub_ps(carried, even)));
    even = _mm_add_ps(even, _mm_mul_ps(warp, difference));
    _mm_storeu_ps(state + (index - 1) * 4, odd);
    out = _mm_add_ps(out, _mm_mul_ps(odd, _mm_set1_ps(coefficients[index - 1])));
    odd = _mm_sub_ps(ahead, _mm_mul_ps(warp_squared, difference));
    _mm_storeu_ps(state + index * 4, even);
    out = _mm_add_ps(out, _mm_mul_ps(even, _mm_set1_ps(coefficients[index])));
  }
  _mm_storeu_ps(state + (order - 1) * 4, odd);
  out = _mm_add_ps(out, _mm_mul_ps(odd, _mm_set1_ps(coefficients[order - 1])));
  return silk_nsq_shaping_integer4(_mm_mul_ps(_mm_set1_ps(2.f), out));
}
#elif defined(OPUSCPP_SIMD_NEON) && defined(__clang__) && !defined(__FAST_MATH__) && FLT_EVAL_METHOD == 0
// Statement-for-statement copy of the scalar form below on float32x4_t operators, so Clang's -ffp-contract mode fuses
// exactly the same multiply/add pairs; vcvtq_s32_f32 saturates and truncates like silk_nsq_shaping_integer.
static auto silk_nsq_noise_shape_float(const opus_int32* diff, float* state, const float* coefficients, int order, float warping) noexcept {
  const auto warping_squared = warping * warping;
  const auto old = vld1q_f32(state);
  auto carried = vld1q_f32(state + 4);
  auto even = vcvtq_f32_s32(vld1q_s32(diff)) + warping * old;
  vst1q_f32(state, even);
  auto odd = old + warping * (carried - even);
  auto out = even * coefficients[0];
  for (int index = 2; index < order; index += 2) {
    even = carried;
    const auto current = vld1q_f32(state + index * 4);
    const auto difference = current - odd;
    carried = vld1q_f32(state + (index + 1) * 4);
    const auto ahead = current + warping * (carried - even);
    even += warping * difference;
    vst1q_f32(state + (index - 1) * 4, odd);
    out += odd * coefficients[index - 1];
    odd = ahead - warping_squared * difference;
    vst1q_f32(state + index * 4, even);
    out += even * coefficients[index];
  }
  vst1q_f32(state + (order - 1) * 4, odd);
  out += odd * coefficients[order - 1];
  std::array<opus_int32, 4> result;
  const auto value = 2.f * out;
  const auto high = vdupq_n_f32(0x1.fffffep30f);
  const auto clamped = vminq_f32(vmaxq_f32(value, vdupq_n_f32(-0x1p31f)), high);
  const auto above = vshrq_n_u32(vcgtq_f32(value, high), 1);
  vst1q_s32(result.data(), vreinterpretq_s32_u32(vorrq_u32(vreinterpretq_u32_s32(vcvtq_s32_f32(clamped)), above)));
  return result;
}
#else
static auto silk_nsq_noise_shape_float(const opus_int32* diff, float* state, const float* coefficients, int order, float warping) noexcept {
  float even[4], odd[4], out[4], ahead[4], difference[4], carried[4];
  const auto warping_squared = warping * warping;
  for (int lane = 0; lane < 4; ++lane) {
    const auto old = state[lane];
    carried[lane] = state[4 + lane];
    even[lane] = static_cast<float>(diff[lane]) + warping * old;
    state[lane] = even[lane];
    odd[lane] = old + warping * (carried[lane] - even[lane]);
    out[lane] = even[lane] * coefficients[0];
  }
  for (int index = 2; index < order; index += 2) {
    for (int lane = 0; lane < 4; ++lane) {
      even[lane] = carried[lane];
      difference[lane] = state[index * 4 + lane] - odd[lane];
      carried[lane] = state[(index + 1) * 4 + lane];
      ahead[lane] = state[index * 4 + lane] + warping * (carried[lane] - even[lane]);
      even[lane] += warping * difference[lane];
      state[(index - 1) * 4 + lane] = odd[lane];
      out[lane] += odd[lane] * coefficients[index - 1];
    }
    for (int lane = 0; lane < 4; ++lane) {
      odd[lane] = ahead[lane] - warping_squared * difference[lane];
      state[index * 4 + lane] = even[lane];
      out[lane] += even[lane] * coefficients[index];
    }
  }
  std::array<opus_int32, 4> result;
  for (int lane = 0; lane < 4; ++lane) {
    state[(order - 1) * 4 + lane] = odd[lane];
    out[lane] += odd[lane] * coefficients[order - 1];
    result[lane] = silk_nsq_shaping_integer(2.f * out[lane]);
  }
  return result;
}
#endif

[[nodiscard]] static auto silk_harmonic_shaping(const opus_int32* shp_lag_ptr, opus_int32 HarmShapeFIRPacked_Q14) noexcept -> opus_int32 {
  const auto outer = silk_mul_wb(saturating_add_int32(shp_lag_ptr[0], shp_lag_ptr[-2]), HarmShapeFIRPacked_Q14);
  return saturating_add_int32(outer, silk_mul_wb(shp_lag_ptr[-1], HarmShapeFIRPacked_Q14 >> 16));
}

struct silk_nsq_sample_state {
  opus_int32 xq_Q14, LF_AR_Q14, Diff_Q14, sLTP_shp_Q14, LPC_exc_Q14;
};

[[nodiscard]] static auto silk_nsq_build_sample(opus_int32 q_Q10, opus_int32 seed, opus_int32 LTP_pred_Q14, opus_int32 LPC_pred_Q14, opus_int32 x_Q10, opus_int32 n_AR_Q14, opus_int32 n_LF_Q14) noexcept -> silk_nsq_sample_state {
  auto exc_Q14 = wrap_shift_left(q_Q10, 4);
  if (seed < 0)
    exc_Q14 = -exc_Q14;
  const auto LPC_exc_Q14 = wrap_add(exc_Q14, LTP_pred_Q14), xq_Q14 = wrap_add(LPC_exc_Q14, LPC_pred_Q14),
             Diff_Q14 = wrap_subtract(xq_Q14, wrap_shift_left(x_Q10, 4));
  return {xq_Q14, static_cast<opus_int32>(Diff_Q14 - n_AR_Q14), Diff_Q14,
          saturating_subtract_int32(static_cast<opus_int32>(Diff_Q14 - n_AR_Q14), n_LF_Q14), LPC_exc_Q14};
}

struct silk_nsq_lpc_taps {
  alignas(16) opus_int16 coefficient[16];
};

static void silk_nsq_make_lpc_taps(silk_nsq_lpc_taps& taps, const opus_int16* a_Q12, const int order) noexcept {
  for (int m = 0; m < 16; ++m)
    taps.coefficient[m] = m > 0 && 16 - m < order ? a_Q12[16 - m] : opus_int16{0};
}

[[nodiscard]] static auto silk_nsq_lpc_prediction(const opus_int16* high, const opus_uint16* low, const silk_nsq_lpc_taps& taps) noexcept -> opus_int32 {
#if defined(OPUSCPP_HAS_SIMD)
  return opuscpp_simd::lpc16(high, low, taps.coefficient);
#else
  opus_uint32 sum = 0;
  for (int m = 0; m < 16; ++m) {
    const auto c = taps.coefficient[m];
    const auto floor_term = static_cast<opus_int16>(static_cast<opus_uint16>((static_cast<opus_uint32>(low[m]) * static_cast<opus_uint16>(c)) >> 16) - (low[m] & static_cast<opus_uint16>(c >> 15)));
    sum += static_cast<opus_uint32>(static_cast<opus_int32>(high[m]) * c + floor_term);
  }
  return std::bit_cast<opus_int32>(sum);
#endif
}

struct NSQ_del_dec_struct {
  alignas(16) std::array<opus_int16, 104> lpc_high;
  std::array<opus_uint16, 104> lpc_low;
  opus_int32 RandState[40]{};
  opus_int8 pulses_Q0[40];
  opus_int32 Xq_Q14[40], Pred_Q15[40], Shape_Q14[40];
  opus_int32 sAR2_Q14[24], LF_AR_Q14, Diff_Q14, Seed, SeedInit, RD_Q10;

  [[nodiscard]] auto lpc_sample(int index) const noexcept -> opus_int32 {
    const auto high = static_cast<opus_uint32>(lpc_high[index + 1]) << 16;
    return std::bit_cast<opus_int32>(high | lpc_low[index + 1]);
  }

  void set_lpc_sample(int index, opus_int32 sample) noexcept {
    lpc_high[index + 1] = static_cast<opus_int16>(std::bit_cast<opus_uint32>(sample) >> 16);
    lpc_low[index + 1] = static_cast<opus_uint16>(sample);
  }

  void copy_lpc_history(const NSQ_del_dec_struct& source, int first) noexcept {
    std::memcpy(lpc_high.data() + 1, source.lpc_high.data() + first + 1, 16 * sizeof(opus_int16));
    std::memcpy(lpc_low.data() + 1, source.lpc_low.data() + first + 1, 16 * sizeof(opus_uint16));
  }
};

struct silk_nsq_block {
  silk_nsq_state* NSQ;
  const opus_int32* x_Q10;
  opus_int8* pulses;
  opus_int16* xq;
  opus_int32* sLTP_Q15;
  const opus_int16 *a_Q12, *b_Q14, *AR_Q13;
  opus_int32 harm, lf_shp, gain_Q10;
  int length, signalType, lag, tilt, lambda_Q10, offset_Q10, order, ar_order;
  bool fixed;
};

static void silk_nsq_plain_block(const silk_nsq_block& b) {
  auto* NSQ = b.NSQ;
  const auto tilt_i16 = static_cast<opus_int16>(b.tilt);
  const auto lf_i16 = static_cast<opus_int16>(b.lf_shp);
  const auto lf_high = static_cast<opus_int64>(b.lf_shp) >> 16;
  auto* shp_lag_ptr = &NSQ->sLTP_shp_Q14[NSQ->sLTP_shp_buf_idx - b.lag + 3 / 2];
  auto* pred_lag_ptr = &b.sLTP_Q15[NSQ->sLTP_buf_idx - b.lag + 5 / 2];
  auto* psLPC_Q14 = &NSQ->sLPC_Q14[16 - 1];
  for (int i = 0; i < b.length; i++) {
    NSQ->rand_seed = silk_next_rand_seed(NSQ->rand_seed);
    const opus_int32 LPC_pred_Q10 = silk_lpc_prediction_q10(psLPC_Q14 + 1, b.a_Q12, b.order);
    opus_int32 LTP_pred_Q13 = 0;
    if (b.signalType == 2)
      LTP_pred_Q13 = silk_ltp_prediction_5tap(pred_lag_ptr++, b.b_Q14);
    opus_int32 n_AR_Q12 = silk_nsq_noise_shape_feedback<1>(&NSQ->sDiff_shp_Q14, NSQ->sAR2_Q14, b.AR_Q13, b.ar_order, 0);
    n_AR_Q12 = static_cast<opus_int32>(n_AR_Q12 + ((NSQ->sLF_AR_shp_Q14 * static_cast<opus_int64>(tilt_i16)) >> 16));
    opus_int32 n_LF_Q12 = static_cast<opus_int32>((NSQ->sLTP_shp_Q14[NSQ->sLTP_shp_buf_idx - 1] * static_cast<opus_int64>(lf_i16)) >> 16);
    n_LF_Q12 = static_cast<opus_int32>(n_LF_Q12 + ((NSQ->sLF_AR_shp_Q14 * lf_high) >> 16));
    opus_int32 tmp1 = wrap_subtract(wrap_shift_left(LPC_pred_Q10, 2), n_AR_Q12);
    tmp1 = wrap_subtract(tmp1, n_LF_Q12);
    if (b.lag > 0) {
      const opus_int32 n_LTP_Q13 = saturating_left_shift<1>(silk_harmonic_shaping(shp_lag_ptr++, b.harm));
      tmp1 = rounded_rshift(saturating_add_int32(LTP_pred_Q13 - n_LTP_Q13, wrap_shift_left(tmp1, 1)), 3);
    } else {
      tmp1 = rounded_rshift(tmp1, 2);
    }
    const opus_int32 r_Q10 = silk_signed_clamped_residual(b.x_Q10[i] - tmp1, NSQ->rand_seed);
    const auto c = silk_quantize_candidate_pair(b.fixed, r_Q10, b.lambda_Q10, b.offset_Q10, b.fixed ? b.pulses[i] : 0);
    const auto second = c.dist2_Q20 + c.rate2_Q20 < c.dist1_Q20 + c.rate1_Q20;
    const auto q_Q10 = second ? c.q2_Q10 : c.q1_Q10;
    const auto s = silk_nsq_build_sample(q_Q10, NSQ->rand_seed, saturating_left_shift<1>(LTP_pred_Q13), saturating_left_shift<4>(LPC_pred_Q10),
                                         b.x_Q10[i], saturating_left_shift<2>(n_AR_Q12), saturating_left_shift<2>(n_LF_Q12));
    b.pulses[i] = delayed_pulse_from_q10(q_Q10);
    b.xq[i] = scale_and_saturate_q14<8>(s.xq_Q14, b.gain_Q10);
    *++psLPC_Q14 = s.xq_Q14;
    NSQ->sDiff_shp_Q14 = s.Diff_Q14;
    NSQ->sLF_AR_shp_Q14 = s.LF_AR_Q14;
    NSQ->sLTP_shp_Q14[NSQ->sLTP_shp_buf_idx++] = s.sLTP_shp_Q14;
    b.sLTP_Q15[NSQ->sLTP_buf_idx++] = wrap_shift_left(s.LPC_exc_Q14, 1);
    NSQ->rand_seed = wrap_add(NSQ->rand_seed, b.pulses[i]);
  }
  std::memcpy(NSQ->sLPC_Q14, &NSQ->sLPC_Q14[b.length], 16 * sizeof(opus_int32));
}

enum class silk_nsq_role : unsigned char {
  ordinary,
  cap_retry,
  fixed,
  terminal_redundancy
};

// Only ARM64 Clang benefits from a separate four-state floating instantiation. Elsewhere the block stays a single
// ordinary function that reads b.fixed in place; caching it in a register made the AVX2 search slower.
#if defined(OPUSCPP_SIMD_NEON) && defined(__clang__)
#define OPUSCPP_SILK_NSQ_FLOATING_SPECIALIZATION
#endif

#if defined(OPUSCPP_SILK_NSQ_FLOATING_SPECIALIZATION)
template <bool floating = false>
#endif
#if defined(OPUSCPP_HAS_SIMD) && (defined(__GNUC__) || defined(__clang__))
[[gnu::noinline]]
#endif
static void silk_nsq_del_dec_block(const silk_nsq_block& b, NSQ_del_dec_struct* psDelDec, int state_count, opus_int32* delayedGain_Q10, silk_nsq_role role,
                                   int subfr, int warping_Q16, int* smpl_buf_idx, int decisionDelay, bool float_environment = false) {
#if defined(OPUSCPP_SILK_NSQ_FLOATING_SPECIALIZATION)
  const int N = floating ? 4 : state_count;
  const bool fixed = !floating && b.fixed;
#else
  constexpr bool floating = false;
  const int N = state_count;
  const bool& fixed = b.fixed;
#endif
  const bool keep_ar = floating || role != silk_nsq_role::terminal_redundancy;
  auto* NSQ = b.NSQ;
  const int ar_order = b.ar_order;
  const bool use_float = (floating || float_environment) && std::any_of(b.AR_Q13, b.AR_Q13 + ar_order, [](opus_int16 c) {
                           return c != 0;
                         });
  const bool advance_only = (floating || (keep_ar && N == 4 && float_environment)) && !use_float;
  const auto warping = static_cast<opus_int16>(warping_Q16);
  union {
    float float_ar[24 * 4];
    opus_int32 integer_ar[24 * 4];
  };
  float float_coefficients[24];
  float float_warping = 0.f;
  if (use_float) {
    float_warping = warping * (1.f / 65536.f);
    for (int index = 0; index < ar_order; ++index) {
      float_coefficients[index] = b.AR_Q13[index] * (1.f / 65536.f);
      for (int state = 0; state < 4; ++state)
        float_ar[index * 4 + state] = static_cast<float>(psDelDec[state].sAR2_Q14[index]);
    }
  } else if (advance_only) {
    for (int index = 0; index < ar_order; ++index)
      for (int state = 0; state < 4; ++state)
        integer_ar[index * 4 + state] = psDelDec[state].sAR2_Q14[index];
  }
  silk_nsq_lpc_taps lpc_taps;
  opus_int32 newest_xq[4];
  silk_nsq_make_lpc_taps(lpc_taps, b.a_Q12, b.order);
  for (int k = 0; k < N; ++k) {
    auto& dd = psDelDec[k];
    dd.lpc_high[0] = 0;
    dd.lpc_low[0] = 0;
    newest_xq[k] = dd.lpc_sample(15);
  }
  opus_int32 selected_levels[4], selected_costs[4], lpc_predictions[4], ar_feedback[4], lf_feedback[4], alternate_levels[4], alternate_costs[4];
  const auto tilt_i16 = static_cast<opus_int16>(b.tilt);
  const auto lf_i16 = static_cast<opus_int16>(b.lf_shp);
  const auto lf_high = static_cast<opus_int64>(b.lf_shp) >> 16;
  auto* shp_lag_ptr = &NSQ->sLTP_shp_Q14[NSQ->sLTP_shp_buf_idx - b.lag + 3 / 2];
  auto* pred_lag_ptr = &b.sLTP_Q15[NSQ->sLTP_buf_idx - b.lag + 5 / 2];
  for (int i = 0; i < b.length; i++) {
    const auto input_Q10 = b.x_Q10[i];
    opus_int32 LTP_pred_Q14 = 0, n_LTP_Q14 = 0;
    if (b.signalType == 2)
      LTP_pred_Q14 = wrap_shift_left(silk_ltp_prediction_5tap(pred_lag_ptr++, b.b_Q14), 1);
    if (b.lag > 0) {
      n_LTP_Q14 = b.harm == 0 ? LTP_pred_Q14
                              : saturating_subtract_int32(LTP_pred_Q14, saturating_left_shift<2>(silk_harmonic_shaping(shp_lag_ptr, b.harm)));
      ++shp_lag_ptr;
    }
    std::array<opus_int32, 4> n_AR_lane;
    if (use_float) {
      const opus_int32 differences[4]{psDelDec[0].Diff_Q14, psDelDec[1].Diff_Q14, psDelDec[2].Diff_Q14, psDelDec[3].Diff_Q14};
      n_AR_lane = silk_nsq_noise_shape_float(differences, float_ar, float_coefficients, ar_order, float_warping);
    } else if (advance_only) {
      const opus_int32 differences[4]{psDelDec[0].Diff_Q14, psDelDec[1].Diff_Q14, psDelDec[2].Diff_Q14, psDelDec[3].Diff_Q14};
      silk_nsq_noise_shape_feedback<4>(differences, integer_ar, nullptr, ar_order, warping);
    }
    for (int k = 0; k < N; k++) {
      auto* psDD = &psDelDec[k];
      psDD->Seed = silk_next_rand_seed(psDD->Seed);
      opus_int32 LPC_pred_Q14;
      LPC_pred_Q14 = saturating_left_shift<4>(
          wrap_add(wrap_add(b.order >> 1, silk_mul_wb(newest_xq[k], b.a_Q12[0])), silk_nsq_lpc_prediction(psDD->lpc_high.data() + i, psDD->lpc_low.data() + i, lpc_taps)));
      opus_int32 n_AR_Q14 = use_float                  ? n_AR_lane[k]
                            : !keep_ar || advance_only ? (ar_order >> 1) << 1
                                                       : silk_nsq_noise_shape_feedback<1>(&psDD->Diff_Q14, psDD->sAR2_Q14, b.AR_Q13, ar_order, warping);
      n_AR_Q14 = static_cast<opus_int32>(n_AR_Q14 + ((psDD->LF_AR_Q14 * static_cast<opus_int64>(tilt_i16)) >> 16));
      n_AR_Q14 = wrap_shift_left(n_AR_Q14, 2);
      opus_int32 n_LF_Q14 = static_cast<opus_int32>((psDD->Shape_Q14[*smpl_buf_idx] * static_cast<opus_int64>(lf_i16)) >> 16);
      n_LF_Q14 = static_cast<opus_int32>(n_LF_Q14 + ((psDD->LF_AR_Q14 * lf_high) >> 16));
      n_LF_Q14 = wrap_shift_left(n_LF_Q14, 2);
      opus_int32 tmp1 = saturating_add_int32(n_AR_Q14, n_LF_Q14);
      tmp1 = saturating_subtract_int32(wrap_add(n_LTP_Q14, LPC_pred_Q14), tmp1);
      tmp1 = rounded_rshift(tmp1, 4);
      lpc_predictions[k] = LPC_pred_Q14;
      ar_feedback[k] = n_AR_Q14;
      lf_feedback[k] = n_LF_Q14;
      alternate_levels[k] = silk_signed_clamped_residual(input_Q10 - tmp1, psDD->Seed);
      alternate_costs[k] = psDD->RD_Q10;
    }
#if defined(OPUSCPP_HAS_SIMD)
    if (N != 4 || fixed ||
        !opuscpp_simd::nsq::select_four(selected_levels, selected_costs, alternate_levels, alternate_costs,
                                        b.lambda_Q10, b.offset_Q10, role == silk_nsq_role::cap_retry))
#endif
      for (int k = 0; k < N; ++k) {
        const auto c = silk_quantize_candidate_pair(fixed, alternate_levels[k], b.lambda_Q10, b.offset_Q10,
                                                    fixed ? b.pulses[i + (subfr > 0 ? decisionDelay : 0)] : 0);
        const auto full_cost0_Q20 = c.rate1_Q20 + c.dist1_Q20;
        const auto full_cost1_Q20 = c.rate2_Q20 + c.dist2_Q20;
        const auto candidate0 = full_cost0_Q20 >> 10;
        const auto candidate1 = full_cost1_Q20 >> 10;
        bool first_is_q0 = candidate0 < candidate1;
        if (role == silk_nsq_role::cap_retry && full_cost0_Q20 == full_cost1_Q20) {
          const auto target_Q14 = wrap_shift_left(input_Q10, 4);
          const auto prediction_Q14 = wrap_add(LTP_pred_Q14, lpc_predictions[k]);
          const auto error = [&](opus_int32 q_Q10) {
            const auto excitation_Q14 = wrap_shift_left(q_Q10, 4);
            const auto sample_Q14 = wrap_add(prediction_Q14, psDelDec[k].Seed < 0 ? -excitation_Q14 : excitation_Q14);
            const auto sample_bits = static_cast<opus_uint32>(sample_Q14);
            const auto target_bits = static_cast<opus_uint32>(target_Q14);
            return sample_Q14 < target_Q14 ? target_bits - sample_bits : sample_bits - target_bits;
          };
          first_is_q0 = error(c.q1_Q10) < error(c.q2_Q10);
        }
        const auto swap_mask = -static_cast<opus_int32>(first_is_q0);
        const auto level_delta = (c.q1_Q10 ^ c.q2_Q10) & swap_mask, cost_delta = (candidate0 ^ candidate1) & swap_mask;
        selected_levels[k] = c.q2_Q10 ^ level_delta;
        selected_costs[k] = alternate_costs[k] + (candidate1 ^ cost_delta);
        alternate_levels[k] = c.q1_Q10 ^ level_delta;
        alternate_costs[k] += candidate0 ^ cost_delta;
      }
    *smpl_buf_idx = *smpl_buf_idx == 0 ? 39 : *smpl_buf_idx - 1;
    const int delayed_slot = *smpl_buf_idx + decisionDelay;
    const int last_smple_idx = delayed_slot < 0 ? delayed_slot % 40 : delayed_slot - 40 * (delayed_slot >= 40);
    opus_int32 RDmin_Q10 = selected_costs[0];
    int Winner_ind = 0;
    for (int k = 1; k < N; k++) {
      if (selected_costs[k] < RDmin_Q10) {
        RDmin_Q10 = selected_costs[k];
        Winner_ind = k;
      }
    }
    const opus_int32 Winner_rand_state = psDelDec[Winner_ind].RandState[last_smple_idx];
    opus_int32 RDmax_Q10 = opus_int32_min;
    RDmin_Q10 = opus_int32_max;
    int RDmax_ind = 0, RDmin_ind = 0;
    for (int k = 0; k < N; k++) {
      if (psDelDec[k].RandState[last_smple_idx] != Winner_rand_state) {
        selected_costs[k] += 0x7FFFFFFF >> 4;
        alternate_costs[k] += 0x7FFFFFFF >> 4;
      }
      if (selected_costs[k] > RDmax_Q10) {
        RDmax_Q10 = selected_costs[k];
        RDmax_ind = k;
      }
      if (alternate_costs[k] < RDmin_Q10) {
        RDmin_Q10 = alternate_costs[k];
        RDmin_ind = k;
      }
    }
    if (RDmin_Q10 < RDmax_Q10) {
      selected_levels[RDmax_ind] = alternate_levels[RDmin_ind];
      selected_costs[RDmax_ind] = alternate_costs[RDmin_ind];
      lpc_predictions[RDmax_ind] = lpc_predictions[RDmin_ind];
      ar_feedback[RDmax_ind] = ar_feedback[RDmin_ind];
      lf_feedback[RDmax_ind] = lf_feedback[RDmin_ind];
      auto& dst = psDelDec[RDmax_ind];
      const auto& src = psDelDec[RDmin_ind];
      std::memcpy(dst.lpc_high.data() + i, src.lpc_high.data() + i, 17 * sizeof(opus_int16));
      std::memcpy(dst.lpc_low.data() + i, src.lpc_low.data() + i, 17 * sizeof(opus_uint16));
      newest_xq[RDmax_ind] = newest_xq[RDmin_ind];
      constexpr auto ring_offset = offsetof(NSQ_del_dec_struct, RandState);
      auto* destination = reinterpret_cast<std::byte*>(&dst) + ring_offset;
      const auto* history = reinterpret_cast<const std::byte*>(&src) + ring_offset;
      const auto ring_end = keep_ar && !floating ? offsetof(NSQ_del_dec_struct, LF_AR_Q14) : offsetof(NSQ_del_dec_struct, sAR2_Q14);
      std::memcpy(destination, history, ring_end - ring_offset);
      dst.Seed = src.Seed;
      dst.SeedInit = src.SeedInit;
      if (use_float)
        for (int index = 0; index < ar_order; ++index)
          float_ar[index * 4 + RDmax_ind] = float_ar[index * 4 + RDmin_ind];
      if (advance_only)
        for (int index = 0; index < ar_order; ++index)
          integer_ar[index * 4 + RDmax_ind] = integer_ar[index * 4 + RDmin_ind];
    }
    const auto* winner = &psDelDec[Winner_ind];
    if (subfr > 0 || i >= decisionDelay) {
      const auto output_index = static_cast<std::size_t>(subfr > 0 ? i : i - decisionDelay);
      b.pulses[output_index] = winner->pulses_Q0[last_smple_idx];
      b.xq[output_index] = scale_and_saturate_q14<8>(winner->Xq_Q14[last_smple_idx], delayedGain_Q10[last_smple_idx]);
      NSQ->sLTP_shp_Q14[NSQ->sLTP_shp_buf_idx - decisionDelay] = winner->Shape_Q14[last_smple_idx];
      b.sLTP_Q15[NSQ->sLTP_buf_idx - decisionDelay] = winner->Pred_Q15[last_smple_idx];
    }
    NSQ->sLTP_shp_buf_idx++;
    NSQ->sLTP_buf_idx++;
    for (int k = 0; k < N; k++) {
      auto* psDD = &psDelDec[k];
      const auto s = silk_nsq_build_sample(selected_levels[k], psDD->Seed, LTP_pred_Q14, lpc_predictions[k], input_Q10, ar_feedback[k], lf_feedback[k]);
      psDD->LF_AR_Q14 = s.LF_AR_Q14;
      psDD->Diff_Q14 = s.Diff_Q14;
      newest_xq[k] = s.xq_Q14;
      psDD->set_lpc_sample(16 + i, s.xq_Q14);
      psDD->Xq_Q14[*smpl_buf_idx] = s.xq_Q14;
      const auto coded_pulse = rounded_rshift(selected_levels[k], 10);
      psDD->pulses_Q0[*smpl_buf_idx] = static_cast<opus_int8>(coded_pulse);
      psDD->Pred_Q15[*smpl_buf_idx] = wrap_shift_left(s.LPC_exc_Q14, 1);
      psDD->Shape_Q14[*smpl_buf_idx] = s.sLTP_shp_Q14;
      psDD->Seed = wrap_add(psDD->Seed, coded_pulse);
      psDD->RandState[*smpl_buf_idx] = psDD->Seed;
      psDD->RD_Q10 = selected_costs[k];
    }
    delayedGain_Q10[*smpl_buf_idx] = b.gain_Q10;
  }
  for (int k = 0; k < N; k++)
    psDelDec[k].copy_lpc_history(psDelDec[k], b.length);
  if (use_float) {
    for (int index = 0; index < ar_order; ++index)
      for (int state = 0; state < 4; ++state)
        psDelDec[state].sAR2_Q14[index] = silk_nsq_shaping_integer(float_ar[index * 4 + state]);
  } else if (advance_only) {
    for (int index = 0; index < ar_order; ++index)
      for (int state = 0; state < 4; ++state)
        psDelDec[state].sAR2_Q14[index] = integer_ar[index * 4 + state];
  }
}

static auto silk_nsq_scale_common(const silk_encoder_state* psEncC, silk_nsq_state* NSQ, const opus_int16* x16, opus_int32* x_sc_Q10, opus_int32* sLTP_Q15, const opus_int32 inv_gain_Q31, int subfr, const opus_int32* Gains_Q16, const int* pitchL, const bool scale_ltp, const int pending, bool scale_global, bool scale_ar) noexcept -> opus_int32 {
  const auto lag = pitchL[subfr];
  const auto inv_gain_Q26 = rounded_rshift(inv_gain_Q31, 5);
  for (int index = 0; index < psEncC->subfr_length; ++index)
    x_sc_Q10[index] = multiply_q16(x16[index], inv_gain_Q26);
  if (Gains_Q16[subfr] == NSQ->prev_gain_Q16)
    return static_cast<opus_int32>(1) << 16;
  const auto gain_adj_Q16 = silk_DIV32_varQ(NSQ->prev_gain_Q16, Gains_Q16[subfr], 16);
  scale_q16_buffer(NSQ->sLTP_shp_Q14 + (NSQ->sLTP_shp_buf_idx - psEncC->ltp_mem_length), psEncC->ltp_mem_length - pending, gain_adj_Q16);
  if (scale_ltp) {
    const auto ltp_start = NSQ->sLTP_buf_idx - lag - 5 / 2;
    scale_q16_buffer(sLTP_Q15 + ltp_start, NSQ->sLTP_buf_idx - pending - ltp_start, gain_adj_Q16);
  }
  if (scale_global) {
    NSQ->sLF_AR_shp_Q14 = multiply_q16(gain_adj_Q16, NSQ->sLF_AR_shp_Q14);
    NSQ->sDiff_shp_Q14 = multiply_q16(gain_adj_Q16, NSQ->sDiff_shp_Q14);
    scale_q16_buffer(NSQ->sLPC_Q14, 16, gain_adj_Q16);
    scale_q16_buffer(NSQ->sAR2_Q14, scale_ar ? 24 : 0, gain_adj_Q16);
  }
  NSQ->prev_gain_Q16 = Gains_Q16[subfr];
  return gain_adj_Q16;
}

static void silk_NSQ(const silk_encoder_state* psEncC, silk_nsq_state* NSQ, SideInfoIndices* psIndices, const opus_int16 x16[], opus_int8 pulses[], const silk_nsq_preparation& prepared, const opus_int32 Gains_Q16[4], const int pitchL[4], const int Lambda_Q10, silk_nsq_role role) {
  const bool fixed = role == silk_nsq_role::fixed;
  const bool keep_ar = role != silk_nsq_role::terminal_redundancy;
  const bool delayed = !keep_ar || psEncC->nStatesDelayedDecision > 1 || psEncC->warping_Q16 > 0;
  const int N = fixed ? 1 : psEncC->nStatesDelayedDecision;
  const int subfr_length = psEncC->subfr_length;
  const int ltp_mem_length = psEncC->ltp_mem_length;
  int lag = NSQ->lagPrev;
  std::array<NSQ_del_dec_struct, silk_max_delayed_decision_states> psDelDec;
  const auto states = std::span(psDelDec.data(), static_cast<std::size_t>(N));
  if (!delayed)
    NSQ->rand_seed = psIndices->Seed;
  int original_errno = 0;
  std::fenv_t original_environment;
  bool float_environment = keep_ar && delayed && N == 4 && !fixed;
  if (float_environment) {
    original_errno = errno;
    float_environment = hold_codec_environment(original_environment);
    errno = original_errno;
  }
  const int offset_Q10 = silk_Quantization_Offsets_Q10[psIndices->signalType >> 1][psIndices->quantOffsetType];
  int smpl_buf_idx = 0;
  int decisionDelay = std::min(40, subfr_length);
  if (delayed) {
    if (psIndices->signalType == 2) {
      for (int k = 0; k < psEncC->nb_subfr; ++k)
        decisionDelay = std::min(decisionDelay, pitchL[k] - 5 / 2 - 1);
    } else if (lag > 0) {
      decisionDelay = std::min(decisionDelay, lag - 5 / 2 - 1);
    }
  }
  const int LSF_interpolation_flag = psIndices->NLSFInterpCoef_Q2 != 4;
  const int ltp_frame_storage = ltp_mem_length + psEncC->frame_length;
  std::array<opus_int32, silk_max_ltp_buffer_length> sLTP_Q15;
  std::array<opus_int16, silk_max_ltp_mem_length> sLTP;
  auto* x_sc_Q10 = sLTP_Q15.data() + ltp_frame_storage - subfr_length;
  std::array<opus_int32, 40> delayedGain_Q10;
  auto* pxq = &NSQ->xq[ltp_mem_length];
  NSQ->sLTP_shp_buf_idx = ltp_mem_length;
  NSQ->sLTP_buf_idx = ltp_mem_length;
  int subfr = 0;
  const auto flush_winner = [&]<int Shift>(std::integral_constant<int, Shift>, opus_int32 gain) -> const NSQ_del_dec_struct& {
    const auto& winner = *std::min_element(states.begin(), states.end(), [](const auto& l, const auto& r) {
      return l.RD_Q10 < r.RD_Q10;
    });
    int last_smple_idx = (smpl_buf_idx + decisionDelay) % 40;
    for (int i = 0; i < decisionDelay; ++i) {
      last_smple_idx = last_smple_idx == 0 ? 39 : last_smple_idx - 1;
      pulses[i - decisionDelay] = winner.pulses_Q0[last_smple_idx];
      pxq[i - decisionDelay] = scale_and_saturate_q14<Shift>(winner.Xq_Q14[last_smple_idx], gain);
      NSQ->sLTP_shp_Q14[NSQ->sLTP_shp_buf_idx - decisionDelay + i] = winner.Shape_Q14[last_smple_idx];
    }
    return winner;
  };
  for (int k = 0; k < psEncC->nb_subfr; ++k) {
    const auto* A_Q12 = &prepared.prediction[((k >> 1) | (1 - LSF_interpolation_flag)) * 16];
    const auto inv_gain_Q31 = silk_INVERSE32_varQ(std::max(Gains_Q16[k], 1), 47);
    const bool rewhiten = psIndices->signalType == 2 && (k & (3 - (LSF_interpolation_flag << 1))) == 0;
    if (psIndices->signalType == 2) {
      lag = pitchL[k];
      if (rewhiten) {
        if (delayed && k == 2) {
          const auto& winner = flush_winner(std::integral_constant<int, 14>{}, Gains_Q16[1]);
          for (auto& state : states)
            if (&state != &winner)
              state.RD_Q10 += (0x7FFFFFFF >> 4);
          subfr = 0;
        }
        silk_rewhiten_ltp_history(sLTP_Q15.data() + ltp_mem_length, sLTP.data() + ltp_mem_length, &NSQ->xq[ltp_mem_length + k * subfr_length], A_Q12, lag, psEncC->predictLPCOrder,
                                  k == 0 ? wrap_shift_left(silk_mul_wb(inv_gain_Q31, prepared.ltp_scale), 2) : inv_gain_Q31);
        NSQ->sLTP_buf_idx = ltp_mem_length;
      }
    }
    const int prefix = delayed && subfr > 0 ? decisionDelay : 0;
    const auto gain_adj_Q16 = silk_nsq_scale_common(psEncC, NSQ, x16, x_sc_Q10, sLTP_Q15.data(), inv_gain_Q31, k, Gains_Q16, pitchL,
                                                    psIndices->signalType == 2 && !rewhiten, prefix, !delayed || k == 0, keep_ar);
    if (delayed && k == 0) {
      for (int s = 0; s < N; ++s) {
        auto& state = psDelDec[s];
        state.Seed = (s + psIndices->Seed) & 3;
        state.SeedInit = state.Seed;
        state.RD_Q10 = 0;
        state.LF_AR_Q14 = NSQ->sLF_AR_shp_Q14;
        state.Diff_Q14 = NSQ->sDiff_shp_Q14;
        state.Shape_Q14[0] = NSQ->sLTP_shp_Q14[ltp_mem_length - 1];
        for (int m = 0; m < 16; ++m)
          state.set_lpc_sample(m, NSQ->sLPC_Q14[m]);
        if (keep_ar)
          std::memcpy(state.sAR2_Q14, NSQ->sAR2_Q14, sizeof(NSQ->sAR2_Q14));
      }
    } else if (delayed && gain_adj_Q16 != (1 << 16)) {
      for (auto& state : states) {
        state.LF_AR_Q14 = multiply_q16(gain_adj_Q16, state.LF_AR_Q14);
        state.Diff_Q14 = multiply_q16(gain_adj_Q16, state.Diff_Q14);
        for (int m = 0; m < 16; ++m)
          state.set_lpc_sample(m, multiply_q16(gain_adj_Q16, state.lpc_sample(m)));
        if (keep_ar)
          scale_q16_buffer(state.sAR2_Q14, 24, gain_adj_Q16);
        scale_q16_buffer(state.Pred_Q15, 40, gain_adj_Q16);
        scale_q16_buffer(state.Shape_Q14, 40, gain_adj_Q16);
      }
    }
    const silk_nsq_block block{NSQ, x_sc_Q10, pulses - prefix, pxq - prefix, sLTP_Q15.data(), A_Q12, &prepared.ltp[k * 5], &prepared.shaping[k * 24],
                               silk_pack_harm_shape_gain(prepared.harmonic[k]), prepared.low_frequency[k], Gains_Q16[k] >> 6,
                               subfr_length, psIndices->signalType, lag, prepared.tilt[k], Lambda_Q10, offset_Q10, psEncC->predictLPCOrder,
                               psEncC->shapingLPCOrder, fixed};
#if defined(OPUSCPP_SILK_NSQ_FLOATING_SPECIALIZATION)
    if (float_environment) {
      silk_nsq_del_dec_block<true>(block, psDelDec.data(), N, delayedGain_Q10.data(), role, subfr++, psEncC->warping_Q16,
                                   &smpl_buf_idx, decisionDelay);
    } else if (delayed) {
      silk_nsq_del_dec_block<false>(block, psDelDec.data(), N, delayedGain_Q10.data(), role, subfr++, psEncC->warping_Q16,
                                    &smpl_buf_idx, decisionDelay);
#else
    if (delayed) {
      silk_nsq_del_dec_block(block, psDelDec.data(), N, delayedGain_Q10.data(), role, subfr++, psEncC->warping_Q16,
                             &smpl_buf_idx, decisionDelay, float_environment);
#endif
    } else {
      silk_nsq_plain_block(block);
    }
    x16 += subfr_length;
    pulses += subfr_length;
    pxq += subfr_length;
  }
  if (float_environment) {
    std::fesetenv(&original_environment);
    errno = original_errno;
  }
  if (delayed) {
    const auto* psDD = &flush_winner(std::integral_constant<int, 8>{}, Gains_Q16[psEncC->nb_subfr - 1] >> 6);
    psIndices->Seed = psDD->SeedInit;
    for (int m = 0; m < 16; ++m)
      NSQ->sLPC_Q14[m] = psDD->lpc_sample(m);
    if (keep_ar)
      std::memcpy(NSQ->sAR2_Q14, psDD->sAR2_Q14, sizeof(psDD->sAR2_Q14));
    NSQ->sLF_AR_shp_Q14 = psDD->LF_AR_Q14;
    NSQ->sDiff_shp_Q14 = psDD->Diff_Q14;
  }
  NSQ->lagPrev = pitchL[psEncC->nb_subfr - 1];
  std::memmove(NSQ->xq, &NSQ->xq[psEncC->frame_length], ltp_mem_length * sizeof(opus_int16));
  std::memmove(NSQ->sLTP_shp_Q14, &NSQ->sLTP_shp_Q14[psEncC->frame_length], ltp_mem_length * sizeof(opus_int32));
}

constexpr std::array<opus_int32, 4> silk_vad_noise_level_bias{50, 25, 16, 12};
constexpr opus_int32 silk_vad_initial_counter = 15;

constexpr std::array<opus_int16, 4> tiltWeights{30000, 6000, -12000, -12000};
static void silk_VAD_GetNoiseLevels(std::span<const opus_int32, 4> pX, silk_VAD_state* psSilk_VAD) {
  int min_coef = 0;
  if (psSilk_VAD->counter < 1000) {
    min_coef = static_cast<opus_int32>(0x7FFF / ((psSilk_VAD->counter >> 4) + 1));
    ++psSilk_VAD->counter;
  }
  for (int k = 0; k < 4; k++) {
    opus_int32 nl = psSilk_VAD->NL[k];
    const opus_int32 nrg = saturating_add_int32(pX[k], silk_vad_noise_level_bias[k]);
    const opus_int32 inv_nrg = (static_cast<opus_int32>((0x7FFFFFFF) / (nrg)));
    const int coef = std::max(nrg > wrap_shift_left(nl, 3) ? 1024 >> 3
                              : nrg < nl                   ? 1024
                                                           : silk_mul_wb(multiply_q16(inv_nrg, nl), 1024 << 1),
                              min_coef);
    psSilk_VAD->inv_NL[k] = silk_mla_wb(psSilk_VAD->inv_NL[k], inv_nrg - psSilk_VAD->inv_NL[k], coef);
    nl = (static_cast<opus_int32>((0x7FFFFFFF) / (psSilk_VAD->inv_NL[k])));
    nl = std::min(nl, 0x00FFFFFF);
    psSilk_VAD->NL[k] = nl;
  }
}

static int silk_control_audio_bandwidth(silk_encoder_state* psEncC, silk_EncControlStruct* encControl, const bool allow_bandwidth_switch) {
  const int orig_kHz = psEncC->fs_kHz != 0 ? psEncC->fs_kHz : psEncC->sLP.saved_fs_kHz;
  const opus_int32 fs_Hz = orig_kHz * 1000;
  if (fs_Hz == 0) {
    return std::min(encControl->desiredInternalSampleRate, psEncC->API_fs_Hz) / 1000;
  }
  if (fs_Hz > psEncC->API_fs_Hz || fs_Hz > encControl->maxInternalSampleRate || fs_Hz < encControl->minInternalSampleRate) {
    return std::clamp(psEncC->API_fs_Hz, encControl->minInternalSampleRate, encControl->maxInternalSampleRate) / 1000;
  }
  if (psEncC->sLP.transition_frame_no >= (5120 / (5 * 4))) {
    psEncC->sLP.mode = 0;
  }
  if (!allow_bandwidth_switch && !encControl->opusCanSwitch) {
    return orig_kHz;
  }
  if (fs_Hz == encControl->desiredInternalSampleRate) {
    if (psEncC->sLP.mode < 0) {
      psEncC->sLP.mode = 1;
    }
    return orig_kHz;
  }
  const bool decreasing_bandwidth = fs_Hz > encControl->desiredInternalSampleRate;
  if (decreasing_bandwidth && psEncC->sLP.mode == 0) {
    psEncC->sLP.transition_frame_no = (5120 / (5 * 4));
    zero_object(psEncC->sLP.In_LP_State);
  }
  if (encControl->opusCanSwitch) {
    if (decreasing_bandwidth) {
      psEncC->sLP.mode = 0;
      return orig_kHz == 16 ? 12 : 8;
    }
    psEncC->sLP.transition_frame_no = 0;
    zero_object(psEncC->sLP.In_LP_State);
    psEncC->sLP.mode = 1;
    return orig_kHz == 8 ? 12 : 16;
  }
  if (decreasing_bandwidth ? psEncC->sLP.transition_frame_no > 0 : psEncC->sLP.mode != 0) {
    psEncC->sLP.mode = decreasing_bandwidth ? -2 : 1;
    return orig_kHz;
  }
  encControl->switchReady = 1;
  encControl->maxBits -= encControl->maxBits * 5 / (encControl->payloadSize_ms + 5);
  return orig_kHz;
}

static void silk_VQ_WMat_EC_c(opus_uint8* ind, opus_int32* res_nrg_Q15, opus_int32* rate_dist_Q8, int* gain_Q7, const opus_int32* XX_Q17, const opus_int32* xX_Q17, const opus_int8* cb_Q7, const opus_uint8* cb_gain_Q7, const opus_uint8* cl_Q5, const int subfr_len, const opus_int32 max_gain_Q7, const int L) {
  std::array<opus_int32, 5> neg_xX_Q24;
  for (auto i = std::size_t{}; i < neg_xX_Q24.size(); ++i) {
    neg_xX_Q24[i] = -wrap_shift_left(xX_Q17[i], 7);
  }
  *rate_dist_Q8 = 0x7FFFFFFF;
  *res_nrg_Q15 = 0x7FFFFFFF;
  *ind = 0;
  for (int k = 0; k < L; ++k) {
    const auto* cb_row_Q7 = cb_Q7 + 5 * k;
    const auto gain_tmp_Q7 = cb_gain_Q7[k];
    const auto penalty = wrap_shift_left(std::max(gain_tmp_Q7 - max_gain_Q7, 0), 11);
    auto sum1_Q15 = fixed_q<15>(1.001);
    const auto accumulate_row = [&]<int row>() {
      const auto* matrix_row = XX_Q17 + silk_ltp_row_offset(row);
      auto sum2_Q24 = neg_xX_Q24[static_cast<std::size_t>(row)];
      for (int column = row + 1; column < silk_ltp_order; ++column) {
        sum2_Q24 = wrap_add(sum2_Q24, matrix_row[column - row] * cb_row_Q7[column]);
      }
      sum2_Q24 = wrap_add(wrap_shift_left(sum2_Q24, 1), matrix_row[0] * cb_row_Q7[row]);
      sum1_Q15 = silk_mla_wb(sum1_Q15, sum2_Q24, cb_row_Q7[row]);
    };
    accumulate_row.template operator()<0>();
    accumulate_row.template operator()<1>();
    accumulate_row.template operator()<2>();
    accumulate_row.template operator()<3>();
    accumulate_row.template operator()<4>();
    if (sum1_Q15 >= 0) {
      const auto bits_res_Q8 = static_cast<opus_int16>(subfr_len) * static_cast<opus_int16>(silk_lin2log(sum1_Q15 + penalty) - (15 << 7));
      const auto bits_tot_Q8 = wrap_add(bits_res_Q8, wrap_shift_left(cl_Q5[k], 2));
      if (bits_tot_Q8 <= *rate_dist_Q8) {
        *rate_dist_Q8 = bits_tot_Q8;
        *res_nrg_Q15 = sum1_Q15 + penalty;
        *ind = static_cast<opus_uint8>(k);
        *gain_Q7 = gain_tmp_Q7;
      }
    }
  }
}

static void silk_quant_LTP_gains(opus_int16 B_Q14[4 * 5], opus_uint8 cbk_index[4], opus_uint8* periodicity_index, opus_int32* sum_log_gain_Q7, int* pred_gain_dB_Q7, const opus_int32 XX_Q17[4 * silk_ltp_matrix_values], const opus_int32 xX_Q17[4 * 5], const int subfr_len, const int nb_subfr) {
  opus_uint8 temp_idx[4];
  opus_int32 res_nrg_Q15_subfr, res_nrg_Q15, rate_dist_Q7_subfr, rate_dist_Q7, min_rate_dist_Q7;
  opus_int32 sum_log_gain_tmp_Q7, best_sum_log_gain_Q7, max_gain_Q7;
  int gain_Q7 = 0;
  min_rate_dist_Q7 = 0x7FFFFFFF;
  for (int k = 0; k < 3; k++) {
    opus_int32 gain_safety = fixed_q<7>(0.4);
    const auto ltp_codebook = silk_LTP_codebook(k);
    const opus_uint8* const cl_ptr_Q5 = ltp_codebook.gain_bits_q5.data();
    const opus_int8* const cbk_ptr_Q7 = ltp_codebook.vq_q7.data();
    const opus_uint8* const cbk_gain_ptr_Q7 = ltp_codebook.vq_gain_q7.data();
    const int cbk_size = static_cast<int>(ltp_codebook.vq_gain_q7.size());
    const opus_int32* XX_Q17_ptr = XX_Q17;
    const opus_int32* xX_Q17_ptr = xX_Q17;
    res_nrg_Q15 = 0;
    rate_dist_Q7 = 0;
    sum_log_gain_tmp_Q7 = *sum_log_gain_Q7;
    for (int j = 0; j < nb_subfr; j++) {
      max_gain_Q7 = silk_log2lin(fixed_q<7>(250.0f / 6.0f) - sum_log_gain_tmp_Q7 + (7 << 7)) - gain_safety;
      silk_VQ_WMat_EC_c(&temp_idx[j], &res_nrg_Q15_subfr, &rate_dist_Q7_subfr, &gain_Q7, XX_Q17_ptr, xX_Q17_ptr, cbk_ptr_Q7,
                        cbk_gain_ptr_Q7, cl_ptr_Q5, subfr_len, max_gain_Q7, cbk_size);
      res_nrg_Q15 = (((static_cast<opus_uint32>(res_nrg_Q15) + static_cast<opus_uint32>(res_nrg_Q15_subfr)) & 0x80000000)
                         ? 0x7FFFFFFF
                         : ((res_nrg_Q15) + (res_nrg_Q15_subfr)));
      rate_dist_Q7 = (((static_cast<opus_uint32>(rate_dist_Q7) + static_cast<opus_uint32>(rate_dist_Q7_subfr)) & 0x80000000)
                          ? 0x7FFFFFFF
                          : ((rate_dist_Q7) + (rate_dist_Q7_subfr)));
      const opus_int32 log_gain_delta_Q7 = silk_lin2log(gain_safety + gain_Q7) - (7 << 7);
      sum_log_gain_tmp_Q7 = std::max(0, sum_log_gain_tmp_Q7 + log_gain_delta_Q7);
      XX_Q17_ptr += silk_ltp_matrix_values;
      xX_Q17_ptr += 5;
    }
    if (rate_dist_Q7 <= min_rate_dist_Q7) {
      min_rate_dist_Q7 = rate_dist_Q7;
      *periodicity_index = static_cast<opus_uint8>(k);
      copy_n_items(temp_idx, static_cast<std::size_t>(nb_subfr), cbk_index);
      best_sum_log_gain_Q7 = sum_log_gain_tmp_Q7;
    }
  }
  silk_LTP_dequant(B_Q14, cbk_index, *periodicity_index, nb_subfr);
  res_nrg_Q15 = nb_subfr == 2 ? ((res_nrg_Q15) >> (1)) : ((res_nrg_Q15) >> (2));
  *sum_log_gain_Q7 = best_sum_log_gain_Q7;
  *pred_gain_dB_Q7 = static_cast<int>(static_cast<opus_int32>(static_cast<opus_int16>(-3)) *
                                      static_cast<opus_int32>(static_cast<opus_int16>(silk_lin2log(res_nrg_Q15) - (15 << 7))));
}

constexpr int silk_nlsf_minimum_rate_unit = 4;

template <std::size_t Order, std::size_t Size>
consteval auto silk_nlsf_minimum_rate_rows(const std::array<opus_uint8, Size>& select,
                                           const std::array<opus_uint8, 72>& rates) {
  std::array<opus_uint16, 8> lowest{};
  for (std::size_t context = 0; context < lowest.size(); ++context) {
    lowest[context] = 280;
    for (std::size_t symbol = 1; symbol <= 7; ++symbol)
      lowest[context] = std::min<opus_uint16>(lowest[context], rates[9 * context + symbol]);
  }
  std::array<std::array<opus_uint8, Order + 1>, Size / (Order / 2)> rows{};
  for (std::size_t row = 0; row < rows.size(); ++row) {
    opus_uint16 prefix = 0;
    for (std::size_t coefficient = 0; coefficient < Order; ++coefficient) {
      const auto packed = select[row * (Order / 2) + coefficient / 2];
      const auto context = (packed >> (coefficient % 2 == 0 ? 1 : 5)) & 7;
      prefix += lowest[context];
      rows[row][coefficient + 1] = static_cast<opus_uint8>(std::min<int>(
          prefix / silk_nlsf_minimum_rate_unit, std::numeric_limits<opus_uint8>::max()));
    }
  }
  return rows;
}

constexpr auto silk_nlsf_minimum_rate_nb = silk_nlsf_minimum_rate_rows<10>(silk_NLSF_CB2_SELECT_NB_MB, silk_NLSF_CB2_BITS_NB_MB_Q5);
constexpr auto silk_nlsf_minimum_rate_wb = silk_nlsf_minimum_rate_rows<16>(silk_NLSF_CB2_SELECT_WB, silk_NLSF_CB2_BITS_WB_Q5);

static void silk_NLSF_VQ(opus_int32 err_Q24[], const opus_int16 in_Q15[], const opus_uint8 pCB_Q8[], const opus_int16 pWght_Q9[], const int LPC_order) {
  auto* cb_Q8_ptr = pCB_Q8;
  auto* w_Q9_ptr = pWght_Q9;
  const auto weighted_value = [&](int m) noexcept {
    const auto diff_Q15 = wrap_subtract(in_Q15[m], wrap_shift_left(cb_Q8_ptr[m], 7));
    return static_cast<opus_int16>(diff_Q15) * static_cast<opus_int16>(w_Q9_ptr[m]);
  };
  for (int i = 0; i < silk_nlsf_cb1_vectors; ++i) {
    auto previous_weighted = weighted_value(0);
    opus_int32 sum_error_Q24 = 0;
    for (int m = 1; m < LPC_order; ++m) {
      const auto weighted = weighted_value(m);
      sum_error_Q24 += std::abs(previous_weighted - (weighted >> 1));
      previous_weighted = weighted;
    }
    sum_error_Q24 += std::abs(previous_weighted);
    err_Q24[i] = sum_error_Q24;
    cb_Q8_ptr += LPC_order;
    w_Q9_ptr += LPC_order;
  }
}

[[nodiscard]] constexpr auto silk_nlsf_rate_q5(const opus_uint8* rates_Q5, int index) noexcept -> int {
  return index >= 4 ? 280 + 43 * (index - 4) : (index <= -4 ? 280 - 43 * (index + 4) : rates_Q5[index + 4]);
}

static opus_int32 silk_NLSF_del_dec_quant(std::span<opus_int8, 16> indices, std::span<const opus_int16, 16> nlsf_Q15, const opus_uint8* cb_Q8, const opus_int16* cb_wght_Q9, std::span<const opus_int16, 16> w_Q2, const opus_int32 bound, const opus_uint8* minimum_remaining_rate, std::span<const opus_uint8, 16> pred_coef_Q8, std::span<const opus_int16, 16> ec_ix, const opus_uint8 ec_rates_Q5[], const int quant_step_size_Q16, const opus_int16 inv_quant_step_size_Q6, const opus_int32 mu_Q20, const opus_int16 order) {
  constexpr int state_count = 4;
  std::array<int, state_count> ind_sort;
  std::array<std::array<opus_int8, 16>, state_count> ind;
  std::array<opus_int16, 2 * state_count> prev_out_Q10;
  std::array<opus_int32, 2 * state_count> RD_Q25;
  const auto RD_min_Q25 = std::span{RD_Q25}.first<state_count>();
  const auto RD_max_Q25 = std::span{RD_Q25}.last<state_count>();
  const auto* levels_Q10 = silk_nlsf_levels(quant_step_size_Q16);
  int nStates = 1;
  RD_Q25[0] = 0;
  prev_out_Q10[0] = 0;
  for (int i = order - 1; i >= 0; --i) {
    const auto* rates_Q5 = &ec_rates_Q5[ec_ix[i]];
    const opus_int32 W_tmp_Q9 = cb_wght_Q9[i];
    const auto in_Q10 = static_cast<opus_int16>(
        silk_mul_i16_shift<14>(nlsf_Q15[i] - static_cast<opus_int16>(static_cast<opus_uint16>(cb_Q8[i]) << 7), W_tmp_Q9));
    const auto w_Q5 = static_cast<opus_int16>(silk_DIV32_varQ(
        static_cast<opus_int32>(w_Q2[i]),
        (static_cast<opus_int32>(static_cast<opus_int16>(W_tmp_Q9)) * static_cast<opus_int32>(static_cast<opus_int16>(W_tmp_Q9))), 21));
    for (int j = 0; j < nStates; ++j) {
      const auto pred_Q10 = silk_mul_i16_shift<8>(pred_coef_Q8[i], prev_out_Q10[j]);
      const auto res_Q10 = ((in_Q10) - (pred_Q10));
      auto ind_tmp = silk_mul_i16_shift<16>(inv_quant_step_size_Q6, res_Q10);
      ind_tmp = std::clamp(ind_tmp, -10, 9);
      ind[j][i] = static_cast<opus_int8>(ind_tmp);
      const auto RD_tmp_Q25 = RD_Q25[j];
      for (const int step : {0, 1}) {
        const auto out_Q10 = static_cast<opus_int16>(levels_Q10[ind_tmp + step] + pred_Q10);
        prev_out_Q10[j + step * nStates] = out_Q10;
        const auto diff_Q10 = static_cast<opus_int32>(static_cast<opus_int16>(in_Q10 - out_Q10));
        RD_Q25[j + step * nStates] = RD_tmp_Q25 + diff_Q10 * diff_Q10 * w_Q5 +
                                     static_cast<opus_int32>(static_cast<opus_int16>(mu_Q20)) * static_cast<opus_int32>(static_cast<opus_int16>(silk_nlsf_rate_q5(rates_Q5, ind_tmp + step)));
      }
    }
    const auto live_count = static_cast<std::size_t>(order - i);
    if (nStates <= state_count / 2) {
      for (int j = 0; j < nStates; ++j) {
        copy_n_items(ind[j].data() + i, live_count, ind[j + nStates].data() + i);
        ++ind[j + nStates][i];
      }
      nStates <<= 1;
    } else {
      for (int j = 0; j < state_count; ++j) {
        ind_sort[j] = j;
        if (RD_Q25[j] > RD_Q25[j + state_count]) {
          std::swap(RD_Q25[j], RD_Q25[j + state_count]);
          std::swap(prev_out_Q10[j], prev_out_Q10[j + state_count]);
          ind_sort[j] = j + state_count;
        }
      }
      if (*std::ranges::min_element(RD_min_Q25) >=
          bound - static_cast<opus_int16>(mu_Q20) * silk_nlsf_minimum_rate_unit * minimum_remaining_rate[i]) {
        return opus_int32_max;
      }
      while (true) {
        const auto max_min = std::ranges::max_element(RD_min_Q25);
        const auto min_max = std::ranges::min_element(RD_max_Q25);
        if (*min_max >= *max_min) {
          break;
        }
        const auto ind_min_max = static_cast<int>(min_max - RD_max_Q25.begin());
        const auto ind_max_min = static_cast<int>(max_min - RD_min_Q25.begin());
        ind_sort[ind_max_min] = ind_sort[ind_min_max] ^ state_count;
        *max_min = std::exchange(*min_max, opus_int32_max);
        prev_out_Q10[ind_max_min] = prev_out_Q10[ind_min_max + state_count];
        copy_n_items(ind[ind_min_max].data() + i, live_count, ind[ind_max_min].data() + i);
      }
      for (int j = 0; j < state_count; ++j) {
        ind[j][i] += ind_sort[j] >> 2;
      }
    }
  }
  const auto best = std::ranges::min_element(RD_min_Q25);
  copy_n_items(ind[static_cast<int>(best - RD_min_Q25.begin())].data(), static_cast<std::size_t>(order), indices.data());
  return *best;
}

static void silk_NLSF_encode(std::span<opus_int8, 17> NLSFIndices, std::span<opus_int16, 16> pNLSF_Q15, const silk_NLSF_CB_struct* psNLSF_CB, std::span<const opus_int16, 16> pW_Q2, const int NLSF_mu_Q20, const int nSurvivors, const int signalType) {
  opus_int16 ec_ix[16];
  opus_uint8 pred_Q8[16];
  silk_NLSF_stabilize(pNLSF_Q15.data(), psNLSF_CB->deltaMin_Q15, psNLSF_CB->order);
  opus_int32 err_Q24[silk_nlsf_cb1_vectors];
  int tempIndices1[silk_nlsf_max_survivors];
  silk_NLSF_VQ(err_Q24, pNLSF_Q15.data(), psNLSF_CB->CB1_NLSF_Q8, psNLSF_CB->CB1_Wght_Q9, psNLSF_CB->order);
  silk_insertion_sort_top_k<opus_int32, true>(err_Q24, tempIndices1, silk_nlsf_cb1_vectors, nSurvivors);
  const opus_uint8* const iCDF_ptr = silk_nlsf_cb1_icdf(psNLSF_CB, signalType);
  opus_int32 best_RD_Q25 = opus_int32_max;
  for (int s = 0; s < nSurvivors; s++) {
    const int ind1 = tempIndices1[s];
    const int prob_Q8 = ind1 == 0 ? 256 - iCDF_ptr[ind1] : iCDF_ptr[ind1 - 1] - iCDF_ptr[ind1];
    const int bits_q7 = (8 << 7) - silk_lin2log(prob_Q8);
    const opus_int32 penalty = static_cast<opus_int16>(bits_q7) * static_cast<opus_int16>(NLSF_mu_Q20 >> 2);
    const auto* minimum_remaining_rate = psNLSF_CB->order == 16
                                             ? silk_nlsf_minimum_rate_wb[ind1].data()
                                             : silk_nlsf_minimum_rate_nb[ind1].data();
    if (best_RD_Q25 - penalty <= static_cast<opus_int16>(NLSF_mu_Q20) * silk_nlsf_minimum_rate_unit * minimum_remaining_rate[psNLSF_CB->order])
      continue;
    silk_NLSF_unpack<true, true>(ec_ix, pred_Q8, psNLSF_CB, ind1);
    const opus_int32 rd = silk_NLSF_del_dec_quant(NLSFIndices.last<16>(), pNLSF_Q15, psNLSF_CB->CB1_NLSF_Q8 + ind1 * psNLSF_CB->order,
                                                  psNLSF_CB->CB1_Wght_Q9 + ind1 * psNLSF_CB->order, pW_Q2, best_RD_Q25 - penalty, minimum_remaining_rate, pred_Q8,
                                                  ec_ix, psNLSF_CB->ec_Rates_Q5, psNLSF_CB->quantStepSize_Q16,
                                                  psNLSF_CB->invQuantStepSize_Q6, NLSF_mu_Q20, psNLSF_CB->order);
    if (rd != opus_int32_max) {
      best_RD_Q25 = rd + penalty;
      NLSFIndices[0] = static_cast<opus_int8>(ind1);
    }
  }
  silk_NLSF_decode(pNLSF_Q15, NLSFIndices, psNLSF_CB);
}

template <class State>
static void silk_process_NLSFs(State* psEncC, opus_int16 PredCoef_Q12[2][16], opus_int16 pNLSF_Q15[16], const opus_int16 prev_NLSFq_Q15[16]) {
  auto NLSF_mu_Q20 = fixed_q<20>(0.003) + silk_mul_wb(fixed_q<28>(-0.001), psEncC->speech_activity_Q8);
  if (psEncC->nb_subfr == 2) {
    NLSF_mu_Q20 = ((NLSF_mu_Q20) + (((NLSF_mu_Q20)) >> ((1))));
  }
  SideInfoIndices& indices = psEncC->indices;
  const int predictLPCOrder = psEncC->predictLPCOrder;
  opus_int16 pNLSF0_temp_Q15[16];
  opus_int16 pNLSFW_QW[16], pNLSFW0_temp_QW[16];
  silk_NLSF_VQ_weights_laroia(pNLSFW_QW, pNLSF_Q15, predictLPCOrder);
  const auto doInterpolate = psEncC->Complexity >= 4 && indices.NLSFInterpCoef_Q2 < 4;
  if (doInterpolate) {
    silk_interpolate(pNLSF0_temp_Q15, prev_NLSFq_Q15, pNLSF_Q15, indices.NLSFInterpCoef_Q2, predictLPCOrder);
    silk_NLSF_VQ_weights_laroia(pNLSFW0_temp_QW, pNLSF0_temp_Q15, predictLPCOrder);
    const auto i_sqr_Q15 = wrap_shift_left(indices.NLSFInterpCoef_Q2 * indices.NLSFInterpCoef_Q2, 11);
    for (int i = 0; i < predictLPCOrder; ++i) {
      pNLSFW_QW[i] = (pNLSFW_QW[i] >> 1) + silk_mul_i16_shift<16>(pNLSFW0_temp_QW[i], i_sqr_Q15);
    }
  }
  silk_NLSF_encode(std::span<opus_int8, 17>{indices.NLSFIndices}, std::span<opus_int16, 16>{pNLSF_Q15, 16}, psEncC->psNLSF_CB,
                   pNLSFW_QW, NLSF_mu_Q20, psEncC->NLSF_MSVQ_Survivors, indices.signalType);
  silk_NLSF2A_pair(PredCoef_Q12, pNLSF_Q15, prev_NLSFq_Q15, indices.NLSFInterpCoef_Q2, doInterpolate, predictLPCOrder, false);
}

constexpr std::array<unsigned char, 117 - 10> silk_TargetRate_NB_21 = numeric_blob_array<unsigned char>(
    R"blob(000F27343D444A4F54585C5F6366696C6F7275777A7C7E81838587898B8E8F91939597999B9D9EA0A2A3A5A7A8AAABADAEB0B1B3B4B6B7B9BABBBDBEC0C1C2C4C5C7C8C9CBCCCDCFD0D1D3D4D5D7D8D9DBDCDDDFE0E1E3E4E6E7E8EAEBECEEEFF1F2F3F5F6F8F9FAFCFDFF)blob");
constexpr std::array<unsigned char, 165 - 10> silk_TargetRate_MB_21 = numeric_blob_array<unsigned char>(
    R"blob(00001C2B343B41464A4E5155575A5D5F626466696B6D6F71737476787A7B7D7F808283858688898A8C8D8F90919394959798999A9C9D9E9FA0A2A3A4A5A6A7A8A9ABACADAEAFB0B1B2B3B4B5B6B7B8B9BABBBCBCBDBEBFC0C1C2C3C4C5C6C7C8C9CACBCBCCCDCECFD0D1D2D3D4D5D6D6D7D8D9DADBDCDDDEDFE0E0E1E2E3E4E5E6E7E8E9EAEBECECEDEEEFF0F1F2F3F4F5F6F7F8F9FAFBFCFDFEFF)blob");
constexpr std::array<unsigned char, 201 - 10> silk_TargetRate_WB_21 = numeric_blob_array<unsigned char>(
    R"blob(000000081D2931383E42464A4D505356585B5D5F61636567696B6C6E707173747677797A7B7D7E7F81828384868788898A8C8D8E8F909192939495969798999A9C9D9E9F9FA0A1A2A3A4A5A6A7A8A9AAABABACADAEAFB0B1B1B2B3B4B5B5B6B7B8B9B9BABBBCBDBDBEBFC0C0C1C2C3C3C4C5C6C6C7C8C8C9CACBCBCCCDCECECFD0D1D1D2D3D3D4D5D6D6D7D8D8D9DADBDBDCDDDDDEDFE0E0E1E2E2E3E4E5E5E6E7E8E8E9EAEAEBECEDEDEEEFF0F0F1F2F3F3F4F5F6F6F7F8F9F9FAFBFCFDFF)blob");
void silk_control_SNR(silk_encoder_state* psEncC, opus_int32 TargetRate_bps) {
  if (psEncC->TargetRate_bps == TargetRate_bps) {
    return;
  }
  psEncC->TargetRate_bps = TargetRate_bps;
  if (psEncC->nb_subfr == 2) {
    TargetRate_bps -= 2000 + psEncC->fs_kHz / 16;
  }
  const std::span<const unsigned char> snr_table = psEncC->fs_kHz == 8    ? std::span<const unsigned char>{silk_TargetRate_NB_21}
                                                   : psEncC->fs_kHz == 12 ? std::span<const unsigned char>{silk_TargetRate_MB_21}
                                                                          : std::span<const unsigned char>{silk_TargetRate_WB_21};
  if (TargetRate_bps < 4400) {
    psEncC->SNR_dB_Q7 = TargetRate_bps < 4200 ? 0 : snr_table[1] * 21;
    return;
  }
  const auto last = static_cast<opus_int32>(snr_table.size()) - 1;
  const auto position = std::min(TargetRate_bps - 4000, last * 400);
  const auto id = position / 400;
  const auto lower = snr_table[static_cast<std::size_t>(id)] * 21;
  const auto upper = snr_table[static_cast<std::size_t>(std::min(id + 1, last))] * 21;
  psEncC->SNR_dB_Q7 = lower + ((upper - lower) * (position % 400) + 200) / 400;
}

namespace {
constinit const std::array<std::array<opus_int8, 12>, 2> silk_CB_lags_stage3_10_ms =
    numeric_blob_matrix<opus_int8, 12>(R"blob(000001FF01FF02FE02FE03FD00010001FF02FF02FE03FE03)blob");
constinit const std::array<std::array<opus_int8, 11>, 4> silk_CB_lags_stage2 = numeric_blob_matrix<opus_int8, 11>(
    R"blob(0002FFFFFF0000010100010001000000000001000000000001000000010000000000FF02010001010000FFFF)blob");
constinit const std::array<std::array<opus_int8, 34>, 4> silk_CB_lags_stage3 = numeric_blob_matrix<opus_int8, 34>(
    R"blob(000001FF0001FF00FF01FE02FEFE02FD0203FDFC03FC0404FB05FAFB06F9060508F700000100000000000000FF01000001FF0001FFFF01FF0201FF02FEFE02FE020203FD0001000000000000010001000001FF0100000201FF02FFFF02FF0202FF03FEFEFE0300010000010001FF02FF02FF0203FE03FEFE0404FD05FDFC06FC0605FB08FAFBF909)blob");
constinit const std::array<std::array<opus_int8, 4 * 2>, 3> silk_Lag_range_stage3 =
    numeric_blob_matrix<opus_int8, 4 * 2>(R"blob(FB08FF06FF06FC0AFA0AFE06FF06FB0AF70CFD07FE07F90D)blob");
constinit const std::array<opus_int8, 2 + 1> silk_nb_cbk_searchs_stage3 = numeric_blob_array<opus_int8>(R"blob(101822)blob");
}

static opus_int32 silk_A2NLSF_eval_poly(opus_int32* p, const opus_int32 x, const int dd) {
  opus_int32 y32 = p[dd];
  const opus_int32 x_Q16 = wrap_shift_left(x, 4);
  const auto horner = [&](int n) {
    y32 = static_cast<opus_int32>(p[n] + ((static_cast<opus_int64>(y32) * x_Q16) >> 16));
  };
  if (8 == dd) {
    [&]<int... N>(std::integer_sequence<int, N...>) {
      (horner(7 - N), ...);
    }(std::make_integer_sequence<int, 8>{});
  } else {
    for (int n = dd - 1; n >= 0; --n) {
      horner(n);
    }
  }
  return y32;
}

static void silk_A2NLSF_init(const opus_int32* a_Q16, opus_int32* P, opus_int32* Q, const int dd) {
  P[dd] = 1 << 16;
  Q[dd] = 1 << 16;
  for (int k = 0; k < dd; k++) {
    P[k] = -a_Q16[dd - k - 1] - a_Q16[dd + k];
    Q[k] = -a_Q16[dd - k - 1] + a_Q16[dd + k];
  }
  for (int k = dd; k > 0; k--) {
    P[k - 1] -= P[k];
    Q[k - 1] += Q[k];
  }
  for (opus_int32* p : {P, Q}) {
    for (int k = 2; k <= dd; ++k) {
      for (int n = dd; n > k; --n) {
        p[n - 2] -= p[n];
      }
      p[k - 2] -= wrap_shift_left(p[k], 1);
    }
  }
}

static void silk_A2NLSF(opus_int16* NLSF, opus_int32* a_Q16, const int d) {
  opus_int32 P[24 / 2 + 1];
  opus_int32 Q[24 / 2 + 1];
  opus_int32* PQ[2]{P, Q};
  const int dd = ((d) >> (1));
  int retry = 0;
restart_search:
  silk_A2NLSF_init(a_Q16, P, Q, dd);
  opus_int32* p = P;
  opus_int32 xlo = silk_LSFCosTab_FIX_Q12[0];
  opus_int32 ylo = silk_A2NLSF_eval_poly(p, xlo, dd);
  int root_ix = 0;
  if (ylo < 0) {
    NLSF[0] = 0;
    p = Q;
    ylo = silk_A2NLSF_eval_poly(p, xlo, dd);
    root_ix = 1;
  }
  int k = 1;
  opus_int32 thr = 0;
  for (; root_ix < d;) {
    opus_int32 xhi = silk_LSFCosTab_FIX_Q12[k];
    opus_int32 yhi = silk_A2NLSF_eval_poly(p, xhi, dd);
    if ((ylo <= 0 && yhi >= thr) || (ylo >= 0 && yhi <= -thr)) {
      thr = yhi == 0 ? 1 : 0;
      int ffrac = -256;
      for (int m = 0; m < 3; m++) {
        const opus_int32 xmid = rounded_rshift(xlo + xhi, 1);
        const opus_int32 ymid = silk_A2NLSF_eval_poly(p, xmid, dd);
        if ((ylo <= 0 && ymid >= 0) || (ylo >= 0 && ymid <= 0)) {
          xhi = xmid;
          yhi = ymid;
        } else {
          xlo = xmid;
          ylo = ymid;
          ffrac = ((ffrac) + (((128)) >> ((m))));
        }
      }
      if ((((ylo) > 0) ? (ylo) : -(ylo)) < 65536) {
        const opus_int32 den = ylo - yhi;
        const opus_int32 nom = wrap_shift_left(ylo, 8 - 3) + (den >> 1);
        if (den != 0) {
          ffrac += (((nom) / (den)));
        }
      } else {
        ffrac += (((ylo) / (((ylo - yhi) >> (8 - 3)))));
      }
      NLSF[root_ix] = static_cast<opus_int16>(std::min(wrap_shift_left(k, 8) + ffrac, 0x7FFF));
      root_ix++;
      if (root_ix >= d) {
        continue;
      }
      p = PQ[root_ix & 1];
      xlo = silk_LSFCosTab_FIX_Q12[k - 1];
      ylo = wrap_shift_left(1 - (root_ix & 2), 12);
    } else {
      k++;
      xlo = xhi;
      ylo = yhi;
      thr = 0;
      if (k > 128) {
        retry++;
        if (retry > 16) {
          NLSF[0] = static_cast<opus_int16>(static_cast<opus_int32>((1 << 15) / (d + 1)));
          for (k = 1; k < d; k++) {
            NLSF[k] = static_cast<opus_int16>((NLSF[k - 1]) + (NLSF[0]));
          }
          return;
        }
        silk_bwexpander(a_Q16, static_cast<std::size_t>(d), 65536 - wrap_shift_left(1, retry));
        goto restart_search;
      }
    }
  }
}

constexpr opus_int16 A_fb1_20 = 5394 << 1;
constexpr opus_int16 A_fb1_21 = -24290;
template <bool Split>
static void silk_downsample_by2(const opus_int16* in, opus_int32 S[2], opus_int16* outL, opus_int16* outH, opus_int32 N) {
  constexpr opus_int16 coefficient0 = Split ? A_fb1_20 : 9872;
  constexpr opus_int16 coefficient1 = Split ? A_fb1_21 : -25727;
  const int N2 = N >> 1;
  if (N2 <= 0)
    return;
  opus_int32 state0 = S[0];
  opus_int32 state1 = S[1];
  for (int k = 0; k < N2; ++k) {
    opus_int32 in32 = wrap_shift_left(in[2 * k], 10);
    opus_int32 Y = in32 - state0;
    opus_int32 X = silk_mla_wb(Y, Y, coefficient1);
    const opus_int32 out_1 = state0 + X;
    state0 = in32 + X;
    in32 = wrap_shift_left(in[2 * k + 1], 10);
    Y = in32 - state1;
    X = silk_mul_wb(Y, coefficient0);
    const opus_int32 out_2 = state1 + X;
    state1 = in32 + X;
    if constexpr (Split) {
      outL[k] = rounded_rshift_to_int16<11>(saturating_add_int32(out_2, out_1));
      outH[k] = rounded_rshift_to_int16<11>(saturating_subtract_int32(out_2, out_1));
    } else {
      outL[k] = rounded_rshift_to_int16<11>(out_1 + out_2);
    }
  }
  S[0] = state0;
  S[1] = state1;
}

static void silk_biquad_alt_stride1(const opus_int16* in, const opus_int32 B_Q28[3], const opus_int32 A_Q28[2], opus_int32 S[2], opus_int16* out, const opus_int32 len) {
  const opus_int32 A0_L_Q28 = (-A_Q28[0]) & 0x00003FFF;
  const opus_int32 A0_U_Q28 = (-A_Q28[0]) >> 14;
  const opus_int32 A1_L_Q28 = (-A_Q28[1]) & 0x00003FFF;
  const opus_int32 A1_U_Q28 = (-A_Q28[1]) >> 14;
  for (int k = 0; k < len; ++k) {
    const opus_int32 inval = in[k];
    const opus_int32 out32_Q14 = wrap_shift_left(silk_mla_wb(S[0], B_Q28[0], inval), 2);
    opus_int32 state0 = S[1] + rounded_mul_i16_q16<14>(out32_Q14, A0_L_Q28);
    state0 = silk_mla_wb(state0, out32_Q14, A0_U_Q28);
    S[0] = silk_mla_wb(state0, B_Q28[1], inval);
    opus_int32 state1 = rounded_mul_i16_q16<14>(out32_Q14, A1_L_Q28);
    state1 = silk_mla_wb(state1, out32_Q14, A1_U_Q28);
    S[1] = silk_mla_wb(state1, B_Q28[2], inval);
    out[k] = saturate_int16_from_int32((out32_Q14 + (1 << 14) - 1) >> 14);
  }
}

template <typename T, std::size_t Rows, std::size_t Columns>
  requires(Rows > 0 && Columns > 0)
[[nodiscard]] constexpr auto flat_table_span(const std::array<std::array<T, Columns>, Rows>& table) noexcept -> std::span<const T> {
  return {table[0].data(), Rows * Columns};
}

struct silk_lag_codebook_view {
  std::span<const opus_int8> entries;
  int cbk_size;
  [[nodiscard]] constexpr auto at(const int subframe, const int codebook_index) const noexcept -> opus_int8 {
    return entries[static_cast<std::size_t>(subframe * cbk_size + codebook_index)];
  }
};

struct silk_lag_range_view {
  std::span<const opus_int8> entries;
  [[nodiscard]] constexpr auto low(const int subframe) const noexcept -> opus_int8 {
    return entries[static_cast<std::size_t>(subframe * 2)];
  }
  [[nodiscard]] constexpr auto high(const int subframe) const noexcept -> opus_int8 {
    return entries[static_cast<std::size_t>(subframe * 2 + 1)];
  }
};

[[nodiscard]] constexpr auto silk_pitch_codebook_view(const bool stage3_contours, const int nb_subfr) noexcept -> silk_lag_codebook_view {
  if (stage3_contours) {
    return nb_subfr == 4 ? silk_lag_codebook_view{flat_table_span(silk_CB_lags_stage3), 34}
                         : silk_lag_codebook_view{flat_table_span(silk_CB_lags_stage3_10_ms), 12};
  }
  return nb_subfr == 4 ? silk_lag_codebook_view{flat_table_span(silk_CB_lags_stage2), 11}
                       : silk_lag_codebook_view{flat_table_span(silk_CB_lags_stage2).subspan(11), 11};
}

[[nodiscard]] constexpr auto silk_stage3_lag_range_view(const int nb_subfr, const int complexity) noexcept -> silk_lag_range_view {
  return nb_subfr == 4 ? silk_lag_range_view{std::span<const opus_int8>{silk_Lag_range_stage3[static_cast<std::size_t>(complexity)]}}
                       : silk_lag_range_view{std::span<const opus_int8>{silk_Lag_range_stage3[2]}.subspan(2, 4)};
}

struct silk_resampler_ratio_config {
  int fir_order;
  std::span<const opus_int16> coefs;
};

void silk_decode_pitch(opus_int16 lagIndex, opus_uint8 contourIndex, int pitch_lags[], const int Fs_kHz, const int nb_subfr) {
  const auto codebook = silk_pitch_codebook_view(Fs_kHz != 8, nb_subfr);
  const int min_lag = 2 * Fs_kHz;
  const int max_lag = 18 * Fs_kHz;
  const int lag = min_lag + lagIndex;
  for (int k = 0; k < nb_subfr; k++) {
    pitch_lags[k] = std::clamp(lag + codebook.at(k, contourIndex), min_lag, max_lag);
  }
}

static opus_int32 silk_inner_prod_aligned_scale(std::span<const opus_int16> inVec1, std::span<const opus_int16> inVec2, const int scale) {
  opus_int32 sum = 0;
  for (auto index = std::size_t{}; index < inVec1.size(); ++index) {
    sum += (static_cast<opus_int32>(inVec1[index]) * static_cast<opus_int32>(inVec2[index])) >> scale;
  }
  return sum;
}

opus_int32 silk_lin2log(const opus_int32 inLin) {
  opus_int32 lz, frac_Q7;
  silk_CLZ_FRAC(inLin, &lz, &frac_Q7);
  return parabolic_q7_term(frac_Q7, 179) + wrap_shift_left(31 - lz, q7_shift);
}

void silk_NLSF_VQ_weights_laroia(opus_int16* pNLSFW_Q_OUT, const opus_int16* pNLSF_Q15, const int D) {
  constexpr opus_int32 numerator = 1 << 17;
  auto inverse_gap = numerator / std::max<opus_int32>(pNLSF_Q15[0], 1);
  for (int k = 0; k < D - 1; ++k) {
    const auto next = numerator / std::max<opus_int32>(pNLSF_Q15[k + 1] - pNLSF_Q15[k], 1);
    pNLSFW_Q_OUT[k] = static_cast<opus_int16>(std::min(inverse_gap + next, 0x7FFF));
    inverse_gap = next;
  }
  const auto last = numerator / std::max<opus_int32>((1 << 15) - pNLSF_Q15[D - 1], 1);
  pNLSFW_Q_OUT[D - 1] = static_cast<opus_int16>(std::min(inverse_gap + last, 0x7FFF));
}

constexpr std::array<opus_int16, 3> silk_resampler_up2_hq_0 = numeric_blob_array<opus_int16>(R"blob(06D23A8A98AB)blob");
constexpr std::array<opus_int16, 3> silk_resampler_up2_hq_1 = numeric_blob_array<opus_int16>(R"blob(1AC664A9D8F6)blob");
namespace {
constinit const std::array<opus_int16, 2 + 3 * 18 / 2> silk_Resampler_3_4_COEFS = numeric_blob_array<opus_int16>(
    R"blob(AF2AC9D5FFCF00400011FF630161FE1000A32B2756BDFFD90006005BFF5600BA0017FC8018C04DD8FFEDFFDC0066FFA7FFE80148FC490A083E25)blob");
constinit const std::array<opus_int16, 2 + 2 * 18 / 2> silk_Resampler_2_3_COEFS =
    numeric_blob_array<opus_int16>(R"blob(C787C93D00400080FF8600240136FD00024824334545000C00800012FF720120FF8BFC9F101B387B)blob");
constinit const std::array<opus_int16, 2 + 24 / 2> silk_Resampler_1_2_COEFS =
    numeric_blob_array<opus_int16>(R"blob(0268C80DFFF60027003AFFD2FFAC007800B8FEC5FDE3050415042340)blob");
constinit const std::array<opus_int16, 2 + 36 / 2> silk_Resampler_1_3_COEFS =
    numeric_blob_array<opus_int16>(R"blob(3EE6C4C6FFF300000014001A0005FFE1FFD5FFFC0041005A0007FF63FF08FFD40251062F0A340CC7)blob");
constinit const std::array<opus_int16, 2 + 36 / 2> silk_Resampler_1_4_COEFS =
    numeric_blob_array<opus_int16>(R"blob(57E4C5050003FFF2FFECFFF10002001900250019FFF0FFB9FF95FFB100320124026F03D6050805B8)blob");
constinit const std::array<opus_int16, 2 + 36 / 2> silk_Resampler_1_6_COEFS =
    numeric_blob_array<opus_int16>(R"blob(6B94C4670011000C00080001FFF6FFEAFFE2FFE0FFEA0003002C006400A800F3013D017D01AD01C7)blob");
constinit const std::array<opus_int16, 2 + 2 * 2> silk_Resampler_2_3_COEFS_LQ =
    numeric_blob_array<opus_int16>(R"blob(F513E695125929F3061F2054)blob");
constexpr std::array<std::array<opus_int16, 8 / 2>, 12> silk_resampler_frac_FIR_12 = numeric_blob_matrix<opus_int16, 4>(
    R"blob(00BDFDA8026977670075FF61FBD27408003400DDF6A86E74FFFC0211F2EA66E5FFD002F6F08C5DA5FFB00389EF755306FF9D03CCEF824766FF9503C7F08B3B27FF990380F2612EAEFFA50305F4CF225EFFB90263F7A11698FFD201A9FAA10BB4)blob");
}

[[nodiscard]] static constexpr auto silk_select_resampler_config(const int input_hz, const int output_hz) noexcept -> silk_resampler_ratio_config {
  struct ratio {
    int out, in;
    silk_resampler_ratio_config config;
  };
  const std::array<ratio, 6> ratios{{{3, 4, {18, silk_Resampler_3_4_COEFS}}, {2, 3, {18, silk_Resampler_2_3_COEFS}}, {1, 2, {24, silk_Resampler_1_2_COEFS}}, {1, 3, {36, silk_Resampler_1_3_COEFS}}, {1, 4, {36, silk_Resampler_1_4_COEFS}}, {1, 6, {36, silk_Resampler_1_6_COEFS}}}};
  for (const auto& [out, in, config] : ratios) {
    if (output_hz * in == input_hz * out) {
      return config;
    }
  }
  return {0, {}};
}

enum class silk_fir_projection {
  pcm,
  left,
  right
};

struct silk_fir_joint_scratch {
  opus_int16* left;
  opus_int16* right;
  std::array<opus_int32, silk_max_resampler_batch_size / 3> residue;
  std::array<opus_int32, silk_max_resampler_batch_size / 3> difference;
};

template <silk_fir_projection Projection>
static void silk_fir_write_joint(opus_int16* out, std::uint64_t packed, opus_int32 odd,
                                 silk_fir_joint_scratch& scratch) noexcept {
  constexpr opus_int64 unit = opus_int64{1} << 22;
  constexpr std::uint64_t residue_mask = (std::uint64_t{1} << 23) - 1;
  const auto even_Q6 = static_cast<opus_int32>(std::bit_cast<opus_int64>(packed) >> 21);
  const auto fraction = static_cast<opus_int32>(packed & ((std::uint64_t{1} << 21) - 1));
  const auto exact_even = static_cast<opus_int64>(even_Q6) * (1 << 16) + fraction;
  const auto clip_native = [](opus_int64 value) noexcept {
    return std::clamp(value, -32768 * unit, 32767 * unit);
  };
  const auto p0 = clip_native(exact_even);
  const auto p1 = clip_native(exact_even + odd);
  const auto original_even = rounded_rshift_to_int16<6>(even_Q6);
  const auto index = static_cast<std::size_t>(out - (Projection == silk_fir_projection::left ? scratch.left : scratch.right));
  if constexpr (Projection == silk_fir_projection::left) {
    scratch.residue[index] = static_cast<opus_int32>(static_cast<std::uint64_t>(p0 - original_even * unit) & residue_mask);
    scratch.difference[index] = std::bit_cast<opus_int32>(static_cast<opus_uint32>(p1 - p0));
    *out = original_even;
  } else {
    const auto left_even = scratch.left[index];
    const auto left_p0 = left_even * unit + ((scratch.residue[index] ^ (1 << 22)) - (1 << 22));
    const auto left_p1 = left_p0 + scratch.difference[index];
    const auto project = [](opus_int64 sum) noexcept {
      return saturate_int16_from_int32(static_cast<opus_int32>((sum + unit) >> 23));
    };
    const auto old_mid = rounded_rshift(left_even + static_cast<opus_int32>(original_even), 1);
    const auto old_side = rounded_rshift_to_int16<1>(left_even - static_cast<opus_int32>(original_even));
    scratch.left[index] = saturate_int16_from_int32(old_mid + project(left_p1 + p1) - project(left_p0 + p0));
    *out = saturate_int16_from_int32(old_side + project(left_p1 - p1) - project(left_p0 - p0));
  }
}

template <bool CorrectThird, silk_fir_projection Projection = silk_fir_projection::pcm>
static void silk_resampler_private_down_FIR(silk_resampler_state_struct* S, opus_int16 out[], const opus_int16 in[], opus_int32 inLen, silk_fir_joint_scratch* joint = nullptr);
static void silk_resampler_private_AR2(opus_int32 S[], opus_int32 out_Q8[], const opus_int16 in[], const opus_int16 A_Q14[], opus_int32 len);
constexpr std::array<std::array<opus_uint8, 3>, 6> delay_matrix_enc =
    numeric_blob_matrix<opus_uint8, 3>(R"blob(06000300070300010A000206120A0C00002C)blob");
constexpr std::array<std::array<opus_uint8, 6>, 3> delay_matrix_dec =
    numeric_blob_matrix<opus_uint8, 6>(R"blob(04000200000000090407040400030C070707)blob");
[[nodiscard]] constexpr auto silk_resampler_rate_index(opus_int32 hz) noexcept -> int {
  return std::min(5, (((hz >> 12) - (hz > 16000)) >> (hz > 24000)) - 1);
}

[[nodiscard]] static constexpr auto silk_resampler_exact_third(const silk_resampler_state_struct& S) noexcept -> bool {
  return S.resampler_function == 3 && S.FIR_Order == 36 && S.invRatio_Q16 == (3 << 16);
}

void silk_resampler_init(silk_resampler_state_struct* S, opus_int32 Fs_Hz_in, opus_int32 Fs_Hz_out, int forEnc) {
  zero_object(*S);
  const int in_index = silk_resampler_rate_index(Fs_Hz_in);
  const int out_index = silk_resampler_rate_index(Fs_Hz_out);
  S->inputDelay = forEnc ? delay_matrix_enc[in_index][out_index] : delay_matrix_dec[in_index][out_index];
  S->Fs_in_kHz = (static_cast<opus_int32>((Fs_Hz_in) / (1000)));
  S->Fs_out_kHz = (static_cast<opus_int32>((Fs_Hz_out) / (1000)));
  if (Fs_Hz_out > Fs_Hz_in) {
    S->resampler_function = Fs_Hz_out == Fs_Hz_in * 2 ? 1 : 2;
  } else if (Fs_Hz_out < Fs_Hz_in) {
    S->resampler_function = (3);
    const auto config = silk_select_resampler_config(Fs_Hz_in, Fs_Hz_out);
    S->FIR_Order = config.fir_order;
    S->Coefs = config.coefs.data();
  }
  const int up2x = S->resampler_function == 2;
  S->invRatio_Q16 = wrap_shift_left(wrap_shift_left(Fs_Hz_in, 14 + up2x) / Fs_Hz_out, 2);
  for (; multiply_q16(S->invRatio_Q16, Fs_Hz_out) < wrap_shift_left(Fs_Hz_in, up2x); ++S->invRatio_Q16) {}
}

void silk_resampler(silk_resampler_state_struct* S, opus_int16 out[], const opus_int16 in[], opus_int32 inLen) {
  const auto filter = [S, exact_third = silk_resampler_exact_third(*S)](opus_int16* o, const opus_int16* i, opus_int32 n) {
    switch (S->resampler_function) {
    case 1:
      return silk_resampler_private_up2_HQ(S->sIIR, o, i, n);
    case 2:
      return silk_resampler_private_IIR_FIR(S, o, i, n, S->Fs_in_kHz * 10);
    case 3:
      return exact_third ? silk_resampler_private_down_FIR<true>(S, o, i, n) : silk_resampler_private_down_FIR<false>(S, o, i, n);
    default:
      std::memcpy(o, i, static_cast<std::size_t>(n * sizeof(opus_int16)));
    }
  };
  silk_resampler_segments(*S, in, inLen, [&](const opus_int16* delayed, const opus_int16* rest) {
    filter(out, delayed, S->Fs_in_kHz);
    filter(&out[S->Fs_out_kHz], rest, inLen - S->Fs_in_kHz);
  });
}

template <std::size_t Capacity, int Stride = 1, opus_int32 Remainder = 0, typename T, typename Process>
static void silk_resampler_batches(T* history, int order, const opus_int16* in, opus_int32 inLen, opus_int32 batch, Process&& process) {
  std::array<T, Capacity> buf;
  std::memcpy(buf.data(), history, static_cast<std::size_t>(order * sizeof(T)));
  for (opus_int32 nSamplesIn = 0; inLen > Remainder; in += nSamplesIn) {
    nSamplesIn = std::min(inLen, batch);
    process(buf.data(), in, nSamplesIn);
    inLen -= nSamplesIn;
    std::memcpy(inLen > Remainder ? buf.data() : history, buf.data() + Stride * nSamplesIn, static_cast<std::size_t>(order * sizeof(T)));
  }
}

static void silk_resampler_down2_3(opus_int32* S, opus_int16* out, const opus_int16* in, opus_int32 inLen) {
  silk_resampler_batches<(10 * 48) + 4>(S, 4, in, inLen, 10 * 48, [&](opus_int32* buf, const opus_int16* batch, opus_int32 nSamplesIn) {
    silk_resampler_private_AR2(&S[4], buf + 4, batch, silk_Resampler_2_3_COEFS_LQ.data(), nSamplesIn);
    auto* buf_ptr = buf;
    for (opus_int32 counter = nSamplesIn; counter > 2; counter -= 3, buf_ptr += 3) {
      auto res_Q6 = silk_mul_wb(buf_ptr[0], silk_Resampler_2_3_COEFS_LQ[2]);
      res_Q6 = silk_mla_wb(res_Q6, buf_ptr[1], silk_Resampler_2_3_COEFS_LQ[3]);
      const auto shared_Q6 = silk_mul_wb(buf_ptr[2], silk_Resampler_2_3_COEFS_LQ[5]);
      res_Q6 = wrap_add(res_Q6, shared_Q6);
      res_Q6 = silk_mla_wb(res_Q6, buf_ptr[3], silk_Resampler_2_3_COEFS_LQ[4]);
      *out++ = rounded_rshift_to_int16<6>(res_Q6);
      res_Q6 = silk_mul_wb(buf_ptr[1], silk_Resampler_2_3_COEFS_LQ[4]);
      res_Q6 = wrap_add(res_Q6, shared_Q6);
      res_Q6 = silk_mla_wb(res_Q6, buf_ptr[3], silk_Resampler_2_3_COEFS_LQ[3]);
      res_Q6 = silk_mla_wb(res_Q6, buf_ptr[4], silk_Resampler_2_3_COEFS_LQ[2]);
      *out++ = rounded_rshift_to_int16<6>(res_Q6);
    }
  });
}

static void silk_resampler_private_AR2(opus_int32 S[], opus_int32 out_Q8[], const opus_int16 in[], const opus_int16 A_Q14[], opus_int32 len) {
  for (opus_int32 k = 0; k < len; ++k) {
    auto out32 = wrap_add(S[0], wrap_shift_left(in[k], 8));
    out_Q8[k] = out32;
    out32 = wrap_shift_left(out32, 2);
    S[0] = silk_mla_wb(S[1], out32, A_Q14[0]);
    S[1] = silk_mul_wb(out32, A_Q14[1]);
  }
}

namespace {
constexpr auto silk_resampler_frac_FIR_packed = [] {
  std::array<std::array<opus_int16, 8>, 12> rows{};
  for (std::size_t phase = 0; phase < rows.size(); ++phase)
    for (std::size_t tap = 0; tap < 4; ++tap) {
      rows[phase][tap] = silk_resampler_frac_FIR_12[phase][tap];
      rows[phase][4 + tap] = silk_resampler_frac_FIR_12[11 - phase][3 - tap];
    }
  return rows;
}();
static_assert([] {
  for (const auto& row : silk_resampler_frac_FIR_packed) {
    opus_int64 bound = 0;
    for (const auto coefficient : row)
      bound += coefficient < 0 ? -coefficient : coefficient;
    if (bound * 32768 > opus_int32_max)
      return false;
  }
  return true;
}());
}

template <int Order, bool CorrectThird = false, silk_fir_projection Projection = silk_fir_projection::pcm>
static auto silk_resampler_down_FIR_kernel(opus_int16* out, const opus_int32* buf, const opus_int16* FIR_Coefs, int FIR_Fracs, opus_int32 max_index_Q16, opus_int32 index_increment_Q16, silk_fir_joint_scratch* joint = nullptr) noexcept -> opus_int16* {
  constexpr int half = Order / 2;
  constexpr auto project = Projection != silk_fir_projection::pcm;
  using accumulator = std::conditional_t<project, std::uint64_t, opus_int32>;
  constexpr std::uint64_t fraction_mask = 0xffff;
  static_assert(!project || (CorrectThird && Order == 36 && half * fraction_mask < (1 << 21)));
  const auto add_pair = [](accumulator sum, opus_int32 pair, opus_int16 coefficient) noexcept -> accumulator {
    if constexpr (project) {
      const auto product = static_cast<std::uint64_t>(static_cast<opus_int64>(pair) * coefficient);
      return sum + (((product & ~fraction_mask) << 5) | (product & fraction_mask));
    } else {
      return silk_mla_wb(sum, pair, coefficient);
    }
  };
  const auto emit = [&](accumulator sum, const opus_int32* history) noexcept {
    if constexpr (CorrectThird) {
      const auto odd_Q8 = history[16] - history[19] + 3 * (history[18] - history[17]);
      if constexpr (project) {
        silk_fir_write_joint<Projection>(out, sum, odd_Q8, *joint);
      } else {
        *out = rounded_rshift_to_int16<6>(sum + (odd_Q8 >> 16));
      }
    } else {
      *out = rounded_rshift_to_int16<6>(sum);
    }
    ++out;
  };
  for (opus_int32 index_Q16 = 0; index_Q16 < max_index_Q16; index_Q16 += index_increment_Q16) {
    const auto* buf_ptr = buf + (index_Q16 >> 16);
    accumulator res_Q6 = 0;
    if constexpr (Order == 18) {
      const opus_int32 interpol_ind = static_cast<opus_int32>(((index_Q16 & 0xFFFF) * static_cast<opus_int64>(FIR_Fracs)) >> 16);
      const auto* leading = FIR_Coefs + half * interpol_ind;
      const auto* trailing = FIR_Coefs + half * (FIR_Fracs - 1 - interpol_ind);
      for (int tap = 0; tap < half; ++tap) {
        res_Q6 = silk_mla_wb(res_Q6, buf_ptr[tap], leading[tap]);
        res_Q6 = silk_mla_wb(res_Q6, buf_ptr[Order - 1 - tap], trailing[tap]);
      }
    } else {
      const opus_int32 next_index_Q16 = index_Q16 + index_increment_Q16;
      if (next_index_Q16 < max_index_Q16) {
        const auto* next_ptr = buf + (next_index_Q16 >> 16);
        accumulator res2_Q6 = 0;
        for (int tap = 0; tap < half; ++tap) {
          res_Q6 = add_pair(res_Q6, buf_ptr[tap] + buf_ptr[Order - 1 - tap], FIR_Coefs[tap]);
          res2_Q6 = add_pair(res2_Q6, next_ptr[tap] + next_ptr[Order - 1 - tap], FIR_Coefs[tap]);
        }
        emit(res_Q6, buf_ptr);
        emit(res2_Q6, next_ptr);
        index_Q16 = next_index_Q16;
        continue;
      }
      for (int tap = 0; tap < half; ++tap) {
        res_Q6 = add_pair(res_Q6, buf_ptr[tap] + buf_ptr[Order - 1 - tap], FIR_Coefs[tap]);
      }
    }
    emit(res_Q6, buf_ptr);
  }
  return out;
}

template <bool CorrectThird, silk_fir_projection Projection>
static void silk_resampler_private_down_FIR(silk_resampler_state_struct* S, opus_int16 out[], const opus_int16 in[], opus_int32 inLen, silk_fir_joint_scratch* joint) {
  const auto* FIR_Coefs = &S->Coefs[2];
  const opus_int32 index_increment_Q16 = S->invRatio_Q16;
  constexpr auto capacity = std::size_t{silk_max_resampler_batch_size + silk_max_resampler_fir_order};
  silk_resampler_batches<capacity, 1, 1>(S->sFIR.i32, S->FIR_Order, in, inLen, S->Fs_in_kHz * 10, [&](opus_int32* buf, const opus_int16* batch, opus_int32 nSamplesIn) {
    silk_resampler_private_AR2(S->sIIR, buf + S->FIR_Order, batch, S->Coefs, nSamplesIn);
    const opus_int32 max_index_Q16 = wrap_shift_left(nSamplesIn, 16);
    const auto kernel = [&]<int Order, bool Third = false>(const opus_int32 increment_Q16, const int fir_fracs = 1) noexcept {
      out = silk_resampler_down_FIR_kernel<Order, Third, Projection>(out, buf, FIR_Coefs, fir_fracs, max_index_Q16, increment_Q16, joint);
    };
    if constexpr (CorrectThird) {
      kernel.template operator()<36, true>(3 << 16);
    } else if (S->FIR_Order == 18) {
      kernel.template operator()<18>(index_increment_Q16, S->Coefs == silk_Resampler_3_4_COEFS.data() ? 3 : 2);
    } else if (S->FIR_Order == 24) {
      kernel.template operator()<24>(index_increment_Q16);
    } else {
      kernel.template operator()<36>(index_increment_Q16);
    }
  });
}

static void silk_resampler_joint(silk_resampler_state_struct& left, silk_resampler_state_struct& right, opus_int16* left_out,
                                 opus_int16* right_out, const opus_int16* in, opus_int32 samples) {
  const auto* right_in = in + samples;
  silk_resampler_segments(left, in, samples, [&](const opus_int16* left_head, const opus_int16*) {
    silk_resampler_segments(right, right_in, samples, [&](const opus_int16* right_head, const opus_int16*) {
      silk_fir_joint_scratch scratch;
      for (opus_int32 done = 0, chunk = left.Fs_in_kHz; done < samples; done += chunk, chunk = std::min<opus_int32>(left.Fs_in_kHz * 10, samples - done)) {
        scratch.left = left_out + done / 3;
        scratch.right = right_out + done / 3;
        silk_resampler_private_down_FIR<true, silk_fir_projection::left>(&left, scratch.left, done ? in + done - left.inputDelay : left_head, chunk, &scratch);
        silk_resampler_private_down_FIR<true, silk_fir_projection::right>(&right, scratch.right, done ? right_in + done - right.inputDelay : right_head, chunk, &scratch);
      }
    });
  });
}

#if defined(OPUSCPP_SIMD_NEON)
template <bool AdvanceThird>
static int silk_interpolate_four_neon(opus_int16* out, const opus_int16* input, int count, const opus_int16* first,
                                      const opus_int16* second, const opus_int16* third) noexcept {
  constexpr int stride = AdvanceThird ? 2 : 1;
  const auto round = [](int32x4_t sum) {
    const auto shifted = vrshrq_n_s32(sum, 15);
    return vmovn_s32(vmaxq_s32(vdupq_n_s32(-32768), vminq_s32(vdupq_n_s32(32767), shifted)));
  };
  int i = 0;
  for (; i + 3 < count; i += 4) {
    auto a = vdupq_n_s32(0), b = a, c = a;
    const auto* head = input + stride * i;
    for (int tap = 0; tap < 8; ++tap) {
      if constexpr (AdvanceThird) {
        const auto rows = vld2_s16(head + tap);
        a = vmlal_n_s16(a, rows.val[0], first[tap]);
        b = vmlal_n_s16(b, rows.val[0], second[tap]);
        c = vmlal_n_s16(c, rows.val[1], third[tap]);
      } else {
        const auto row = vld1_s16(head + tap);
        a = vmlal_n_s16(a, row, first[tap]);
        b = vmlal_n_s16(b, row, second[tap]);
        c = vmlal_n_s16(c, row, third[tap]);
      }
    }
    const int16x4x3_t result{{round(a), round(b), round(c)}};
    vst3_s16(out + 3 * i, result);
  }
  return i;
}
#endif

#if defined(OPUSCPP_SIMD_AVX2)
template <bool AdvanceThird>
static int silk_interpolate_eight_avx2(opus_int16* out, const opus_int16* input, int count) noexcept {
  static constexpr auto masks = [] {
    std::array<std::array<std::array<unsigned char, 16>, 3>, 3> result{};
    for (int block = 0; block < 3; ++block) {
      for (int phase = 0; phase < 3; ++phase) {
        result[block][phase].fill(0x80);
        for (int lane = 0; lane < 8; ++lane) {
          const int output_index = 8 * block + lane;
          if (output_index % 3 == phase) {
            result[block][phase][2 * lane] = static_cast<unsigned char>(2 * (output_index / 3));
            result[block][phase][2 * lane + 1] = static_cast<unsigned char>(2 * (output_index / 3) + 1);
          }
        }
      }
    }
    return result;
  }();
  int i = 0;
  for (; i + 8 <= count; i += 8) {
    __m128i a, b, c;
    if constexpr (AdvanceThird) {
      const auto dot = [](const opus_int16* window, const auto& weights) {
        auto sum = _mm256_setzero_si256();
        for (int pair = 0; pair < 4; ++pair) {
          const auto samples = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(window + 2 * pair));
          const auto coeffs = _mm256_set1_epi32(std::bit_cast<opus_int32>(std::array{weights[2 * pair], weights[2 * pair + 1]}));
          sum = _mm256_add_epi32(sum, _mm256_madd_epi16(samples, coeffs));
        }
        const auto rounded = _mm256_srai_epi32(_mm256_add_epi32(_mm256_srai_epi32(sum, 14), _mm256_set1_epi32(1)), 1);
        return _mm_packs_epi32(_mm256_castsi256_si128(rounded), _mm256_extracti128_si256(rounded, 1));
      };
      const auto* window = input + 2 * i;
      a = dot(window, silk_resampler_frac_FIR_packed[0]);
      b = dot(window, silk_resampler_frac_FIR_packed[8]);
      c = dot(window + 1, silk_resampler_frac_FIR_packed[4]);
    } else {
      struct SamplePairs {
        __m256i lanes[4];
      };
      alignas(32) static constexpr auto pair_masks = [] {
        std::array<std::array<unsigned char, 32>, 4> result{};
        for (int pair = 0; pair < 4; ++pair) {
          for (int half = 0; half < 2; ++half) {
            const int start = 2 * (pair & 1) + (half == 1 && pair >= 2 ? 1 : 0);
            for (int lane = 0; lane < 4; ++lane) {
              const int base = 16 * half + 4 * lane;
              const int first = start + lane;
              result[pair][base] = static_cast<unsigned char>(2 * first);
              result[pair][base + 1] = static_cast<unsigned char>(2 * first + 1);
              result[pair][base + 2] = static_cast<unsigned char>(2 * (first + 1));
              result[pair][base + 3] = static_cast<unsigned char>(2 * (first + 1) + 1);
            }
          }
        }
        return result;
      }();
      const auto dot_pairs = [](const SamplePairs& sample_pairs, const auto& weights) {
        auto sum = _mm256_setzero_si256();
        for (int pair = 0; pair < 4; ++pair) {
          const auto coeffs = _mm256_set1_epi32(std::bit_cast<opus_int32>(std::array{weights[2 * pair], weights[2 * pair + 1]}));
          sum = _mm256_add_epi32(sum, _mm256_madd_epi16(sample_pairs.lanes[pair], coeffs));
        }
        const auto rounded = _mm256_srai_epi32(_mm256_add_epi32(_mm256_srai_epi32(sum, 14), _mm256_set1_epi32(1)), 1);
        return _mm_packs_epi32(_mm256_castsi256_si128(rounded), _mm256_extracti128_si256(rounded, 1));
      };
      const auto* window = input + i;
      const auto v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(window));
      const auto v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(window + 4));
      const auto v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(window + 7));
      const auto base0 = _mm256_set_m128i(v1, v0);
      const auto base1 = _mm256_set_m128i(v2, v1);
      SamplePairs primary{};
      for (int pair = 0; pair < 4; ++pair) {
        const auto mask = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pair_masks[pair].data()));
        primary.lanes[pair] = _mm256_shuffle_epi8(pair < 2 ? base0 : base1, mask);
      }
      a = dot_pairs(primary, silk_resampler_frac_FIR_packed[0]);
      b = dot_pairs(primary, silk_resampler_frac_FIR_packed[4]);
      c = dot_pairs(primary, silk_resampler_frac_FIR_packed[8]);
    }
    const auto store = [&]<int Block>() {
      const auto permute = [&](auto values, int phase) {
        return _mm_shuffle_epi8(values, _mm_loadu_si128(reinterpret_cast<const __m128i*>(masks[Block][phase].data())));
      };
      const auto interleaved = _mm_or_si128(_mm_or_si128(permute(a, 0), permute(b, 1)), permute(c, 2));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 3 * i + 8 * Block), interleaved);
    };
    store.template operator()<0>();
    store.template operator()<1>();
    store.template operator()<2>();
  }
  return i;
}
#endif

static auto silk_resampler_private_IIR_FIR_INTERPOL(opus_int16* out, opus_int16* buf, opus_int32 max_index_Q16, opus_int32 index_increment_Q16) noexcept -> opus_int16* {
#if defined(OPUSCPP_HAS_SIMD)
  constexpr int index_per_pair = 1 << 17;
  const auto interpolate = [&]<bool AdvanceThird>() noexcept {
    constexpr int stride = AdvanceThird ? 2 : 1;
    const auto* first = silk_resampler_frac_FIR_packed[0].data();
    const auto* second = silk_resampler_frac_FIR_packed[AdvanceThird ? 8 : 4].data();
    const auto* third = silk_resampler_frac_FIR_packed[AdvanceThird ? 4 : 8].data();
    const opuscpp_simd::FirThreePhases phases(first, second, third);
    const int input_count = max_index_Q16 / (stride << 16);
    int input = 0;
#if defined(OPUSCPP_SIMD_NEON)
    input = silk_interpolate_four_neon<AdvanceThird>(out, buf, input_count, first, second, third);
#elif defined(OPUSCPP_SIMD_AVX2)
    input = silk_interpolate_eight_avx2<AdvanceThird>(out, buf, input_count);
#endif
    out += 3 * input;
    for (; input < input_count; ++input) {
      for (const auto dot : phases.template operator()<AdvanceThird>(buf + stride * input))
        *out++ = rounded_rshift_to_int16<15>(dot);
    }
    return out;
  };
  if (max_index_Q16 > 0 && max_index_Q16 <= silk_max_frame_length * index_per_pair && max_index_Q16 % index_per_pair == 0) {
    if (index_increment_Q16 == 43691)
      return interpolate.template operator()<true>();
    if (index_increment_Q16 == 21846)
      return interpolate.template operator()<false>();
  }
#endif
  for (opus_int32 index_Q16 = 0; index_Q16 < max_index_Q16; index_Q16 += index_increment_Q16) {
    const auto* buf_ptr = &buf[index_Q16 >> 16];
    const auto& weights = silk_resampler_frac_FIR_packed[((index_Q16 & 0xFFFF) * 12) >> 16];
    opus_int32 res_Q15 = 0;
    for (std::size_t tap = 0; tap < weights.size(); ++tap)
      res_Q15 += static_cast<opus_int32>(buf_ptr[tap]) * weights[tap];
    *out++ = rounded_rshift_to_int16<15>(res_Q15);
  }
  return out;
}

template <int MaxBatch>
static void silk_resampler_private_IIR_FIR(silk_resampler_state_struct* S, opus_int16 out[], const opus_int16 in[], opus_int32 inLen, opus_int32 batch) {
  const opus_int32 index_increment_Q16 = S->invRatio_Q16;
  silk_resampler_batches<2 * MaxBatch + 8, 2>(S->sFIR.i16, 8, in, inLen, batch, [&](opus_int16* buf, const opus_int16* batch_in, opus_int32 nSamplesIn) {
    silk_resampler_private_up2_HQ(S->sIIR, buf + 8, batch_in, nSamplesIn);
    const opus_int32 max_index_Q16 = wrap_shift_left(nSamplesIn, 16 + 1);
    out = silk_resampler_private_IIR_FIR_INTERPOL(out, buf, max_index_Q16, index_increment_Q16);
  });
}

static void silk_resampler_private_up2_HQ(opus_int32* S, opus_int16* out, const opus_int16* in, opus_int32 len) {
  if (len <= 0) {
    return;
  }
#if defined(OPUSCPP_HAS_SIMD)
  const auto before = std::less<const opus_int16*>{};
  if (!before(out, in + len) || !before(in, out + 2 * static_cast<std::ptrdiff_t>(len))) {
    opuscpp_simd::resampler_up2_hq(S, out, in, len, silk_resampler_up2_hq_0, silk_resampler_up2_hq_1);
    return;
  }
#endif
  for (int branch = 0; branch < 2; ++branch) {
    const auto& coefs = branch ? silk_resampler_up2_hq_1 : silk_resampler_up2_hq_0;
    auto* state = S + 3 * branch;
    for (opus_int32 k = 0; k < len; ++k) {
      opus_int32 value = wrap_shift_left(in[k], 10);
      for (int stage = 0; stage < 3; ++stage) {
        const auto delta = value - state[stage];
        const auto product = (delta * static_cast<opus_int64>(coefs[stage])) >> 16;
        const auto scaled = static_cast<opus_int32>(stage == 2 ? delta + product : product);
        const auto output = state[stage] + scaled;
        state[stage] = value + scaled;
        value = output;
      }
      out[2 * k + branch] = rounded_rshift_to_int16<10>(value);
    }
  }
}

constexpr std::array<opus_int16, 6> sigm_LUT_slope_Q10{237, 153, 73, 30, 12, 7};
constexpr std::array<opus_int16, 6> sigm_LUT_pos_Q15{16384, 23955, 28861, 31213, 32178, 32548};
constexpr std::array<opus_int16, 6> sigm_LUT_neg_Q15{16384, 8812, 3906, 1554, 589, 219};
int silk_sigm_Q15(int in_Q5) {
  const bool negative = in_Q5 < 0;
  if (negative) {
    in_Q5 = -in_Q5;
  }
  if (in_Q5 >= 6 * 32) {
    return negative ? 0 : 32767;
  }
  const int index = in_Q5 >> 5;
  const int delta = sigm_LUT_slope_Q10[index] * (in_Q5 & 0x1F);
  return negative ? sigm_LUT_neg_Q15[index] - delta : sigm_LUT_pos_Q15[index] + delta;
}

template <std::totally_ordered T, bool Increasing> static inline void silk_insertion_sort_top_k(T* a, int* idx, const int L, const int K) {
  for (int i = 0; i < K; ++i)
    idx[i] = i;
  for (int i = 1; i < L; ++i) {
    const T value = a[i];
    const int insert_at = std::min(i, K - 1);
    if (i >= K && !(Increasing ? value < a[insert_at] : value > a[insert_at]))
      continue;
    int j = insert_at;
    while (j > 0 && (Increasing ? value < a[j - 1] : value > a[j - 1])) {
      a[j] = a[j - 1];
      idx[j] = idx[j - 1];
      --j;
    }
    a[j] = value;
    idx[j] = i;
  }
}

[[nodiscard]] static auto silk_stereo_frac_q16(const std::array<opus_int32, 4>& amp_Q0) noexcept -> opus_int32 {
  const auto ratio_Q14 = [&](int band) {
    return std::clamp<opus_int32>(silk_DIV32_varQ(amp_Q0[2 * band + 1], std::max(amp_Q0[2 * band], opus_int32{1}), 14), 0, 32767);
  };
  return std::min<opus_int32>(ratio_Q14(1) + 3 * ratio_Q14(0), 1 << 16);
}

static opus_int32 silk_stereo_find_predictor(const opus_int16 x[], const opus_int16 y[], std::span<opus_int32, 2> mid_res_amp_Q0, std::span<opus_int32, 2> current_amp_Q0, int length, int smooth_coef_Q16) {
  int scale1, scale2;
  opus_int32 nrgx, nrgy;
  silk_sum_sqr_shift(&nrgx, &scale1, x, length);
  silk_sum_sqr_shift(&nrgy, &scale2, y, length);
  const bool zero_mid_energy = nrgx == 0;
  int scale = std::max(scale1, scale2);
  scale += scale & 1;
  nrgy >>= scale - scale2;
  nrgx = std::max(nrgx >> (scale - scale1), 1);
  const opus_int32 corr = silk_inner_prod_aligned_scale(std::span<const opus_int16>{x, static_cast<std::size_t>(length)},
                                                        std::span<const opus_int16>{y, static_cast<std::size_t>(length)}, scale);
  const opus_int32 pred_Q13 = std::clamp(silk_DIV32_varQ(corr, nrgx, 13), -(1 << 14), 1 << 14);
  const opus_int32 pred2_Q10 = silk_mul_wb(pred_Q13, pred_Q13);
  smooth_coef_Q16 = std::max(smooth_coef_Q16, std::abs(pred2_Q10));
  scale >>= 1;
  current_amp_Q0[0] = zero_mid_energy ? 0 : wrap_shift_left(silk_SQRT_APPROX(nrgx), scale);
  nrgy = wrap_subtract(nrgy, wrap_shift_left(silk_mul_wb(corr, pred_Q13), 4));
  nrgy = wrap_add(nrgy, wrap_shift_left(silk_mul_wb(nrgx, pred2_Q10), 6));
  current_amp_Q0[1] = wrap_shift_left(silk_SQRT_APPROX(nrgy), scale);
  const bool first_frame = mid_res_amp_Q0[0] == 0 && mid_res_amp_Q0[1] == 0;
  for (int i = 0; i < 2; ++i) {
    mid_res_amp_Q0[i] = first_frame ? current_amp_Q0[i] : silk_mla_wb(mid_res_amp_Q0[i], current_amp_Q0[i] - mid_res_amp_Q0[i], smooth_coef_Q16);
  }
  return pred_Q13;
}

static void silk_stereo_quant_pred(std::span<opus_int32, 2> pred_Q13, silk_stereo_pred_indices& ix) {
  for (int n = 0; n < 2; ++n) {
    int best = 0;
    auto err_min_Q13 = 0x7FFFFFFF;
    for (int k = 0; k < 5 * (16 - 1); ++k) {
      const auto err_Q13 = std::abs(pred_Q13[n] - silk_stereo_pred_level_q13(k / 5, k % 5));
      if (err_Q13 >= err_min_Q13) {
        break;
      }
      err_min_Q13 = err_Q13;
      best = k;
    }
    ix[n] = {static_cast<opus_int8>(best / 5 % 3), static_cast<opus_int8>(best % 5), static_cast<opus_int8>(best / 15)};
  }
  silk_stereo_dequant_pred(ix, pred_Q13.data());
}

void silk_stereo_LR_to_MS(stereo_enc_state* state, opus_int16 x1[], opus_int16 x2[], silk_stereo_pred_indices& ix, opus_uint8* mid_only_flag, opus_int32 mid_side_rates_bps[], opus_int32 total_rate_bps, int prev_speech_act_Q8, bool allow_low_activity_collapse, int toMono, int preserve_stereo, int fs_kHz, int frame_length, bool projected) {
  if (!projected) {
    for (int n = 0; n < frame_length; n++) {
      const opus_int32 left = x1[n], right = x2[n];
      x1[n] = static_cast<opus_int16>(rounded_rshift(left + right, 1));
      x2[n] = rounded_rshift_to_int16<1>(left - right);
    }
  }
  const std::array<opus_int16*, 2> mid_side{&x1[-2], &x2[-2]};
  std::array<std::array<std::array<opus_int16, silk_max_frame_length>, 2>, 2> bands;
  for (int channel = 0; channel < 2; ++channel) {
    const opus_int16* source = mid_side[channel];
    silk_stereo_swap_history(channel ? state->sSide : state->sMid, mid_side[channel], frame_length);
    for (int index = 0; index < frame_length; ++index) {
      const auto sum = rounded_rshift(source[index] + static_cast<opus_int32>(source[index + 2]) + wrap_shift_left(source[index + 1], 1), 2);
      bands[0][channel][index] = sum;
      bands[1][channel][index] = source[index + 1] - sum;
    }
  }
  const bool is10msFrame = frame_length == 10 * fs_kHz;
  const opus_int32 smooth_coef_Q16 = silk_mul_wb(prev_speech_act_Q8 * prev_speech_act_Q8, is10msFrame ? 328 : 655);
  std::array<opus_int32, 4> current_amp_Q0;
  opus_int32 pred_Q13[2];
  for (int band = 0; band < 2; ++band) {
    pred_Q13[band] = silk_stereo_find_predictor(bands[band][0].data(), bands[band][1].data(), std::span<opus_int32, 2>{state->mid_side_amp_Q0.data() + 2 * band, 2},
                                                std::span<opus_int32, 2>{current_amp_Q0.data() + 2 * band, 2}, frame_length, smooth_coef_Q16);
  }
  const opus_int32 frac_Q16 = silk_stereo_frac_q16(state->mid_side_amp_Q0);
  total_rate_bps = std::max(total_rate_bps - (is10msFrame ? 1200 : 600), 1);
  const opus_int32 min_mid_rate_bps = 2000 + fs_kHz * 600;
  const opus_int32 frac_3_Q16 = 3 * frac_Q16;
  const opus_int32 mid_rate_bps = silk_DIV32_varQ(total_rate_bps, (13 << 16) + frac_3_Q16, 16 + 3);
  mid_side_rates_bps[0] = std::max(mid_rate_bps, min_mid_rate_bps);
  mid_side_rates_bps[1] = total_rate_bps - mid_side_rates_bps[0];
  opus_int32 width_Q14 = std::clamp<opus_int32>(mid_rate_bps < min_mid_rate_bps ? silk_DIV32_varQ(wrap_shift_left(mid_side_rates_bps[1], 1) - min_mid_rate_bps,
                                                                                                  silk_mul_wb((1 << 16) + frac_3_Q16, min_mid_rate_bps), 14 + 2)
                                                                                : 1 << 14,
                                                0, 1 << 14);
  state->smth_width_Q14 = static_cast<opus_int16>(silk_mla_wb(state->smth_width_Q14, width_Q14 - state->smth_width_Q14, smooth_coef_Q16));
  const bool was_mid_only = state->width_prev_Q14 == 0;
  const auto residual_is_small = [&]() {
    const auto threshold = was_mid_only ? fixed_q<14>(0.05) : fixed_q<14>(0.02);
    if (silk_mul_wb(frac_Q16, state->smth_width_Q14) >= threshold)
      return false;
    return silk_mul_wb(silk_stereo_frac_q16(current_amp_Q0), state->smth_width_Q14) < threshold;
  };
  const bool collapse_width = !toMono && preserve_stereo != silk_preserve_stereo_force &&
                              ((allow_low_activity_collapse && prev_speech_act_Q8 < 32 && total_rate_bps > 20000 && total_rate_bps < 28000) ||
                               8 * total_rate_bps < (was_mid_only ? 13 : 12) * min_mid_rate_bps ||
                               residual_is_small());
  width_Q14 = toMono ? 0 : !collapse_width && state->smth_width_Q14 > fixed_q<14>(0.95) ? 1 << 14
                                                                                        : state->smth_width_Q14;
  pred_Q13[0] = silk_mul_i16_shift<14>(width_Q14, pred_Q13[0]);
  pred_Q13[1] = silk_mul_i16_shift<14>(width_Q14, pred_Q13[1]);
  silk_stereo_quant_pred(std::span<opus_int32, 2>{pred_Q13}, ix);
  if (collapse_width) {
    width_Q14 = 0;
    pred_Q13[0] = 0;
    pred_Q13[1] = 0;
  }
  *mid_only_flag = 0;
  if (collapse_width && was_mid_only) {
    mid_side_rates_bps[0] = total_rate_bps;
    mid_side_rates_bps[1] = 0;
    state->silent_side_len += frame_length - 8 * fs_kHz;
    *mid_only_flag = state->silent_side_len >= 5 * fs_kHz;
    if (*mid_only_flag == 1) {
      state->silent_side_len = 10000;
    }
  } else {
    state->silent_side_len = 0;
  }
  if (*mid_only_flag == 0 && mid_side_rates_bps[1] < 1) {
    mid_side_rates_bps[1] = 1;
    mid_side_rates_bps[0] = std::max(1, total_rate_bps - mid_side_rates_bps[1]);
  }
  const opus_int32 denom_Q16 = (1 << 16) / (8 * fs_kHz);
  const opus_int32 deltaw_Q24 = wrap_shift_left(silk_mul_wb(width_Q14 - state->width_prev_Q14, denom_Q16), 10);
  opus_int32 w_Q24 = wrap_shift_left(state->width_prev_Q14, 10);
  const auto side_Q8 = [&](opus_int32 side_sample, auto interpolating) {
    w_Q24 = interpolating ? w_Q24 + deltaw_Q24 : wrap_shift_left(width_Q14, 10);
    return silk_mul_wb(w_Q24, side_sample);
  };
  silk_stereo_predict_side<-1>(state->pred_prev_Q13, pred_Q13, mid_side[0], mid_side[1], fs_kHz, frame_length, side_Q8, [](int) {});
  state->width_prev_Q14 = static_cast<opus_int16>(width_Q14);
}

namespace {
template <typename T> struct max_abs_result {
  T value;
  int index;
};

template <typename T> [[nodiscard]] constexpr auto max_abs_index(std::span<const T> coefs) noexcept -> max_abs_result<T> {
  auto max_abs = T{-1};
  auto max_index = 0;
  for (auto index = 0; index < static_cast<int>(coefs.size()); ++index) {
    const auto magnitude = std::abs(coefs[index]);
    if (magnitude > max_abs) {
      max_abs = magnitude;
      max_index = index;
    }
  }
  return {max_abs, max_index};
}
}

void silk_LPC_fit(opus_int32* a_QIN, const int d) {
  constexpr int QOUT = 12, QIN = 17;
  int i = 0;
  for (; i < 10; ++i) {
    auto [maxabs, idx] = max_abs_index<opus_int32>({a_QIN, static_cast<std::size_t>(d)});
    maxabs = rounded_rshift(maxabs, QIN - QOUT);
    if (maxabs <= 0x7FFF)
      break;
    maxabs = std::min(maxabs, 163838);
    const opus_int32 chirp_Q16 = fixed_q<16>(0.999) - wrap_shift_left(maxabs - 0x7FFF, 14) / ((maxabs * (idx + 1)) >> 2);
    silk_bwexpander(a_QIN, static_cast<std::size_t>(d), chirp_Q16);
  }
  if (i == 10) {
    for (int k = 0; k < d; ++k) {
      a_QIN[k] = wrap_shift_left(rounded_rshift_to_int16<QIN - QOUT>(a_QIN[k]), QIN - QOUT);
    }
  }
}

template <std::size_t Lanes>
  requires(Lanes == 1 || Lanes == 4)
static void silk_apply_sine_windows_FLP(const std::array<float*, Lanes>& output, const std::array<const float*, Lanes>& input,
                                        const int length, const int win_type) {
  const float freq = 3.1415926536f / (length + 1);
  const float c = 2.0f - freq * freq;
  float S0 = win_type < 2 ? 0.0f : 1.0f;
  float S1 = win_type < 2 ? freq : 0.5f * c;
  for (int block_index = 0; block_index < length / 4; ++block_index) {
    const auto k = static_cast<std::size_t>(block_index * 4);
    for (std::size_t lane = 0; lane < Lanes; ++lane) {
      output[lane][k] = input[lane][k] * 0.5f * (S0 + S1);
      output[lane][k + 1] = input[lane][k + 1] * S1;
    }
    S0 = c * S1 - S0;
    for (std::size_t lane = 0; lane < Lanes; ++lane) {
      output[lane][k + 2] = input[lane][k + 2] * 0.5f * (S1 + S0);
      output[lane][k + 3] = input[lane][k + 3] * S0;
    }
    S1 = c * S0 - S1;
  }
}

template <std::size_t Lanes>
  requires(Lanes == 1 || Lanes == 4)
static void silk_prepare_analysis_windows_FLP(std::array<float*, Lanes> output, std::array<const float*, Lanes> input,
                                              const int slope_part, const int flat_part) {
  silk_apply_sine_windows_FLP<Lanes>(output, input, slope_part, 1);
  const int shift = slope_part + flat_part;
  for (std::size_t lane = 0; lane < Lanes; ++lane) {
    std::memcpy(output[lane] + slope_part, input[lane] + slope_part, static_cast<std::size_t>(flat_part) * sizeof(float));
    output[lane] += shift;
    input[lane] += shift;
  }
  silk_apply_sine_windows_FLP<Lanes>(output, input, slope_part, 2);
}

struct silk_entropy_context {
  decltype(silk_encoder_state::nb_subfr) nb_subfr = 4;
  decltype(silk_encoder_state::fs_kHz) fs_kHz = 16;
  decltype(silk_encoder_state::ec_prevLagIndex) ec_prevLagIndex = 0;
  decltype(silk_encoder_state::ec_prevSignalType) ec_prevSignalType = 0;
  decltype(silk_encoder_state::psNLSF_CB) psNLSF_CB = silk_nlsf_codebook_for_fs(16);
  decltype(silk_encoder_state::frame_length) frame_length = silk_max_frame_length;
  silk_entropy_context() = default;
  explicit silk_entropy_context(const silk_encoder_state& common) noexcept
      : nb_subfr(common.nb_subfr), fs_kHz(common.fs_kHz), ec_prevLagIndex(common.ec_prevLagIndex), ec_prevSignalType(common.ec_prevSignalType), psNLSF_CB(common.psNLSF_CB), frame_length(common.frame_length) {}
};

template <class State, class Indices>
static void silk_encode_indices_and_pulses(State* psEncC, Indices& indices, ec_enc* psRangeEnc, int condCoding,
                                           std::conditional_t<std::is_const_v<Indices>, const opus_int8, opus_int8>* pulses, bool lbrr,
                                           int zero_padding_blocks = 0) {
  const auto frame_length = psEncC->frame_length;
  if constexpr (!std::is_const_v<Indices>) {
    if (psEncC->nb_subfr != 4)
      indices.NLSFInterpCoef_Q2 = 4;
    if (indices.signalType == 2 && condCoding != 0)
      indices.LTP_scaleIndex = 0;
    std::fill(pulses + frame_length, pulses + ((frame_length + 15) & ~15), opus_int8{0});
  }
  silk_process_index_body<true>(psRangeEnc, indices, lbrr || 2 * indices.signalType + indices.quantOffsetType >= 2, condCoding,
                                psEncC->nb_subfr, psEncC->fs_kHz, psEncC->psNLSF_CB, psEncC->ec_prevLagIndex, psEncC->ec_prevSignalType);
  silk_process_pulses(psRangeEnc, std::span<const opus_int8>{pulses, static_cast<std::size_t>(frame_length)}, indices.signalType,
                      indices.quantOffsetType, zero_padding_blocks);
}

constexpr opus_uint8 silk_sealed_omitted = 0xf8;

static void store_sealed_silk_frames(silk_sealed_packet& sealed, const silk_lbrr_channel_state& source, int mask, opus_uint8 vad_code) noexcept {
  for (int frame = 0; frame < 3; ++frame) {
    if (!(mask & (1 << frame)))
      continue;
    sealed.indices[frame] = source.indices[frame];
    sealed.pulses[frame] = source.pulses[frame];
  }
  sealed.vad_code = vad_code;
}

static void capture_sealed_silk_frame(silk_lbrr_channel_state& side, int frame, const SideInfoIndices& indices,
                                      const opus_int8* pulses, const ec_enc& encoder) noexcept {
  if (frame < 0 || frame >= 3 || encoder.error)
    return;
  side.indices[frame] = indices;
  std::copy_n(pulses, silk_max_frame_length, side.pulses[frame].data());
  side.flags |= 1 << frame;
  if (frame == 2) {
    side.sealed.range = encoder.rng;
    side.sealed.bits = ec_tell(&encoder);
  }
}

[[nodiscard]] static int stage_sealed_silk_payload(std::span<unsigned char> staged, const silk_lbrr_channel_state& side, int mask,
                                                   unsigned vad_code, bool offer, opus_uint32& range) noexcept {
  ec_enc encoder;
  ec_enc_init(&encoder, staged.data(), static_cast<opus_uint32>(staged.size()));
  constexpr std::array<opus_uint8, 2> placeholder{240, 0};
  ec_enc_icdf(&encoder, 0, placeholder.data(), 8);
  if (mask)
    ec_enc_icdf(&encoder, mask - 1, silk_LBRR_flags_3_iCDF.data(), 8);
  silk_entropy_context context;
  for (int frame = 0; frame < 3; ++frame) {
    if (!(mask & (1 << frame)))
      continue;
    auto indices = side.sealed.indices[frame];
    if (offer)
      indices.signalType = std::max<opus_uint8>(indices.signalType, 1);
    const int conditional = frame > 0 && (mask & (1 << (frame - 1))) ? 2 : 0;
    silk_encode_indices_and_pulses(&context, std::as_const(indices), &encoder, conditional, side.sealed.pulses[frame].data(), true);
  }
  const int cap_bits = static_cast<int>(staged.size()) * 8;
  if (encoder.error || ec_tell(&encoder) > cap_bits)
    return 0;
  for (int frame = 0; frame < 3; ++frame) {
    silk_encode_indices_and_pulses(&context, side.indices[frame], &encoder, frame == 0 ? 0 : 2, side.pulses[frame].data(), false);
    if (encoder.error || ec_tell(&encoder) > cap_bits)
      return 0;
  }
  ec_enc_patch_initial_bits(&encoder, ((vad_code - 1U) << 1) | (mask != 0), 4);
  const int body_bytes = (ec_tell(&encoder) + 7) >> 3;
  if (encoder.error || body_bytes <= 0 || body_bytes > static_cast<int>(staged.size()))
    return 0;
  ec_enc_done(&encoder);
  if (encoder.error || encoder.end_offs != 0 || encoder.offs > static_cast<unsigned>(body_bytes))
    return 0;
  range = encoder.rng;
  return body_bytes;
}

static int replace_sealed_silk_backup(OpusEncoder* st, unsigned char* data, int bytes) noexcept {
  if (st->channels != 1 || !encoder_uses_silk(st->application))
    return bytes;
  auto* encoder = static_cast<silk_encoder*>(encoder_silk_state(st));
  if (encoder->lbrr == nullptr)
    return bytes;
  auto& side = encoder->lbrr->channels[1];
  auto& saved = side.sealed;
  const bool fec = st->use_vbr && st->silk_mode.useInBandFEC && st->silk_mode.packetLossPercentage > 0;
  const bool compatible = bytes > 2 && bytes <= 1276 && data[0] == (11 << 3) && st->rangeFinal &&
                          fec;
  const bool retain = compatible && (data[1] & 0xe0) != 0xe0;
  const bool backup_present = compatible && (data[1] & 0x10) != 0;
  const bool omit = backup_present && (saved.vad_code & silk_sealed_omitted) == silk_sealed_omitted;
  const bool offer = backup_present && !omit && saved.vad_code != 0;
  if (!retain && !offer && !omit) {
    const bool empty_packet = fec && bytes == 2 && st->rangeFinal == 0 && data[0] == (11 << 3) && data[1] == 0 &&
                              encoder->lbrr->frames_per_packet == 3 && encoder->lbrr->channels_in_packet == 1;
    saved.vad_code = empty_packet ? silk_sealed_omitted : opus_uint8{};
    side.flags = 0;
    return bytes;
  }
  const bool captured = side.flags == 7 && saved.range == st->rangeFinal && saved.bits + 17 > (bytes - 1) * 8;
  side.flags = 0;
  if (!captured) {
    saved.vad_code = 0;
    return bytes;
  }
  const unsigned vad_code = (data[1] >> 5) + 1U;
  const int mask = omit ? saved.vad_code & 7 : offer ? 7
                                                     : 0;
  int body = 0;
  if (mask) {
    std::array<unsigned char, 1275> scratch;
    const auto staged = std::span{scratch}.first(static_cast<std::size_t>(bytes - 1));
    opus_uint32 range;
    if (!omit || (stage_sealed_silk_payload(staged, side, mask, vad_code, false, range) == bytes - 1 &&
                  range == st->rangeFinal && std::memcmp(staged.data(), data + 1, bytes - 1) == 0)) {
      body = stage_sealed_silk_payload(staged, side, omit ? 0 : mask, vad_code, offer, range);
      if (body) {
        std::copy_n(staged.data(), body, data + 1);
        st->rangeFinal = range;
      }
    }
  }
  if (retain && vad_code < 8)
    store_sealed_silk_frames(saved, side, 7, static_cast<opus_uint8>(vad_code));
  else
    saved.vad_code = 0;
  return body ? body + 1 : bytes;
}

struct silk_gain_search_bound {
  opus_int32 bits{}, multiplier{}, id{-1};
};

[[nodiscard]] static inline auto warped_gain(std::span<const float> coefs, float lambda) noexcept -> float {
  lambda = -lambda;
  auto gain = coefs.back();
  for (auto index = static_cast<int>(coefs.size()) - 2; index >= 0; --index) {
    gain = lambda * gain + coefs[index];
  }
  return 1.0f / (1.0f - lambda * gain);
}

template <bool Warped>
static inline auto limit_coefs(std::span<float> coefs, float limit, float lambda = 0.0f) noexcept -> void {
  const auto scale = [coefs](float gain) noexcept {
    for (auto index = std::size_t{}; index < coefs.size(); ++index)
      coefs[index] *= gain;
  };
  for (auto iter = 0;; ++iter) {
    float gain{};
    if constexpr (Warped) {
      for (auto index = static_cast<int>(coefs.size()) - 1; index > 0; --index) {
        coefs[index - 1] -= lambda * coefs[index];
      }
      gain = (1.0f - lambda * lambda) / (1.0f + lambda * coefs.front());
      scale(gain);
    }
    if (iter == 10) {
      return;
    }
    const auto [max_abs, max_index] = max_abs_index<float>(coefs);
    if (max_abs <= limit) {
      return;
    }
    if constexpr (Warped) {
      for (auto index = 1; index < static_cast<int>(coefs.size()); ++index) {
        coefs[index - 1] += lambda * coefs[index];
      }
      gain = 1.0f / gain;
      scale(gain);
    }
    const auto chirp = 0.99f - (0.8f + 0.1f * iter) * (max_abs - limit) / (max_abs * (max_index + 1));
    silk_bwexpander_FLP(coefs, chirp);
  }
}

static void silk_prepare_pitch_frames(const float* frame, int Fs_kHz, std::span<float> frame_8kHz, std::span<float> frame_4kHz, std::span<opus_int16> resample_workspace) {
  std::array<opus_int32, 6> filter_state;
  const int frame_length = static_cast<int>(frame_8kHz.size()) * Fs_kHz / 8;
  silk_float2short_array(resample_workspace.data(), frame, frame_length);
  if (Fs_kHz != 8) {
    zero_n_items(filter_state.data(), Fs_kHz == 16 ? 2 : 6);
    if (Fs_kHz == 16) {
      silk_downsample_by2<false>(resample_workspace.data(), filter_state.data(), resample_workspace.data(), nullptr, frame_length);
    } else {
      silk_resampler_down2_3(filter_state.data(), resample_workspace.data(), resample_workspace.data(), frame_length);
    }
    silk_Q_to_FLP<0>(frame_8kHz.data(), resample_workspace.data(), static_cast<int>(frame_8kHz.size()));
  }
  zero_n_items(filter_state.data(), 2);
  silk_downsample_by2<false>(resample_workspace.data(), filter_state.data(), resample_workspace.data(), nullptr, static_cast<int>(frame_8kHz.size()));
  frame_4kHz[0] = resample_workspace[0];
  for (std::size_t i = 1; i < frame_4kHz.size(); ++i) {
    frame_4kHz[i] = saturate_int16_from_int32(resample_workspace[i] + resample_workspace[i - 1]);
  }
}

static void silk_init_encoder(silk_encoder_state_FLP* psEnc) {
  zero_object(*psEnc);
  psEnc->sCmn.variable_HP_smth1_Q15 = silk_log_60_q15;
  psEnc->sCmn.first_frame_after_reset = 1;
  auto& vad = psEnc->sCmn.sVAD;
  for (int b = 0; b < 4; ++b) {
    vad.NL[b] = 100 * silk_vad_noise_level_bias[b];
    vad.inv_NL[b] = static_cast<opus_int32>(0x7FFFFFFF / vad.NL[b]);
    vad.NrgRatioSmth_Q8[b] = 25600;
  }
  vad.counter = silk_vad_initial_counter;
}

static int silk_encode_pending_lbrr(silk_encoder* encoder, silk_encoder_state_FLP* states, const silk_EncControlStruct& control,
                                    ec_enc* range_encoder, bool price, bool sparse_padding = false) {
  auto& lbrr = *encoder->lbrr;
  const int frames = states[0].sCmn.nFramesPerPacket;
  if ((lbrr.frames_per_packet != 0 && lbrr.frames_per_packet != frames) ||
      (lbrr.channels_in_packet != 0 && lbrr.channels_in_packet != control.nChannelsInternal))
    return 0;
  int coded_channels = 0;
  for (int channel_index = 0; channel_index < control.nChannelsInternal; ++channel_index) {
    const int symbol = lbrr.channels[static_cast<std::size_t>(channel_index)].flags;
    coded_channels |= (symbol != 0) << channel_index;
    if (symbol != 0 && frames > 1) {
      const auto* icdf = frames == 2 ? silk_LBRR_flags_2_iCDF.data() : silk_LBRR_flags_3_iCDF.data();
      ec_enc_icdf(range_encoder, symbol - 1, icdf, 8);
    }
  }
  for (int frame = 0; frame < frames; ++frame) {
    for (int channel_index = 0; channel_index < control.nChannelsInternal; ++channel_index) {
      auto& channel = lbrr.channels[static_cast<std::size_t>(channel_index)];
      if (!((channel.flags >> frame) & 1)) {
        continue;
      }
      if (control.nChannelsInternal == 2 && channel_index == 0) {
        silk_stereo_process_side_info<true>(range_encoder, encoder->sStereo.predIx[static_cast<std::size_t>(frame)], ((lbrr.channels[1].flags >> frame) & 1) != 0, encoder->sStereo.mid_only_flags[static_cast<std::size_t>(frame)]);
      }
      const int cond_coding = frame > 0 && ((channel.flags >> (frame - 1)) & 1) ? 2 : 0;
      auto& state = states[channel_index].sCmn;
      auto& indices = channel.indices[static_cast<std::size_t>(frame)];
      const int zero_padding_blocks = frames == 1 && (channel.enabled & 8) ? 3 : sparse_padding && frame == 2 ? 1
                                                                                                              : 0;
      auto* coded_pulses = channel.pulses[static_cast<std::size_t>(frame)].data();
      if (price) {
        silk_entropy_context context{state};
        silk_encode_indices_and_pulses(&context, std::as_const(indices), range_encoder, cond_coding, coded_pulses, true, zero_padding_blocks);
      } else {
        silk_encode_indices_and_pulses(&state, indices, range_encoder, cond_coding, coded_pulses, true, zero_padding_blocks);
      }
    }
  }
  return coded_channels;
}

static bool silk_fund_pending_lbrr(silk_encoder* encoder, silk_encoder_state_FLP* states, const silk_EncControlStruct& control,
                                   funded_lbrr_packet* funding, const opus_uint8* header_icdf) {
  auto& lbrr = *encoder->lbrr;
  if (funding == nullptr || funding->available_bits <= 0 || states[0].sCmn.nFramesPerPacket != 1 ||
      lbrr.frames_per_packet != 1 || lbrr.channels_in_packet != control.nChannelsInternal)
    return false;
  std::array<unsigned char, 1275> storage{};
  ec_enc price;
  ec_enc_init(&price, storage.data(), storage.size());
  ec_enc_icdf(&price, 0, header_icdf, 8);
  const int start = ec_tell(&price);
  const int start_frac = ec_tell_frac(&price);
  silk_encode_pending_lbrr(encoder, states, control, &price, true);
  const int fractional_cost = ec_tell_frac(&price) - start_frac;
  const int bytes = (fractional_cost + 63) / 64;
  if (price.error || fractional_cost <= 0 || bytes * 8 > funding->available_bits ||
      bytes * 8 + control.maxBits + funding->celt_reserve_bits > funding->physical_bits)
    return false;
  funding->prefix_bits = ec_tell(&price) - start;
  funding->prefix_frac = fractional_cost;
  funding->reserved_bytes = bytes;
  return true;
}

struct silk_lbrr_pack_result {
  bool sparsified{}, pad{};
};
static auto silk_pack_pending_lbrr(silk_encoder* encoder, silk_encoder_state_FLP* states,
                                   const silk_EncControlStruct& control) -> silk_lbrr_pack_result {
  auto& queued = *encoder->lbrr;
  if (queued.frames_per_packet != 3 || queued.channels_in_packet != 1 || control.nChannelsInternal != 1 ||
      states[0].sCmn.frame_length != 320 || states[0].sCmn.nb_subfr != 4)
    return {};
  auto& channel = queued.channels[0];
  if (channel.flags != 7)
    return {};
  const int offset_pattern = (channel.indices[0].quantOffsetType << 2) |
                             (channel.indices[1].quantOffsetType << 1) |
                             channel.indices[2].quantOffsetType;
  const int signal_pattern = 100 * channel.indices[0].signalType + 10 * channel.indices[1].signalType +
                             channel.indices[2].signalType;
  int magnitude = 0;
  if (offset_pattern == 7 || (offset_pattern == 0 && (signal_pattern == 111 || signal_pattern == 122)))
    for (const auto& frame : channel.pulses)
      for (const auto pulse : frame)
        magnitude += std::abs(static_cast<int>(pulse));
  const bool pad = ((offset_pattern == 5 || offset_pattern == 1) && signal_pattern == 111) ||
                   (offset_pattern == 0 &&
                    (signal_pattern == 112 || signal_pattern == 211 ||
                     (signal_pattern == 111 && magnitude >= 120) ||
                     (signal_pattern == 222 && channel.indices[0].GainsIndices[0] < 40) ||
                     (signal_pattern == 122 && magnitude <= 80))) ||
                   (offset_pattern == 6 &&
                    (channel.indices[0].GainsIndices[0] <= 11 || channel.indices[1].GainsIndices[0] <= 1)) ||
                   (offset_pattern == 7 && magnitude - 1u < 8u);
  const bool sparsify = signal_pattern == 111 && channel.indices[0].GainsIndices[0] >= 47 &&
                        channel.indices[1].GainsIndices[0] <= 1;
  if (!sparsify)
    return {false, pad};
  constexpr int subframe_samples = 80;
  const auto& original = channel.pulses;
  decltype(channel.pulses) selected{};
  std::copy_n(original[0].begin(), 3 * subframe_samples, selected[0].begin());
  const auto copy_first_nonzero = [&](int frame, int begin, int end, int count) {
    for (int index = begin; index < end && count > 0; ++index) {
      const auto pulse = original[frame][index];
      if (pulse) {
        selected[frame][index] = pulse;
        --count;
      }
    }
  };
  copy_first_nonzero(0, 3 * subframe_samples, 4 * subframe_samples, 9);
  for (int index = 4 * subframe_samples - 1, count = 5; index >= 3 * subframe_samples && count > 0; --index) {
    const auto pulse = original[0][index];
    if (pulse && !selected[0][index]) {
      selected[0][index] = pulse;
      --count;
    }
  }
  std::copy_n(original[1].begin(), subframe_samples, selected[1].begin());
  copy_first_nonzero(1, subframe_samples, 2 * subframe_samples, 5);
  const auto copy_nearest = [&](int target) {
    for (int low = target, high = target; low >= subframe_samples; --low, ++high)
      if (original[1][low])
        return void(selected[1][low] = original[1][low]);
      else if (high < 2 * subframe_samples && original[1][high])
        return void(selected[1][high] = original[1][high]);
  };
  copy_nearest(subframe_samples + 4 * subframe_samples / 5);
  copy_nearest(subframe_samples + 3 * subframe_samples / 4);
  copy_first_nonzero(1, 2 * subframe_samples - subframe_samples / 10, 2 * subframe_samples, 1);
  copy_first_nonzero(2, 0, subframe_samples, 1);
  channel.pulses = selected;
  return {true, pad};
}

static int silk_encode_previous_lbrr(silk_encoder* encoder, silk_encoder_state_FLP* states, const silk_EncControlStruct& control, ec_enc* range_encoder, int& packet_has_lbrr, bool unfunded, bool headroom) {
  auto& lbrr = *encoder->lbrr;
  const int frames = states[0].sCmn.nFramesPerPacket;
  const auto packed_lbrr = unfunded ? silk_lbrr_pack_result{} : silk_pack_pending_lbrr(encoder, states, control);
  const int start_bits = ec_tell(range_encoder);
  packet_has_lbrr = unfunded ? 0 : silk_encode_pending_lbrr(encoder, states, control, range_encoder, false, packed_lbrr.pad);
  auto& saved = lbrr.channels[1].sealed;
  const auto& common = states[0].sCmn;
  if (encoder->nChannelsAPI == 1 && control.nChannelsInternal == 1 && frames == 3 && common.fs_kHz == 16 &&
      common.frame_length == silk_max_frame_length && common.nb_subfr == 4 && (packet_has_lbrr & 1) && !range_encoder->error &&
      (saved.vad_code & silk_sealed_omitted) == silk_sealed_omitted) {
    const auto& channel = lbrr.channels[0];
    store_sealed_silk_frames(saved, channel, channel.flags, static_cast<opus_uint8>(silk_sealed_omitted | channel.flags));
  }
  for (auto& channel : lbrr.channels)
    channel.flags = 0;
  const int current_bits = ec_tell(range_encoder) - start_bits;
  if (headroom || !packed_lbrr.sparsified)
    lbrr.average_bits = headroom || current_bits < 10 ? 0 : lbrr.average_bits < 10 ? current_bits
                                                                                   : (lbrr.average_bits + current_bits) / 2;
  lbrr.frames_per_packet = frames;
  lbrr.channels_in_packet = control.nChannelsInternal;
  return current_bits;
}

static void silk_encode_do_VAD(silk_encoder_state* psEncC, const opus_int16* input_buffer) {
  auto* psSilk_VAD = &psEncC->sVAD;
  const auto* pIn = input_buffer + 1;
  const int decimated_framelength1 = ((psEncC->frame_length) >> (1));
  const int decimated_framelength2 = ((psEncC->frame_length) >> (2));
  const int decimated_framelength = ((psEncC->frame_length) >> (3));
  const std::array<int, 4> X_offset{0, decimated_framelength + decimated_framelength2, 2 * decimated_framelength + decimated_framelength2,
                                    2 * (decimated_framelength + decimated_framelength2)};
  std::array<opus_int16, silk_vad_max_work_samples> X_storage;
  auto* X = X_storage.data();
  silk_downsample_by2<true>(pIn, psSilk_VAD->AnaState.data(), X, &X[X_offset[3]], psEncC->frame_length);
  silk_downsample_by2<true>(X, psSilk_VAD->AnaState1.data(), X, &X[X_offset[2]], decimated_framelength1);
  silk_downsample_by2<true>(X, psSilk_VAD->AnaState2.data(), X, &X[X_offset[1]], decimated_framelength2);
  X[decimated_framelength - 1] = ((X[decimated_framelength - 1]) >> (1));
  const opus_int16 HPstateTmp = X[decimated_framelength - 1];
  for (int i = decimated_framelength - 1; i > 0; i--) {
    X[i - 1] = ((X[i - 1]) >> (1));
    X[i] -= X[i - 1];
  }
  X[0] -= psSilk_VAD->HPstate;
  psSilk_VAD->HPstate = HPstateTmp;
  std::array<opus_int32, 4> Xnrg;
  opus_int32 sumSquared;
  for (int b = 0; b < 4; b++) {
    const int dec_subframe_length = ((psEncC->frame_length) >> (std::min(4 - b, 4 - 1) + 2));
    Xnrg[b] = psSilk_VAD->XnrgSubfr[b];
    for (int s = 0; s < (1 << 2); s++) {
      sumSquared = 0;
      for (int i = 0; i < dec_subframe_length; i++) {
        const opus_int32 x_tmp = ((X[X_offset[b] + i + s * dec_subframe_length]) >> (3));
        sumSquared = wrap_add(sumSquared, static_cast<opus_int16>(x_tmp) * static_cast<opus_int16>(x_tmp));
      }
      Xnrg[b] = saturating_add_int32(Xnrg[b], s < 3 ? sumSquared : sumSquared >> 1);
    }
    psSilk_VAD->XnrgSubfr[b] = sumSquared;
  }
  silk_VAD_GetNoiseLevels(Xnrg, psSilk_VAD);
  sumSquared = 0;
  opus_int32 input_tilt = 0;
  opus_int32 speech_nrg = 0;
  std::array<opus_int32, 4> NrgToNoiseRatio_Q8;
  for (int b = 0; b < 4; b++) {
    const opus_int32 band_speech_nrg = Xnrg[b] - psSilk_VAD->NL[b];
    speech_nrg += (b + 1) * (band_speech_nrg >> 4);
    if (band_speech_nrg > 0) {
      NrgToNoiseRatio_Q8[b] = (Xnrg[b] & 0xFF800000) == 0 ? wrap_shift_left(Xnrg[b], 8) / (psSilk_VAD->NL[b] + 1)
                                                          : (static_cast<opus_int32>((Xnrg[b]) / (((psSilk_VAD->NL[b]) >> (8)) + 1)));
      opus_int32 SNR_Q7 = silk_lin2log(NrgToNoiseRatio_Q8[b]) - 8 * 128;
      sumSquared = wrap_add(sumSquared, static_cast<opus_int16>(SNR_Q7) * static_cast<opus_int16>(SNR_Q7));
      if (band_speech_nrg < (static_cast<opus_int32>(1) << 20)) {
        SNR_Q7 = silk_mul_wb(wrap_shift_left(silk_SQRT_APPROX(band_speech_nrg), 6), SNR_Q7);
      }
      input_tilt = silk_mla_wb(input_tilt, tiltWeights[b], SNR_Q7);
    } else {
      NrgToNoiseRatio_Q8[b] = 256;
    }
  }
  sumSquared = (static_cast<opus_int32>((sumSquared) / (4)));
  const opus_int32 pSNR_dB_Q7 = static_cast<opus_int16>(3 * silk_SQRT_APPROX(sumSquared));
  opus_int32 SA_Q15 = silk_sigm_Q15(silk_mul_wb(45000, pSNR_dB_Q7) - 128);
  psEncC->input_tilt_Q15 = wrap_shift_left(silk_sigm_Q15(input_tilt) - 16384, 1);
  if (psEncC->frame_length == 20 * psEncC->fs_kHz) {
    speech_nrg = ((speech_nrg) >> (1));
  }
  if (speech_nrg <= 0) {
    SA_Q15 = ((SA_Q15) >> (1));
  } else if (speech_nrg < 16384) {
    speech_nrg = wrap_shift_left(speech_nrg, 16);
    speech_nrg = silk_SQRT_APPROX(speech_nrg);
    SA_Q15 = silk_mul_wb(32768 + speech_nrg, SA_Q15);
  }
  psEncC->speech_activity_Q8 = std::min(((SA_Q15) >> (7)), 0xFF);
  opus_int32 smooth_coef_Q16 = silk_mul_wb(4096, silk_mul_wb(SA_Q15, SA_Q15));
  if (psEncC->frame_length == 10 * psEncC->fs_kHz) {
    smooth_coef_Q16 >>= 1;
  }
  for (int b = 0; b < 4; b++) {
    psSilk_VAD->NrgRatioSmth_Q8[b] =
        silk_mla_wb(psSilk_VAD->NrgRatioSmth_Q8[b], NrgToNoiseRatio_Q8[b] - psSilk_VAD->NrgRatioSmth_Q8[b], smooth_coef_Q16);
    const opus_int32 SNR_Q7 = 3 * (silk_lin2log(psSilk_VAD->NrgRatioSmth_Q8[b]) - 8 * 128);
    psEncC->input_quality_bands_Q15[b] = silk_sigm_Q15(((SNR_Q7 - 16 * 128) >> (4)));
  }
  const int activity_threshold = fixed_q<8>(0.05f);
  const bool active = psEncC->speech_activity_Q8 >= activity_threshold;
  psEncC->indices.signalType = active;
  psEncC->VAD_flags[psEncC->nFramesEncoded] = active;
}

static void silk_HP_variable_cutoff(silk_encoder_state_FLP state_Fxx[]) {
  silk_encoder_state* psEncC1 = &state_Fxx[0].sCmn;
  if (psEncC1->prevSignalType == 2) {
    const auto pitch_freq_Hz_Q16 = wrap_shift_left(psEncC1->fs_kHz * 1000, 16) / psEncC1->prevLag;
    auto pitch_freq_log_Q7 = silk_lin2log(pitch_freq_Hz_Q16) - (16 << 7);
    const int quality_Q15 = psEncC1->input_quality_bands_Q15[0];
    const auto quality_weight = silk_mul_wb(wrap_shift_left(-quality_Q15, 2), quality_Q15);
    pitch_freq_log_Q7 = silk_mla_wb(pitch_freq_log_Q7, quality_weight, pitch_freq_log_Q7 - silk_log_60_q7);
    auto delta_freq_Q7 = pitch_freq_log_Q7 - (psEncC1->variable_HP_smth1_Q15 >> 8);
    if (delta_freq_Q7 < 0) {
      delta_freq_Q7 *= 3;
    }
    delta_freq_Q7 = std::clamp<opus_int32>(delta_freq_Q7, -51, 51);
    const auto activity_delta = static_cast<opus_int16>(psEncC1->speech_activity_Q8) * static_cast<opus_int16>(delta_freq_Q7);
    psEncC1->variable_HP_smth1_Q15 = silk_mla_wb(psEncC1->variable_HP_smth1_Q15, activity_delta, 6554);
    psEncC1->variable_HP_smth1_Q15 = std::clamp(psEncC1->variable_HP_smth1_Q15, silk_log_60_q15, silk_log_100_q15);
  }
}

static void silk_setup_resamplers(silk_encoder_state_FLP* psEnc, int fs_kHz) {
  if (psEnc->sCmn.fs_kHz != fs_kHz) {
    silk_resampler_init(&psEnc->sCmn.resampler_state, psEnc->sCmn.API_fs_Hz, fs_kHz * 1000, 1);
    if (psEnc->sCmn.fs_kHz != 0) {
      const opus_int32 buf_length_ms = (psEnc->sCmn.nb_subfr * 5 << 1) + 5;
      const opus_int32 old_buf_samples = buf_length_ms * psEnc->sCmn.fs_kHz;
      const opus_int32 new_buf_samples = buf_length_ms * fs_kHz;
      std::array<opus_int16, silk_max_resampler_reconfig_samples> resampled;
      std::array<float, 720> x_buffer;
      psEnc->x_buf.unpack(x_buffer.data(), x_buffer.size());
      silk_float2short_array(resampled.data(), x_buffer.data(), old_buf_samples);
      silk_resampler_state_struct temp_resampler_state{};
      silk_resampler_init(&temp_resampler_state, psEnc->sCmn.fs_kHz * 1000, psEnc->sCmn.API_fs_Hz, 0);
      const opus_int32 api_buf_samples = buf_length_ms * (static_cast<opus_int32>((psEnc->sCmn.API_fs_Hz) / (1000)));
      std::array<opus_int16, silk_max_resampler_api_reconfig_samples> api_samples;
      silk_resampler(&temp_resampler_state, api_samples.data(), resampled.data(), old_buf_samples);
      silk_resampler(&psEnc->sCmn.resampler_state, resampled.data(), api_samples.data(), api_buf_samples);
      psEnc->x_buf.write(resampled.data(), 0, static_cast<std::size_t>(new_buf_samples));
    }
  }
}

static void silk_reset_coding_state(silk_encoder_state_FLP* psEnc) {
  zero_object(psEnc->sShape);
  zero_object(psEnc->sCmn.sNSQ);
  zero_object(psEnc->sCmn.prev_NLSFq_Q15);
  zero_object(psEnc->sCmn.sLP.In_LP_State);
  psEnc->sCmn.prevLag = psEnc->sCmn.sNSQ.lagPrev = 100;
  psEnc->sShape.LastGainIndex = 10;
  psEnc->sCmn.prevSignalType = 0;
  psEnc->sCmn.sNSQ.prev_gain_Q16 = 65536;
  psEnc->sCmn.first_frame_after_reset = 1;
}

static void silk_setup_fs(silk_encoder_state_FLP* psEnc, int fs_kHz, int PacketSize_ms) {
  if (PacketSize_ms != 5 * psEnc->sCmn.nb_subfr * psEnc->sCmn.nFramesPerPacket) {
    if (PacketSize_ms <= 10) {
      psEnc->sCmn.nFramesPerPacket = 1;
      psEnc->sCmn.nb_subfr = PacketSize_ms == 10 ? 2 : 1;
      psEnc->sCmn.frame_length = PacketSize_ms * fs_kHz;
    } else {
      psEnc->sCmn.nFramesPerPacket = (static_cast<opus_int32>((PacketSize_ms) / ((5 * 4))));
      psEnc->sCmn.nb_subfr = 4;
      psEnc->sCmn.frame_length = 20 * fs_kHz;
    }
    psEnc->sCmn.TargetRate_bps = 0;
  }
  if (psEnc->sCmn.fs_kHz != fs_kHz) {
    silk_reset_coding_state(psEnc);
    psEnc->sCmn.nFramesEncoded = 0;
    psEnc->sCmn.TargetRate_bps = 0;
    psEnc->sCmn.fs_kHz = fs_kHz;
    psEnc->sCmn.Complexity = -1;
    psEnc->sCmn.psNLSF_CB = silk_nlsf_codebook_for_fs(psEnc->sCmn.fs_kHz);
    psEnc->sCmn.predictLPCOrder = psEnc->sCmn.psNLSF_CB->order;
    psEnc->sCmn.subfr_length = 5 * fs_kHz;
    psEnc->sCmn.frame_length = psEnc->sCmn.subfr_length * psEnc->sCmn.nb_subfr;
    psEnc->sCmn.ltp_mem_length = 20 * fs_kHz;
  }
}

static void silk_setup_complexity(silk_encoder_state* psEncC, int Complexity) {
  if (psEncC->Complexity == Complexity) {
    return;
  }
  struct complexity_tier {
    opus_uint8 pec, pelpc, slpc, la_mult, nsd, msvq, warped;
    opus_uint16 pet_q16;
  };
  static constexpr std::array<complexity_tier, 7> tiers{{{0, 6, 12, 3, 1, 2, 0, 52429},
                                                         {1, 8, 14, 5, 1, 3, 0, 49807},
                                                         {0, 6, 12, 3, 2, 2, 0, 52429},
                                                         {1, 8, 14, 5, 2, 4, 0, 49807},
                                                         {1, 10, 16, 5, 2, 6, 1, 48497},
                                                         {1, 12, 20, 5, 3, 8, 1, 47186},
                                                         {2, 16, 24, 5, 4, 16, 1, 45875}}};
  static constexpr std::array<opus_uint8, 11> complexity_to_tier{0, 1, 2, 3, 4, 4, 5, 5, 6, 6, 6};
  const auto& t = tiers[complexity_to_tier[Complexity]];
  psEncC->pitchEstimationComplexity = t.pec;
  psEncC->pitchEstimationThreshold_Q16 = t.pet_q16;
  psEncC->pitchEstimationLPCOrder = std::min<int>(t.pelpc, psEncC->predictLPCOrder);
  psEncC->shapingLPCOrder = t.slpc;
  psEncC->la_shape = t.la_mult * psEncC->fs_kHz;
  psEncC->nStatesDelayedDecision = t.nsd;
  psEncC->NLSF_MSVQ_Survivors = t.msvq;
  psEncC->warping_Q16 = t.warped ? psEncC->fs_kHz * static_cast<opus_int32>((0.015f) * (opus_int64{1} << 16) + 0.5) : 0;
  psEncC->shapeWinLength = 5 * psEncC->fs_kHz + 2 * psEncC->la_shape;
  psEncC->Complexity = Complexity;
}

static void silk_control_encoder(silk_encoder_state_FLP* psEnc, silk_EncControlStruct* encControl, const int allow_bw_switch, const int force_fs_kHz) {
  psEnc->sCmn.useCBR = encControl->useCBR;
  psEnc->sCmn.API_fs_Hz = encControl->API_sampleRate;
  psEnc->sCmn.nChannelsInternal = encControl->nChannelsInternal;
  int fs_kHz = silk_control_audio_bandwidth(&psEnc->sCmn, encControl, allow_bw_switch != 0);
  if (force_fs_kHz) {
    fs_kHz = force_fs_kHz;
  }
  silk_setup_resamplers(psEnc, fs_kHz);
  silk_setup_fs(psEnc, fs_kHz, encControl->payloadSize_ms);
  silk_setup_complexity(&psEnc->sCmn, encControl->complexity);
}

constexpr bool silk_binary32_gains = FLT_EVAL_METHOD == 0 && std::numeric_limits<float>::is_iec559 &&
                                     std::numeric_limits<float>::radix == 2 && std::numeric_limits<float>::digits == 24 &&
                                     std::numeric_limits<float>::min_exponent == -125 && std::numeric_limits<float>::max_exponent == 128;

static void silk_NSQ_wrapper_FLP(silk_encoder_state_FLP* psEnc, const silk_encoder_control_FLP* psEncCtrl, SideInfoIndices* psIndices, silk_nsq_state* psNSQ, opus_int8 pulses[], const opus_int16 samples[], const silk_nsq_preparation& prepared, const opus_int32 gains[4], silk_nsq_role role = silk_nsq_role::ordinary) {
  silk_NSQ(&psEnc->sCmn, psNSQ, psIndices, samples, pulses, prepared, gains, psEncCtrl->pitchL, float2int(psEncCtrl->Lambda * 1024.0f), role);
}

struct silk_lpc_model_context {
  SideInfoIndices& indices;
  decltype(silk_encoder_state::prev_NLSFq_Q15) prev_NLSFq_Q15;
  decltype(silk_encoder_state::subfr_length) subfr_length;
  decltype(silk_encoder_state::predictLPCOrder) predictLPCOrder;
  decltype(silk_encoder_state::Complexity) Complexity;
  decltype(silk_encoder_state::first_frame_after_reset) first_frame_after_reset;
  decltype(silk_encoder_state::nb_subfr) nb_subfr;
  decltype(silk_encoder_state::ltp_mem_length) ltp_mem_length;
  decltype(silk_encoder_state::speech_activity_Q8) speech_activity_Q8;
  decltype(silk_encoder_state::NLSF_MSVQ_Survivors) NLSF_MSVQ_Survivors;
  decltype(silk_encoder_state::psNLSF_CB) psNLSF_CB;
  explicit silk_lpc_model_context(const silk_encoder_state& common, SideInfoIndices& model_indices) noexcept
      : indices(model_indices), subfr_length(common.subfr_length), predictLPCOrder(common.predictLPCOrder), Complexity(common.Complexity), first_frame_after_reset(common.first_frame_after_reset), nb_subfr(common.nb_subfr), ltp_mem_length(common.ltp_mem_length), speech_activity_Q8(common.speech_activity_Q8), NLSF_MSVQ_Survivors(common.NLSF_MSVQ_Survivors), psNLSF_CB(common.psNLSF_CB) {}
};

template <bool SearchHalfFit, class State>
static bool silk_find_LPC_FLP(State*, opus_int16[], const float[], float);
template <int Q, class Out> static void silk_FLP_to_Q(Out*, const float*, int);

static bool silk_lbrr_frame_cost_less(const silk_encoder_state& common, const SideInfoIndices& first_indices,
                                      const opus_int8* first_pulses, const SideInfoIndices& second_indices,
                                      const opus_int8* second_pulses) {
  std::array<unsigned char, 1275> storage{};
  ec_enc prefix;
  ec_enc_init(&prefix, storage.data(), storage.size());
  const std::array<opus_uint8, 2> flags{192, 0};
  ec_enc_icdf(&prefix, 0, flags.data(), 8);
  const int start = ec_tell(&prefix);
  const auto price = [&](const SideInfoIndices& frame_indices, const opus_int8* pulses) {
    silk_entropy_context state{common};
    auto coder = prefix;
    silk_encode_indices_and_pulses(&state, frame_indices, &coder, 0, pulses, true);
    return ec_tell(&coder) - start;
  };
  const int first_cost = price(first_indices, first_pulses);
  const int second_cost = price(second_indices, second_pulses);
  return first_cost < second_cost;
}

[[nodiscard]] static auto silk_lbrr_model_gain_index(opus_int32 gain_Q16) noexcept -> opus_int8 {
  return static_cast<opus_int8>(std::clamp<opus_int64>(
      ((static_cast<opus_int64>(silk_lin2log(gain_Q16)) - 2090) * 65536 + 1907825 / 2) / 1907825, 0, 63));
}

static void silk_generate_lbrr(silk_encoder_state_FLP* psEnc, silk_lbrr_channel_state* lbrr, const silk_encoder_control_FLP* control, const opus_int16* samples, int condCoding, int gain_reduction, bool protect_quiet, const silk_nsq_preparation& prepared, const SideInfoIndices& original_indices, opus_int8 original_last_gain_index,
                               const silk_nsq_history& pre_frame_nsq, const opus_int16* pre_frame_nlsf, bool reconstructed_target) {
  const auto frame = static_cast<std::size_t>(psEnc->sCmn.nFramesEncoded);
  if (lbrr->enabled & 8) {
    const int lag_delta = control->pitchL[psEnc->sCmn.nb_subfr - 1] - psEnc->sCmn.prevLag;
    if (original_indices.signalType != 2 || psEnc->sCmn.prevSignalType != 2 || std::abs(lag_delta) <= 11)
      return;
  }
  if (condCoding != 2) {
    lbrr->previous_gain_index = control->lastGainIndexPrev;
  }
  if (!protect_quiet && psEnc->sCmn.speech_activity_Q8 <= fixed_q<8>(0.3f)) {
    return;
  }
  lbrr->flags |= 1 << frame;
  lbrr->indices[frame] = original_indices;
  auto& indices = lbrr->indices[frame];
  indices.signalType = std::max<opus_uint8>(indices.signalType, 1);
  const bool conditional_lbrr = frame > 0 && ((lbrr->flags >> (frame - 1)) & 1) != 0;
  const auto* starting_history = conditional_lbrr ? &lbrr->nsq : &pre_frame_nsq;
  auto model_gain_index = conditional_lbrr ? silk_lbrr_model_gain_index(lbrr->nsq.prev_gain_Q16) : original_last_gain_index;
  if (!conditional_lbrr)
    indices.GainsIndices[0] =
        static_cast<opus_int8>(std::min<int>(indices.GainsIndices[0] + std::max(lbrr->gain_increase - gain_reduction, 2), 63));
  const auto first_model_index = silk_gain_index(model_gain_index, indices.GainsIndices[0], condCoding == 2);
  std::array<opus_int32, 4> gains_Q16;
  silk_gains_dequant(gains_Q16.data(), indices.GainsIndices, &model_gain_index, condCoding == 2, psEnc->sCmn.nb_subfr);
  const bool resumed_lbrr = frame > 0 && !conditional_lbrr;
  if (resumed_lbrr) {
    indices.GainsIndices[0] = first_model_index;
  }
  auto wire_gain_index = silk_gain_index(lbrr->previous_gain_index, indices.GainsIndices[0], conditional_lbrr);
  if (resumed_lbrr && wire_gain_index != first_model_index) {
    silk_gains_dequant(gains_Q16.data(), indices.GainsIndices, &lbrr->previous_gain_index, false, psEnc->sCmn.nb_subfr);
  } else {
    for (int k = 1; k < psEnc->sCmn.nb_subfr; ++k) {
      wire_gain_index = silk_gain_index(wire_gain_index, indices.GainsIndices[k], true);
    }
    lbrr->previous_gain_index = wire_gain_index;
  }
  silk_nsq_preparation fitted_prepared{};
  const silk_nsq_preparation* lbrr_prepared = &prepared;
  if (reconstructed_target && indices.signalType != 2) {
    silk_lpc_model_context model_state{psEnc->sCmn, indices};
    std::copy_n(pre_frame_nlsf, 16, model_state.prev_NLSFq_Q15.begin());
    if (conditional_lbrr) {
      silk_NLSF_decode(model_state.prev_NLSFq_Q15, lbrr->indices[frame - 1].NLSFIndices, model_state.psNLSF_CB);
    }
    const int order = model_state.predictLPCOrder;
    const int subframe = model_state.subfr_length;
    std::array<float, 4 * (silk_max_subfr_length + 16)> model_input;
    for (int block = 0; block < model_state.nb_subfr; ++block) {
      const float inverse_gain = 1.f / (static_cast<float>(gains_Q16[block]) * (1.0f / 65536.0f));
      for (int j = 0; j < subframe + order; ++j) {
        const int input_index = block * subframe - order + j;
        const opus_int16 sample = input_index < 0 ? starting_history->xq[model_state.ltp_mem_length + input_index] : samples[input_index];
        model_input[block * (subframe + order) + j] = inverse_gain * static_cast<float>(sample);
      }
    }
    const float minimum_inverse_gain = model_state.first_frame_after_reset ? 1.f / 1e2f : (1.f / 1e4f) / (0.25f + 0.75f * control->coding_quality);
    opus_int16 fitted_nlsf[16]{};
    silk_find_LPC_FLP<true>(&model_state, fitted_nlsf, model_input.data(), minimum_inverse_gain);
    opus_int16 fitted_prediction[2][16]{};
    silk_process_NLSFs(&model_state, fitted_prediction, fitted_nlsf, model_state.prev_NLSFq_Q15.data());
    for (int row = 0; row < 2; ++row) {
      auto* const prediction_Q12 = fitted_prepared.prediction.data() + row * 16;
      std::copy_n(fitted_prediction[row], order, prediction_Q12);
      if constexpr (!std::numeric_limits<float>::is_iec559 || std::numeric_limits<float>::radix != 2 ||
                    std::numeric_limits<float>::digits < 16 || std::numeric_limits<float>::min_exponent > -11 ||
                    std::numeric_limits<float>::max_exponent < 16) {
        float rounded[16];
        silk_Q_to_FLP<12>(rounded, prediction_Q12, order);
        silk_FLP_to_Q<12>(prediction_Q12, rounded, order);
      }
    }
    lbrr_prepared = &fitted_prepared;
  }
  silk_nsq_state lbrr_nsq;
  silk_nsq_transfer(lbrr_nsq, *starting_history);
  const bool omit_terminal_ar = lbrr_prepared == &fitted_prepared && frame + 1 == static_cast<std::size_t>(psEnc->sCmn.nFramesPerPacket) &&
                                psEnc->sCmn.nStatesDelayedDecision == 4 && psEnc->sCmn.frame_length > 0 &&
                                psEnc->sCmn.frame_length <= silk_max_frame_length && psEnc->sCmn.nb_subfr > 0 &&
                                psEnc->sCmn.nb_subfr <= 4 && psEnc->sCmn.frame_length == psEnc->sCmn.subfr_length * psEnc->sCmn.nb_subfr;
  silk_NSQ_wrapper_FLP(psEnc, control, &indices, &lbrr_nsq, lbrr->pulses[frame].data(), samples, *lbrr_prepared, gains_Q16.data(),
                       omit_terminal_ar ? silk_nsq_role::terminal_redundancy : silk_nsq_role::ordinary);
  silk_nsq_transfer(lbrr->nsq, lbrr_nsq, !omit_terminal_ar);
}

static void silk_LPC_analysis_filter_FLP(float r_LPC[], const float PredCoef[], const float s[], const int length, const int Order) {
  int i = Order;
#if defined(OPUSCPP_SIMD_NEON) && defined(__clang__) && FLT_EVAL_METHOD == 0
  if (length - Order >= 8 && opuscpp_simd::finite_samples(s, length) && opuscpp_simd::finite_samples(PredCoef, Order)) {
    for (; i + 7 < length; i += 8) {
      auto lower = vdupq_n_f32(0.f), upper = lower;
      for (int t = 0; t < Order; ++t) {
        const float* h = s + i - 1 - t;
        lower += vld1q_f32(h) * PredCoef[t];
        upper += vld1q_f32(h + 4) * PredCoef[t];
      }
      vst1q_f32(r_LPC + i, vld1q_f32(s + i) - lower);
      vst1q_f32(r_LPC + i + 4, vld1q_f32(s + i + 4) - upper);
    }
    for (; i + 3 < length; i += 4) {
      auto predicted = vdupq_n_f32(0.f);
      for (int t = 0; t < Order; ++t)
        predicted += vld1q_f32(s + i - 1 - t) * PredCoef[t];
      vst1q_f32(r_LPC + i, vld1q_f32(s + i) - predicted);
    }
  }
#endif
  for (; i + 3 < length; i += 4) {
    float p[4]{};
    for (int t = 0; t < Order; ++t) {
      const float* h = s + i - 1 - t;
      for (int l = 0; l < 4; ++l)
        p[l] += h[l] * PredCoef[t];
    }
    for (int l = 0; l < 4; ++l)
      r_LPC[i + l] = s[i + l] - p[l];
  }
  for (; i < length; ++i) {
    float p = 0.0f;
    for (int t = 0; t < Order; ++t)
      p += s[i - 1 - t] * PredCoef[t];
    r_LPC[i] = s[i] - p;
  }
  std::fill_n(r_LPC, Order, 0.0f);
}

template <typename Left, typename Right>
static double silk_ordered_inner_product(double result, const Left* data1, const Right* data2, int dataSize) {
  int i;
  for (i = 0; i < dataSize - 3; i += 4) {
    result += data1[i] * static_cast<double>(data2[i]) + data1[i + 1] * static_cast<double>(data2[i + 1]) +
              data1[i + 2] * static_cast<double>(data2[i + 2]) + data1[i + 3] * static_cast<double>(data2[i + 3]);
  }
  for (; i < dataSize; i++) {
    result += data1[i] * static_cast<double>(data2[i]);
  }
  return result;
}

#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
static double silk_inner_product_finite(const float* data1, const float* data2, int dataSize) {
  double result = 0.0;
  const int i = opuscpp_simd::silk_dot_groups(result, data1, data2, dataSize);
  return silk_ordered_inner_product(result, data1 + i, data2 + i, dataSize - i);
}
#endif

static double silk_inner_product_FLP_c(const float* data1, const float* data2, int dataSize) {
#if defined(OPUSCPP_HAS_SIMD) && FLT_EVAL_METHOD == 0
  if (dataSize >= 16 && opuscpp_simd::finite_samples(data1, dataSize) &&
      (data1 == data2 || opuscpp_simd::finite_samples(data2, dataSize))) {
    return silk_inner_product_finite(data1, data2, dataSize);
  }
#endif
  return silk_ordered_inner_product(0.0, data1, data2, dataSize);
}

#if (defined(OPUSCPP_SIMD_NEON) || (defined(OPUSCPP_SIMD_AVX2) && defined(__GNUC__) && !defined(__FAST_MATH__))) && FLT_EVAL_METHOD == 0
static auto silk_finite_lags(const float* samples, int length, int lag) {
#if defined(OPUSCPP_SIMD_NEON)
  auto result = vdupq_n_f64(0.0);
#else
  auto result = _mm256_setzero_pd();
#endif
  std::array<double, sizeof(result) / sizeof(double)> dots;
  const float* const shifted = samples + lag;
  const int count = length - lag;
  const int common = (count + 1 - static_cast<int>(dots.size())) & ~3;
  for (int i = 0; i < common; i += 4) {
#if defined(OPUSCPP_SIMD_NEON)
    auto group = vmulq_n_f64(vcvt_f64_f32(vld1_f32(shifted + i)), samples[i]);
    group = vfmaq_n_f64(group, vcvt_f64_f32(vld1_f32(shifted + i + 1)), samples[i + 1]);
    group = vfmaq_n_f64(group, vcvt_f64_f32(vld1_f32(shifted + i + 2)), samples[i + 2]);
    group = vfmaq_n_f64(group, vcvt_f64_f32(vld1_f32(shifted + i + 3)), samples[i + 3]);
    result = vaddq_f64(result, group);
  }
  dots = {silk_ordered_inner_product(vgetq_lane_f64(result, 0), samples + common, shifted + common, count - common),
          silk_ordered_inner_product(vgetq_lane_f64(result, 1), samples + common, shifted + common + 1, count - common - 1)};
#else
    const auto product = [&](int at) {
      return _mm256_mul_pd(_mm256_set1_pd(static_cast<double>(samples[at])),
                           _mm256_cvtps_pd(_mm_loadu_ps(shifted + at)));
    };
    auto group = _mm256_add_pd(product(i), product(i + 1));
    group = _mm256_add_pd(group, product(i + 2));
    group = _mm256_add_pd(group, product(i + 3));
    result = _mm256_add_pd(result, group);
  }
  _mm256_storeu_pd(dots.data(), result);
  for (int lane = 0; lane < 4; ++lane)
    dots[lane] = silk_ordered_inner_product(dots[lane], samples + common, shifted + common + lane, count - common - lane);
#endif
  return dots;
}
#endif

template <typename Emit>
static void silk_lag_dots(const float* x, int length, int lag, int end, Emit&& emit) {
#if (defined(OPUSCPP_SIMD_NEON) || (defined(OPUSCPP_SIMD_AVX2) && defined(__GNUC__) && !defined(__FAST_MATH__))) && FLT_EVAL_METHOD == 0
  constexpr int lanes = std::tuple_size<decltype(silk_finite_lags(x, length, lag))>::value;
  if (end - lag >= lanes && length - end >= 15 && opuscpp_simd::finite_samples(x, length)) {
    for (; lag + lanes <= end; lag += lanes) {
      const auto dots = silk_finite_lags(x, length, lag);
      for (int lane = 0; lane < lanes; ++lane)
        emit(lag + lane, dots[lane]);
    }
    for (; lag < end; ++lag)
      emit(lag, silk_inner_product_finite(x, x + lag, length - lag));
    return;
  }
#endif
  for (; lag < end; ++lag)
    emit(lag, silk_inner_product_FLP_c(x, x + lag, length - lag));
}

static void silk_autocorrelation_FLP(float* results, const float* inputData, int inputDataSize, int correlationCount) {
  silk_lag_dots(inputData, inputDataSize, 0, std::min(correlationCount, inputDataSize),
                [&](int lag, double dot) {
                  results[lag] = static_cast<float>(dot);
                });
}

static double silk_energy_FLP(const float* data, int dataSize) {
  return silk_inner_product_FLP_c(data, data, dataSize);
}

static auto silk_pitch_search_stage3(const float frame[], const int lag, const int min_lag, const int max_lag, const int sf_length, const int nb_subfr, const int complexity) -> std::pair<int, int> {
  constexpr int lag_span = 5;
  const int start_lag = std::max(lag - 2, min_lag);
  const int end_lag = std::min(lag + 2, max_lag);
  const auto lag_ranges = silk_stage3_lag_range_view(nb_subfr, complexity);
  const auto codebook = silk_pitch_codebook_view(true, nb_subfr);
  const int contour_search_count = nb_subfr == 4 ? silk_nb_cbk_searchs_stage3[static_cast<std::size_t>(complexity)] : 12;
  std::array<std::array<double, lag_span>, 34> correlation_sums{};
  std::array<std::array<double, lag_span>, 34> energy_sums;
  const float* target_ptr = frame + 4 * sf_length;
  const double target_energy = silk_energy_FLP(target_ptr, nb_subfr * sf_length) + 1.0;
  for (auto& energies : energy_sums) {
    energies.fill(target_energy);
  }
  for (int k = 0; k < nb_subfr; k++) {
    const int lag_low = lag_ranges.low(k);
    const int lag_high = lag_ranges.high(k);
    const int lag_count = lag_high - lag_low + 1;
    std::array<opus_val32, 22> xcorr;
    celt_pitch_xcorr(target_ptr, target_ptr - start_lag - lag_high, xcorr.data(), sf_length, lag_count);
    std::array<float, 22> energies;
    const float* basis_ptr = target_ptr - (start_lag + lag_low);
    double energy = silk_energy_FLP(basis_ptr, sf_length) + 1e-3;
    energies[0] = static_cast<float>(energy);
    for (int i = 1; i < lag_count; i++) {
      energy -= basis_ptr[sf_length - i] * static_cast<double>(basis_ptr[sf_length - i]);
      energy += basis_ptr[-i] * static_cast<double>(basis_ptr[-i]);
      energies[i] = static_cast<float>(energy);
    }
    for (int i = 0; i < contour_search_count; i++) {
      const int index = codebook.at(k, i) - lag_low;
      for (int offset = 0; offset < lag_span; ++offset) {
        correlation_sums[i][offset] += xcorr[lag_count - 1 - index - offset];
        energy_sums[i][offset] += energies[index + offset];
      }
    }
    target_ptr += sf_length;
  }
  int best_lag = lag;
  int best_contour = 0;
  float best_correlation = -1000.0f;
  const float contour_bias = 0.05f / lag;
  for (int candidate_lag = start_lag; candidate_lag <= end_lag; ++candidate_lag) {
    const int offset = candidate_lag - start_lag;
    for (int contour = 0; contour < contour_search_count; ++contour) {
      const double cross_correlation = correlation_sums[contour][offset];
      const float correlation = cross_correlation > 0.0 ? static_cast<float>(2 * cross_correlation / energy_sums[contour][offset]) *
                                                              (1.0f - contour_bias * contour)
                                                        : 0.0f;
      if (correlation > best_correlation && candidate_lag + static_cast<int>(codebook.at(0, contour)) <= max_lag) {
        best_correlation = correlation;
        best_lag = candidate_lag;
        best_contour = contour;
      }
    }
  }
  return {best_lag, best_contour};
}

static auto silk_pitch_analysis_core_FLP(const float* frame, float previous_correlation, int prevLag, const float search_thres1, const float search_thres2, const int Fs_kHz, const int complexity, const int nb_subfr) -> silk_pitch_analysis_result {
  silk_pitch_analysis_result result;
  const int sf_length = 5 * Fs_kHz;
  const int min_lag = 2 * Fs_kHz;
  const int max_lag = 18 * Fs_kHz - 1;
  constexpr int min_lag_4kHz = 8, min_lag_8kHz = 16;
  constexpr int max_lag_4kHz = 72, max_lag_8kHz = 143;
  float best_correlation = 0.0f;
  int best_contour = 0;
  int lag = -1;
  const auto stage2_codebook = silk_pitch_codebook_view(false, nb_subfr);
  const int stage2_contour_search_count = nb_subfr == 4 && Fs_kHz == 8 && complexity > 0 ? 11 : 3;
  {
    constexpr int pitch_stage2_cols = ((18 * 16) >> 1) + 5;
    std::array<opus_val32, 18 * 4 - 2 * 4 + 1> coarse_cross_correlations;
    std::array<int, 4 + 2 * 2> lag_candidates;
    const int frame_length_8kHz = (20 + 5 * nb_subfr) * 8;
    constexpr int sf_length_4kHz = 20, sf_length_8kHz = 5 * 8;
    std::array<float, 40 * 8> frame_8kHz;
    std::array<opus_int16, 40 * silk_max_fs_kHz> resample_workspace;
    auto* const lag_flags = resample_workspace.data();
    std::array<float, 4 * pitch_stage2_cols> lag_correlations;
    const auto frame_4kHz = std::span{lag_correlations}.subspan(pitch_stage2_cols, frame_length_8kHz / 2);
    silk_prepare_pitch_frames(frame, Fs_kHz, std::span{frame_8kHz}.first(frame_length_8kHz), frame_4kHz, resample_workspace);
    zero_n_items(lag_correlations.data(), pitch_stage2_cols);
    auto* target_4k = &frame_4kHz[wrap_shift_left(sf_length_4kHz, 2)];
    for (int k = 0; k < nb_subfr >> 1; ++k) {
      auto* basis = target_4k - min_lag_4kHz;
      celt_pitch_xcorr(target_4k, target_4k - max_lag_4kHz, coarse_cross_correlations.data(), sf_length_8kHz,
                       max_lag_4kHz - min_lag_4kHz + 1);
      auto normalizer = silk_energy_FLP(target_4k, sf_length_8kHz) + silk_energy_FLP(basis, sf_length_8kHz) + sf_length_8kHz * 4000.0f;
      lag_correlations[min_lag_4kHz] += static_cast<float>(2 * static_cast<double>(coarse_cross_correlations[max_lag_4kHz - min_lag_4kHz]) / normalizer);
      for (int d = min_lag_4kHz + 1; d <= max_lag_4kHz; ++d) {
        --basis;
        normalizer += basis[0] * static_cast<double>(basis[0]) - basis[sf_length_8kHz] * static_cast<double>(basis[sf_length_8kHz]);
        lag_correlations[d] += static_cast<float>(2 * static_cast<double>(coarse_cross_correlations[max_lag_4kHz - d]) / normalizer);
      }
      target_4k += sf_length_8kHz;
    }
    for (int i = max_lag_4kHz; i >= min_lag_4kHz; --i) {
      lag_correlations[i] -= lag_correlations[i] * i / 4096.0f;
    }
    const int candidate_count = 4 + 2 * complexity;
    silk_insertion_sort_top_k<float, false>(lag_correlations.data() + min_lag_4kHz, lag_candidates.data(), max_lag_4kHz - min_lag_4kHz + 1,
                                            candidate_count);
    const float strongest_coarse_correlation = lag_correlations[min_lag_4kHz];
    if (strongest_coarse_correlation < 0.2f) {
      return result;
    }
    const float threshold = search_thres1 * strongest_coarse_correlation;
    zero_n_items(lag_flags, pitch_stage2_cols);
    for (int i = 0; i < candidate_count && lag_correlations[min_lag_4kHz + i] > threshold; ++i) {
      const int candidate = wrap_shift_left(lag_candidates[i] + min_lag_4kHz, 1);
      for (int offset = -2; offset <= 3; ++offset) {
        lag_flags[candidate + offset] |= static_cast<opus_int16>(offset * offset <= 1 ? 3 : 1);
      }
    }
    auto* const expanded_lags = lag_flags + pitch_stage2_cols;
    int expanded_count = 0;
    for (int i = min_lag_8kHz - 2; i <= max_lag_8kHz + 1; ++i) {
      if (lag_flags[i] != 0) {
        expanded_lags[expanded_count++] = static_cast<opus_int16>(i);
      }
    }
    zero_n_items(lag_correlations.data(), lag_correlations.size());
    auto* target_8k = Fs_kHz == 8 ? &frame[(4 * 5) * 8] : &frame_8kHz[(4 * 5) * 8];
    for (int k = 0; k < nb_subfr; ++k) {
      const double target_energy = silk_energy_FLP(target_8k, sf_length_8kHz) + 1.0;
      for (int j = 0; j < expanded_count; ++j) {
        const int d = expanded_lags[j];
        const auto* basis = target_8k - d;
        const double cross_corr = silk_inner_product_FLP_c(basis, target_8k, sf_length_8kHz);
        if (cross_corr > 0.0f) {
          const double basis_energy = silk_energy_FLP(basis, sf_length_8kHz);
          lag_correlations[k * pitch_stage2_cols + d] = static_cast<float>(2 * cross_corr / (basis_energy + target_energy));
        }
      }
      target_8k += sf_length_8kHz;
    }
    float best_biased_correlation = -1000.0f;
    float previous_lag_log2 = 0.0f;
    if (prevLag > 0) {
      prevLag = Fs_kHz == 12 ? wrap_shift_left(prevLag, 1) / 3 : Fs_kHz == 16 ? prevLag >> 1
                                                                              : prevLag;
      previous_lag_log2 = silk_log2(static_cast<float>(prevLag));
    }
    for (int d = min_lag_8kHz; d <= max_lag_8kHz; ++d) {
      if ((lag_flags[d] & 2) == 0)
        continue;
      float candidate_correlation = -1000.0f;
      int candidate_contour = 0;
      for (int j = 0; j < stage2_contour_search_count; ++j) {
        float contour_score = 0.0f;
        for (int i = 0; i < nb_subfr; ++i) {
          contour_score += lag_correlations[i * pitch_stage2_cols + d + stage2_codebook.at(i, j)];
        }
        if (contour_score > candidate_correlation) {
          candidate_correlation = contour_score;
          candidate_contour = j;
        }
      }
      const float lag_log2 = silk_log2(static_cast<float>(d));
      float biased_correlation = candidate_correlation - 0.2f * nb_subfr * lag_log2;
      if (prevLag > 0) {
        float delta_lag_log2_sqr = lag_log2 - previous_lag_log2;
        delta_lag_log2_sqr *= delta_lag_log2_sqr;
        biased_correlation -= 0.2f * nb_subfr * previous_correlation * delta_lag_log2_sqr / (delta_lag_log2_sqr + 0.5f);
      }
      if (biased_correlation > best_biased_correlation && candidate_correlation > nb_subfr * search_thres2) {
        best_biased_correlation = biased_correlation;
        best_correlation = candidate_correlation;
        lag = d;
        best_contour = candidate_contour;
      }
    }
    if (lag == -1) {
      return result;
    }
  }
  result.correlation = static_cast<float>(best_correlation / nb_subfr);
  if (Fs_kHz > 8) {
    lag = Fs_kHz == 12 ? rounded_i16_product_shift<1>(lag, 3) : wrap_shift_left(lag, 1);
    lag = std::clamp(lag, min_lag, max_lag);
    std::tie(lag, best_contour) = silk_pitch_search_stage3(frame, lag, min_lag, max_lag, sf_length, nb_subfr, complexity);
  }
  result.lag_index = static_cast<opus_int16>(lag - min_lag);
  result.contour_index = static_cast<opus_uint8>(best_contour);
  silk_decode_pitch(result.lag_index, result.contour_index, result.lags.data(), Fs_kHz, nb_subfr);
  result.voiced = true;
  return result;
}

static float silk_schur_k2a_FLP(float A[], const float auto_corr[], const int order) {
  std::array<std::array<double, 2>, 24 + 1> C;
  C[0] = {auto_corr[0], auto_corr[0]};
  for (int i = 1; i <= order; ++i) {
    C[i][0] = C[i][1] = auto_corr[i];
  }
  for (int k = 0; k < order; k++) {
    const double rc_tmp = -C[k + 1][0] / std::max(C[0][1], 1e-9);
    for (int n = 0; n < order - k; n++) {
      const double c0 = C[n + k + 1][0], c1 = C[n][1];
      C[n + k + 1][0] = c0 + c1 * rc_tmp;
      C[n][1] = c1 + c0 * rc_tmp;
    }
    const float rck = static_cast<float>(rc_tmp);
    for (int n = 0; n < (k + 1) >> 1; n++) {
      const float t1 = A[n], t2 = A[k - n - 1];
      A[n] = t1 + t2 * rck;
      A[k - n - 1] = t2 + t1 * rck;
    }
    A[k] = -rck;
  }
  return static_cast<float>(C[0][1]);
}

static void silk_find_pitch_lags_FLP(silk_encoder_state_FLP* psEnc, silk_encoder_control_FLP* psEncCtrl, float res[], const float x[]) {
  float auto_corr[16 + 1], A[16];
  const int lookahead = 2 * psEnc->sCmn.fs_kHz;
  const int pitch_window = (psEnc->sCmn.nb_subfr == 4 ? 24 : 14) * psEnc->sCmn.fs_kHz;
  const int buf_len = lookahead + psEnc->sCmn.frame_length + psEnc->sCmn.ltp_mem_length;
  const auto* x_buf = x - psEnc->sCmn.ltp_mem_length;
  silk_prepare_analysis_windows_FLP<1>({res}, {x_buf + buf_len - pitch_window}, lookahead, pitch_window - 2 * lookahead);
  silk_autocorrelation_FLP(auto_corr, res, pitch_window, psEnc->sCmn.pitchEstimationLPCOrder + 1);
  auto_corr[0] += auto_corr[0] * 1e-3f + 1;
  const float res_nrg = silk_schur_k2a_FLP(A, auto_corr, psEnc->sCmn.pitchEstimationLPCOrder);
  psEncCtrl->predGain = auto_corr[0] / std::max(res_nrg, 1.0f);
  silk_bwexpander_FLP(std::span<float>{A, static_cast<std::size_t>(psEnc->sCmn.pitchEstimationLPCOrder)}, 0.99f);
  silk_LPC_analysis_filter_FLP(res, A, x_buf, buf_len, psEnc->sCmn.pitchEstimationLPCOrder);
  silk_pitch_analysis_result pitch;
  if (psEnc->sCmn.indices.signalType != 0 && psEnc->sCmn.first_frame_after_reset == 0) {
    float thrhld = 0.6f;
    thrhld -= 0.004f * psEnc->sCmn.pitchEstimationLPCOrder;
    thrhld -= 0.1f * psEnc->sCmn.speech_activity_Q8 * (1.0f / 256.0f);
    thrhld -= 0.15f * (psEnc->sCmn.prevSignalType >> 1);
    thrhld -= 0.1f * psEnc->sCmn.input_tilt_Q15 * (1.0f / 32768.0f);
    pitch = silk_pitch_analysis_core_FLP(res, psEnc->LTPCorr, psEnc->sCmn.prevLag, psEnc->sCmn.pitchEstimationThreshold_Q16 / 65536.0f, thrhld,
                                         psEnc->sCmn.fs_kHz, psEnc->sCmn.pitchEstimationComplexity, psEnc->sCmn.nb_subfr);
    psEnc->sCmn.indices.signalType = pitch.voiced ? 2 : 1;
  }
  copy_n_items(pitch.lags.data(), pitch.lags.size(), psEncCtrl->pitchL);
  psEnc->sCmn.indices.lagIndex = pitch.lag_index;
  psEnc->sCmn.indices.contourIndex = pitch.contour_index;
  psEnc->LTPCorr = pitch.correlation;
}

static void silk_A2NLSF_FLP(opus_int16* NLSF_Q15, const float* pAR, const int LPC_order) {
  std::array<opus_int32, 16> a_fix_Q16;
  silk_FLP_to_Q<16>(a_fix_Q16.data(), pAR, LPC_order);
  silk_A2NLSF(NLSF_Q15, a_fix_Q16.data(), LPC_order);
}

template <int Q> static void silk_Q_to_FLP(float* out, const opus_int16* in_Q, const int count) {
  for (int index = 0; index < count; ++index) {
    out[index] = static_cast<float>(in_Q[index]) * (1.0f / static_cast<float>(1 << Q));
  }
}

template <int Q, class Out> static void silk_FLP_to_Q(Out* out, const float* in, const int count) {
  for (int index = 0; index < count; ++index) {
    out[index] = static_cast<Out>(float2int(in[index] * static_cast<float>(1 << Q)));
  }
}

static float silk_burg_modified_FLP(float A[], const float x[], const float minInvGain, const int subfr_length, const int nb_subfr,
                                    const int D, const double* reused_C_first_row, double* captured_last_two_C_first_row) {
  std::array<double, silk_nlsf_max_order> C_first_row;
  std::array<double, silk_nlsf_max_order> C_last_row;
  std::array<double, silk_nlsf_max_order + 1> CAf;
  std::array<double, silk_nlsf_max_order + 1> CAb;
  std::array<double, silk_nlsf_max_order> Af;
  double C0 = silk_energy_FLP(x, nb_subfr * subfr_length);
  if (reused_C_first_row != nullptr) {
    std::copy_n(reused_C_first_row, D, C_first_row.begin());
  } else {
    zero_n_items(C_first_row.data(), static_cast<std::size_t>(D));
    for (int s = 0; s < nb_subfr; ++s) {
      const auto* x_ptr = x + s * subfr_length;
      const bool capture_row = captured_last_two_C_first_row != nullptr && s >= nb_subfr - 2;
      silk_lag_dots(x_ptr, subfr_length, 1, D + 1, [&](int lag, double dot) {
        C_first_row[lag - 1] += dot;
        if (capture_row)
          captured_last_two_C_first_row[lag - 1] += dot;
      });
    }
  }
  std::copy_n(C_first_row.begin(), D, C_last_row.begin());
  CAb[0] = CAf[0] = C0 + 1e-5f * C0 + 1e-1;
  double invGain = 1.0f;
  double nrg_f;
  bool reached_max_gain = false;
  for (int n = 0; n < D; ++n) {
    for (int s = 0; s < nb_subfr; ++s) {
      const auto* x_ptr = x + s * subfr_length;
      double tmp1 = x_ptr[n];
      double tmp2 = x_ptr[subfr_length - n - 1];
      for (int k = 0; k < n; ++k) {
        C_first_row[k] -= x_ptr[n] * x_ptr[n - k - 1];
        C_last_row[k] -= x_ptr[subfr_length - n - 1] * x_ptr[subfr_length - n + k];
        const double Atmp = Af[k];
        tmp1 += x_ptr[n - k - 1] * Atmp;
        tmp2 += x_ptr[subfr_length - n + k] * Atmp;
      }
      for (int k = 0; k <= n; ++k) {
        CAf[k] -= tmp1 * x_ptr[n - k];
        CAb[k] -= tmp2 * x_ptr[subfr_length - n + k - 1];
      }
    }
    double tmp1 = C_first_row[n];
    double tmp2 = C_last_row[n];
    for (int k = 0; k < n; ++k) {
      const double Atmp = Af[k];
      tmp1 += C_last_row[n - k - 1] * Atmp;
      tmp2 += C_first_row[n - k - 1] * Atmp;
    }
    CAf[n + 1] = tmp1;
    CAb[n + 1] = tmp2;
    double num = CAb[n + 1];
    double nrg_b = CAb[0];
    nrg_f = CAf[0];
    for (int k = 0; k < n; ++k) {
      const double Atmp = Af[k];
      num += CAb[n - k] * Atmp;
      nrg_b += CAb[k + 1] * Atmp;
      nrg_f += CAf[k + 1] * Atmp;
    }
    double rc = -2.0 * num / (nrg_f + nrg_b);
    tmp1 = invGain * (1.0 - rc * rc);
    if (tmp1 <= minInvGain) {
      rc = std::sqrt(1.0 - minInvGain / invGain);
      if (num > 0) {
        rc = -rc;
      }
      invGain = minInvGain;
      reached_max_gain = true;
    } else {
      invGain = tmp1;
    }
    for (int k = 0; k < (n + 1) >> 1; ++k) {
      tmp1 = Af[k];
      tmp2 = Af[n - k - 1];
      Af[k] = tmp1 + rc * tmp2;
      Af[n - k - 1] = tmp2 + rc * tmp1;
    }
    Af[n] = rc;
    if (reached_max_gain) {
      std::fill_n(Af.data() + n + 1, static_cast<std::size_t>(D - n - 1), 0.0);
      break;
    }
    for (int k = 0; k <= n + 1; ++k) {
      tmp1 = CAf[k];
      CAf[k] += rc * CAb[n - k + 1];
      CAb[n - k + 1] += rc * tmp1;
    }
  }
  for (int index = 0; index < D; ++index) {
    A[index] = static_cast<float>(-Af[index]);
  }
  if (reached_max_gain) {
    for (int s = 0; s < nb_subfr; ++s) {
      C0 -= silk_energy_FLP(x + s * subfr_length, D);
    }
    nrg_f = C0 * invGain;
  } else {
    nrg_f = CAf[0];
    double tmp1 = 1.0;
    for (int k = 0; k < D; ++k) {
      const double Atmp = Af[k];
      nrg_f += CAf[k + 1] * Atmp;
      tmp1 += Atmp * Atmp;
    }
    nrg_f -= 1e-5f * C0 * tmp1;
  }
  return static_cast<float>(nrg_f);
}

static auto silk_LPC_residual_energies_FLP(float residual[], const float prediction[], const float x[], const int subfr_length, const int order) -> std::array<double, 2> {
  const int shift = order + subfr_length;
  silk_LPC_analysis_filter_FLP(residual, prediction, x, 2 * shift, order);
  return {silk_energy_FLP(residual + order, subfr_length), silk_energy_FLP(residual + order + shift, subfr_length)};
}

static auto silk_interpolated_residual_energies_FLP(float prediction[16], float residual[], const opus_int16 prev_NLSF_Q15[], const opus_int16 NLSF_Q15[], const int ifact_Q2, const float x[], const int subfr_length, const int order) -> std::array<double, 2> {
  opus_int16 interpolated[16]{}, prediction_Q12[16];
  silk_interpolate(interpolated, prev_NLSF_Q15, NLSF_Q15, ifact_Q2, order);
  silk_NLSF2A(prediction_Q12, interpolated, order);
  silk_Q_to_FLP<12>(prediction, prediction_Q12, order);
  return silk_LPC_residual_energies_FLP(residual, prediction, x, subfr_length, order);
}

template <bool SearchHalfFit, class State>
static bool silk_find_LPC_FLP(State* psEncC, opus_int16 NLSF_Q15[], const float x[], const float minInvGain) {
  const int order = psEncC->predictLPCOrder;
  const int subfr_length = psEncC->subfr_length + order;
  const bool interpolate = psEncC->Complexity >= 4 && !psEncC->first_frame_after_reset && psEncC->nb_subfr == 4;
  const bool calculate_half_fit = SearchHalfFit && interpolate;
  float a[16];
  psEncC->indices.NLSFInterpCoef_Q2 = 4;
  double cached_C_first_row[16]{};
  float res_nrg = silk_burg_modified_FLP(a, x, minInvGain, subfr_length, psEncC->nb_subfr, order, nullptr,
                                         calculate_half_fit ? cached_C_first_row : nullptr);
  if (calculate_half_fit) {
    float a_tmp[16], LPC_res[2 * (silk_max_subfr_length + silk_nlsf_max_order)];
    res_nrg -= silk_burg_modified_FLP(a_tmp, x + 2 * subfr_length, minInvGain, subfr_length, 2, order, cached_C_first_row, nullptr);
    silk_A2NLSF_FLP(NLSF_Q15, a_tmp, order);
    float res_nrg_2nd = 3.40282346638528859811704183484516925e+38F;
    for (int k = 3; k >= 0; k--) {
      const auto energies = silk_interpolated_residual_energies_FLP(a_tmp, LPC_res, psEncC->prev_NLSFq_Q15.data(), NLSF_Q15, k, x,
                                                                    psEncC->subfr_length, order);
      const float res_nrg_interp = static_cast<float>(energies[0] + energies[1]);
      if (res_nrg_interp < res_nrg) {
        res_nrg = res_nrg_interp;
        psEncC->indices.NLSFInterpCoef_Q2 = static_cast<opus_uint8>(k);
      } else if (res_nrg_interp > res_nrg_2nd) {
        break;
      }
      res_nrg_2nd = res_nrg_interp;
    }
  }
  if (psEncC->indices.NLSFInterpCoef_Q2 == 4) {
    silk_A2NLSF_FLP(NLSF_Q15, a, order);
  }
  return interpolate;
}

static void silk_find_LTP_FLP(float XX[4 * silk_ltp_matrix_values], float xX[4 * silk_ltp_order], const float residual[],
                              const int pitch[4], const int length, const int subframes, double* basis_storage) {
  for (int subframe = 0; subframe < subframes; ++subframe) {
    const auto* center = residual - pitch[subframe] + silk_ltp_order / 2;
    const auto calculate = [&](const auto* basis) {
      for (int lag = 0; lag < silk_ltp_order; ++lag) {
        double product = silk_ordered_inner_product(0.0, basis, basis - lag, length);
        XX[lag] = static_cast<float>(product);
        for (int row = 1; row + lag < silk_ltp_order; ++row) {
          product += center[-row] * center[-row - lag] - center[length - row] * center[length - row - lag];
          XX[silk_ltp_row_offset(row) + lag] = static_cast<float>(product);
        }
      }
      for (int row = 0; row < silk_ltp_order; ++row)
        xX[row] = static_cast<float>(silk_ordered_inner_product(0.0, basis - row, residual, length));
      const float energy = static_cast<float>(silk_energy_FLP(residual, length + silk_ltp_order));
      const float scale = 1.0f / std::max(energy, 0.015f * (XX[0] + XX[silk_ltp_matrix_values - 1]) + 1.0f);
      std::for_each(XX, XX + silk_ltp_matrix_values, [scale](float& value) {
        value *= scale;
      });
      std::for_each(xX, xX + silk_ltp_order, [scale](float& value) {
        value *= scale;
      });
    };
    constexpr int lag_prefix = silk_ltp_order - 1;
    const auto safe_input = [](const float* data, int count) noexcept {
      return std::all_of(data, data + count, [](const float& value) noexcept {
        const auto bits = std::bit_cast<opus_uint32>(value) & 0x7fffffffU;
        return bits == 0 || (bits >= 0x00800000U && bits < 0x7f800000U);
      });
    };
    if (length > 0 && length <= silk_max_subfr_length &&
        safe_input(center - lag_prefix, length + lag_prefix) && safe_input(residual, length + silk_ltp_order)) {
      std::copy_n(center - lag_prefix, length + lag_prefix, basis_storage);
      calculate(basis_storage + lag_prefix);
    } else {
      calculate(center);
    }
    residual += length;
    XX += silk_ltp_matrix_values;
    xX += silk_ltp_order;
  }
}

template <bool Voiced>
static void silk_LTP_analysis_filter_FLP(float* LTP_res, const float* x, const float B[5 * 4], const int pitchL[4], const float invGains[4], const int subfr_length, const int nb_subfr, const int pre_length) {
  const int length = subfr_length + pre_length;
  for (int k = 0; k < nb_subfr; ++k) {
    const auto* b = B + k * 5;
    const auto* x_lag_ptr = Voiced ? x - pitchL[k] : nullptr;
    for (int i = 0; i < length; ++i) {
      auto residual = x[i];
      if constexpr (Voiced)
        for (int j = 0; j < 5; ++j)
          residual -= b[j] * x_lag_ptr[i + 5 / 2 - j];
      LTP_res[i] = residual * invGains[k];
    }
    LTP_res += length;
    x += subfr_length;
  }
}

static void silk_LTP_scale_ctrl_FLP(silk_encoder_state_FLP* psEnc, silk_encoder_control_FLP* psEncCtrl, int condCoding) {
  constexpr auto code_independently = 0;
  constexpr auto plc_assumed_packet_loss_percent = 3;
  constexpr auto plc_ltp_scale_min_bps = 28000;
  constexpr auto plc_ltp_scale_max_bps = 36000;
  if (condCoding == code_independently && psEnc->sCmn.nChannelsInternal == 2 &&
      psEnc->sCmn.TargetRate_bps >= plc_ltp_scale_min_bps && psEnc->sCmn.TargetRate_bps <= plc_ltp_scale_max_bps) {
    const auto round_loss = plc_assumed_packet_loss_percent * psEnc->sCmn.nFramesPerPacket;
    const auto scaled_gain = static_cast<opus_int32>(psEncCtrl->LTPredCodGain) * round_loss;
    psEnc->sCmn.indices.LTP_scaleIndex = scaled_gain > silk_log2lin(2900 - psEnc->sCmn.SNR_dB_Q7);
    psEnc->sCmn.indices.LTP_scaleIndex += scaled_gain > silk_log2lin(3900 - psEnc->sCmn.SNR_dB_Q7);
  } else {
    psEnc->sCmn.indices.LTP_scaleIndex = 0;
  }
}

constexpr auto silk_pitch_scratch_size = silk_max_ltp_buffer_length + silk_max_frame_length / 2;

static void silk_find_pred_coefs_FLP(silk_encoder_state_FLP* psEnc, silk_encoder_control_FLP* psEncCtrl, std::span<float, silk_pitch_scratch_size> pitch_scratch, const float x[], int condCoding, opus_int16 LTPCoef_Q14[4 * 5]) {
  float invGains[4];
  opus_int16 NLSF_Q15[16]{};
  union alignas(double) {
    float lpc[4 * (silk_max_subfr_length + silk_nlsf_max_order)];
    struct {
      float correlation[4 * (silk_ltp_matrix_values + silk_ltp_order)];
      double basis[silk_max_subfr_length + silk_ltp_order - 1];
    } ltp;
  } scratch;
  static_assert(sizeof(scratch) == sizeof(scratch.lpc));
  float* const LPC_in_pre = scratch.lpc;
  float minInvGain;
  for (int i = 0; i < psEnc->sCmn.nb_subfr; i++) {
    invGains[i] = 1.0f / psEncCtrl->Gains[i];
  }
  if (psEnc->sCmn.indices.signalType == 2) {
    scratch.ltp.correlation[0] = 0.f;
    auto* XXLTP = scratch.ltp.correlation;
    auto* xXLTP = XXLTP + psEnc->sCmn.nb_subfr * silk_ltp_matrix_values;
    const auto* res_pitch = pitch_scratch.data() + psEnc->sCmn.ltp_mem_length;
    silk_find_LTP_FLP(XXLTP, xXLTP, res_pitch, psEncCtrl->pitchL, psEnc->sCmn.subfr_length, psEnc->sCmn.nb_subfr,
                      scratch.ltp.basis);
    int pred_gain_dB_Q7;
    opus_int32 correlation_Q17[4 * (silk_ltp_matrix_values + 5)];
    silk_FLP_to_Q<17>(correlation_Q17, XXLTP, psEnc->sCmn.nb_subfr * (silk_ltp_matrix_values + 5));
    silk_quant_LTP_gains(LTPCoef_Q14, psEnc->sCmn.indices.LTPIndex, &psEnc->sCmn.indices.PERIndex, &psEnc->sCmn.sum_log_gain_Q7, &pred_gain_dB_Q7,
                         correlation_Q17, correlation_Q17 + psEnc->sCmn.nb_subfr * silk_ltp_matrix_values, psEnc->sCmn.subfr_length, psEnc->sCmn.nb_subfr);
    silk_Q_to_FLP<14>(psEncCtrl->LTPCoef, LTPCoef_Q14, psEnc->sCmn.nb_subfr * 5);
    psEncCtrl->LTPredCodGain = static_cast<float>(pred_gain_dB_Q7) * (1.0f / 128.0f);
    silk_LTP_scale_ctrl_FLP(psEnc, psEncCtrl, condCoding);
  } else {
    psEncCtrl->LTPredCodGain = 0.0f;
    psEnc->sCmn.sum_log_gain_Q7 = 0;
  }
  scratch.lpc[0] = 0.f;
  (psEnc->sCmn.indices.signalType == 2 ? silk_LTP_analysis_filter_FLP<true> : silk_LTP_analysis_filter_FLP<false>)(LPC_in_pre, x - psEnc->sCmn.predictLPCOrder, psEncCtrl->LTPCoef, psEncCtrl->pitchL, invGains, psEnc->sCmn.subfr_length,
                                                                                                                   psEnc->sCmn.nb_subfr, psEnc->sCmn.predictLPCOrder);
  if (psEnc->sCmn.first_frame_after_reset) {
    minInvGain = 1.0f / 1e2f;
  } else {
    minInvGain = static_cast<float>(std::pow(2, psEncCtrl->LTPredCodGain / 3)) / 1e4f;
    minInvGain /= 0.25f + 0.75f * psEncCtrl->coding_quality;
  }
  const bool select_coded_interpolation = silk_find_LPC_FLP<false>(&psEnc->sCmn, NLSF_Q15, LPC_in_pre, minInvGain);
  const int order = psEnc->sCmn.predictLPCOrder;
  opus_int16 PredCoef_Q12[2][16];
  silk_process_NLSFs(&psEnc->sCmn, PredCoef_Q12, NLSF_Q15, psEnc->sCmn.prev_NLSFq_Q15.data());
  silk_Q_to_FLP<12>(psEncCtrl->PredCoef[1], PredCoef_Q12[1], order);
  auto* const residual = pitch_scratch.first<2 * (silk_max_subfr_length + silk_nlsf_max_order)>().data();
  auto selected_energy = silk_LPC_residual_energies_FLP(residual, psEncCtrl->PredCoef[1], LPC_in_pre, psEnc->sCmn.subfr_length, order);
  if (select_coded_interpolation) {
    float prediction[16]{};
    double best_energy = selected_energy[0] + selected_energy[1];
    for (int k = std::equal(NLSF_Q15, NLSF_Q15 + order, psEnc->sCmn.prev_NLSFq_Q15.begin()) ? -1 : 3; k >= 0; --k) {
      const auto subframe_energy = silk_interpolated_residual_energies_FLP(prediction, residual, psEnc->sCmn.prev_NLSFq_Q15.data(), NLSF_Q15,
                                                                           k, LPC_in_pre, psEnc->sCmn.subfr_length, order);
      const double energy = subframe_energy[0] + subframe_energy[1];
      if (energy < best_energy) {
        best_energy = energy;
        selected_energy = subframe_energy;
        psEnc->sCmn.indices.NLSFInterpCoef_Q2 = static_cast<opus_uint8>(k);
        std::copy_n(prediction, order, psEncCtrl->PredCoef[0]);
      }
    }
  }
  for (int index = 0; index < psEnc->sCmn.nb_subfr; ++index) {
    if (index == 2)
      selected_energy = silk_LPC_residual_energies_FLP(residual, psEncCtrl->PredCoef[1], LPC_in_pre + 2 * (order + psEnc->sCmn.subfr_length),
                                                       psEnc->sCmn.subfr_length, order);
    psEncCtrl->ResNrg[index] = static_cast<float>(psEncCtrl->Gains[index] * psEncCtrl->Gains[index] * selected_energy[index % 2]);
  }
  std::memcpy(psEnc->sCmn.prev_NLSFq_Q15.data(), NLSF_Q15, static_cast<std::size_t>(sizeof(psEnc->sCmn.prev_NLSFq_Q15)));
}

static inline void silk_warped_autocorrelation_FLP(std::array<float*, 4> corr, std::array<const float*, 4> input,
                                                   const float warping, const int length, const int order) {
  constexpr std::size_t Lanes = 4;
  std::array<std::array<double, Lanes>, 24 + 1> state{};
  std::array<std::array<double, Lanes>, 24 + 1> C{};
  struct Sample {
    std::array<double, Lanes> value, tmp1;
  };
  const auto load = [&](Sample& s, int n) {
    for (std::size_t lane = 0; lane < Lanes; ++lane) {
      s.value[lane] = input[lane][n];
      s.tmp1[lane] = s.value[lane];
    }
  };
  const auto step = [&](Sample& s, int i) {
    for (std::size_t lane = 0; lane < Lanes; ++lane) {
      const double tmp2 = state[i][lane] + warping * state[i + 1][lane] - warping * s.tmp1[lane];
      state[i][lane] = s.tmp1[lane];
      C[i][lane] += s.value[lane] * s.tmp1[lane];
      s.tmp1[lane] = state[i + 1][lane] + warping * state[i + 2][lane] - warping * tmp2;
      state[i + 1][lane] = tmp2;
      C[i + 1][lane] += s.value[lane] * tmp2;
    }
  };
  const auto finish = [&](Sample& s) {
    for (std::size_t lane = 0; lane < Lanes; ++lane) {
      state[order][lane] = s.tmp1[lane];
      C[order][lane] += s.value[lane] * s.tmp1[lane];
    }
  };
  for (int n = 0; n < length; n += 2) {
    Sample a, b;
    load(a, n);
    load(b, n + 1);
    for (int i = 0; i < order; i += 2) {
      step(a, i);
      if (i > 0)
        step(b, i - 2);
    }
    finish(a);
    step(b, order - 2);
    finish(b);
  }
  for (std::size_t lane = 0; lane < Lanes; ++lane) {
    for (int index = 0; index <= order; ++index) {
      corr[lane][index] = static_cast<float>(C[index][lane]);
    }
  }
}

static void silk_noise_shape_analysis_FLP(silk_encoder_state_FLP* psEnc, silk_encoder_control_FLP* psEncCtrl, const float* pitch_res, const float* x, bool shared_with_lbrr) {
  silk_shape_state_FLP* psShapeSt = &psEnc->sShape;
  float x_windowed[4][15 * 16], auto_corr[4][24 + 1];
  float SNR_adj_dB = psEnc->sCmn.SNR_dB_Q7 * (1 / 128.0f);
  const bool voiced = psEnc->sCmn.indices.signalType == 2;
  psEncCtrl->input_quality = 0.5f * (psEnc->sCmn.input_quality_bands_Q15[0] + psEnc->sCmn.input_quality_bands_Q15[1]) * (1.0f / 32768.0f);
  psEncCtrl->coding_quality = silk_sigmoid(0.25f * (SNR_adj_dB - 20.0f));
  if (psEnc->sCmn.useCBR == 0) {
    const float b = 1.0f - psEnc->sCmn.speech_activity_Q8 * (1.0f / 256.0f);
    SNR_adj_dB -= 2.0f * psEncCtrl->coding_quality * (0.5f + 0.5f * psEncCtrl->input_quality) * b * b;
  }
  if (voiced) {
    SNR_adj_dB += 2.0f * psEnc->LTPCorr;
    psEnc->sCmn.indices.quantOffsetType = 0;
  } else {
    SNR_adj_dB += (-0.4f * psEnc->sCmn.SNR_dB_Q7 * (1 / 128.0f) + 6.0f) * (1.0f - psEncCtrl->input_quality);
    const int nSamples = 2 * psEnc->sCmn.fs_kHz;
    const int nSegs = 5 * psEnc->sCmn.nb_subfr / 2;
    float energy_variation = 0.0f, log_energy_prev = 0.0f;
    for (int k = 0; k < nSegs; k++) {
      const float nrg = static_cast<float>(nSamples) + static_cast<float>(silk_energy_FLP(pitch_res + k * nSamples, nSamples));
      const float log_energy = silk_log2(nrg);
      if (k > 0) {
        energy_variation += static_cast<float>(std::fabs(static_cast<double>(log_energy - log_energy_prev)));
      }
      log_energy_prev = log_energy;
    }
    psEnc->sCmn.indices.quantOffsetType = energy_variation > 0.6f * (nSegs - 1) ? 0 : 1;
  }
  const bool soften_lbrr_shaping = shared_with_lbrr && psEnc->sCmn.nFramesPerPacket == 1 && psEnc->sCmn.SNR_dB_Q7 < 20 * 128;
  const float strength = (soften_lbrr_shaping ? (psEnc->sCmn.nChannelsInternal == 2 ? 2.25e-4f : 5.5e-4f) : 1e-3f) * psEncCtrl->predGain;
  const float BWExp = 0.94f / (1.0f + strength * strength);
  const float warping = static_cast<float>(psEnc->sCmn.warping_Q16) / 65536.0f + 0.01f * psEncCtrl->coding_quality;
  const float gain_mult = silk_pow_reference(2.0f, -0.16f * SNR_adj_dB);
  const float gain_add = silk_pow_reference(2.0f, 0.16f * 2);
  const float lf_strength = 4.0f * (1.0f + 0.5f * (psEnc->sCmn.input_quality_bands_Q15[0] * (1.0f / 32768.0f) - 1.0f)) *
                            psEnc->sCmn.speech_activity_Q8 * (1.0f / 256.0f);
  const float unvoiced_b = 1.3f / psEnc->sCmn.fs_kHz;
  const float Tilt = voiced ? -0.25f - (1 - 0.25f) * 0.35f * psEnc->sCmn.speech_activity_Q8 * (1.0f / 256.0f) : -0.25f;
  float HarmShapeGain = voiced ? 0.3f + 0.2f * (1.0f - (1.0f - psEncCtrl->coding_quality) * psEncCtrl->input_quality) : 0.0f;
  if (voiced) {
    HarmShapeGain *= silk_sqrt_reference(psEnc->LTPCorr);
  }
  {
    const int flat_part = psEnc->sCmn.fs_kHz * 3;
    std::array<const float*, 4> window_input;
    for (int k = 0; k < 4; ++k)
      window_input[k] = x - psEnc->sCmn.la_shape + (k % psEnc->sCmn.nb_subfr) * psEnc->sCmn.subfr_length;
    silk_prepare_analysis_windows_FLP<4>({x_windowed[0], x_windowed[1], x_windowed[2], x_windowed[3]}, window_input,
                                         (psEnc->sCmn.shapeWinLength - flat_part) / 2, flat_part);
  }
  const bool warped = psEnc->sCmn.warping_Q16 > 0;
  if (warped) {
    silk_warped_autocorrelation_FLP({auto_corr[0], auto_corr[1], auto_corr[2], auto_corr[3]},
                                    {x_windowed[0], x_windowed[1], x_windowed[2], x_windowed[3]}, warping,
                                    psEnc->sCmn.shapeWinLength, psEnc->sCmn.shapingLPCOrder);
  } else {
    for (int k = 0; k < psEnc->sCmn.nb_subfr; k++)
      silk_autocorrelation_FLP(auto_corr[k], x_windowed[k], psEnc->sCmn.shapeWinLength, psEnc->sCmn.shapingLPCOrder + 1);
  }
  for (int k = 0; k < psEnc->sCmn.nb_subfr; k++) {
    const std::span<float> ar{&psEncCtrl->AR[k * 24], static_cast<std::size_t>(psEnc->sCmn.shapingLPCOrder)};
    auto_corr[k][0] += auto_corr[k][0] * 3e-5f + 1.0f;
    psEncCtrl->Gains[k] = silk_sqrt_reference(silk_schur_k2a_FLP(ar.data(), auto_corr[k], psEnc->sCmn.shapingLPCOrder));
    if (warped)
      psEncCtrl->Gains[k] *= warped_gain(ar, warping);
    silk_bwexpander_FLP(ar, BWExp);
    if (warped)
      limit_coefs<true>(ar, 3.999f, warping);
    else
      limit_coefs<false>(ar, 3.999f);
    psEncCtrl->Gains[k] = psEncCtrl->Gains[k] * gain_mult + gain_add;
    const float b = voiced ? 0.2f / psEnc->sCmn.fs_kHz + 3.0f / psEncCtrl->pitchL[k] : unvoiced_b;
    psEncCtrl->LF_MA_shp[k] = -1.0f + b;
    psEncCtrl->LF_AR_shp[k] = voiced ? 1.0f - b - b * lf_strength : 1.0f - b - b * lf_strength * 0.6f;
    psShapeSt->HarmShapeGain_smth += 0.4f * (HarmShapeGain - psShapeSt->HarmShapeGain_smth);
    psEncCtrl->HarmShapeGain[k] = psShapeSt->HarmShapeGain_smth;
    psShapeSt->Tilt_smth += 0.4f * (Tilt - psShapeSt->Tilt_smth);
    psEncCtrl->Tilt[k] = psShapeSt->Tilt_smth;
  }
}

[[nodiscard]] static float silk_lambda_FLP(const silk_encoder_state_FLP& encoder, const silk_encoder_control_FLP& control, int quantOffsetType) noexcept {
  const float quant_offset = silk_Quantization_Offsets_Q10[encoder.sCmn.indices.signalType >> 1][quantOffsetType] / 1024.0f;
  return 1.2f + -0.05f * encoder.sCmn.nStatesDelayedDecision + -0.2f * encoder.sCmn.speech_activity_Q8 * (1.0f / 256.0f) +
         -0.1f * control.input_quality + -0.2f * control.coding_quality + 0.8f * quant_offset;
}

static bool silk_zero_offset_floor_exceeds_residual(const silk_encoder_state& state, const silk_encoder_control_FLP& control) noexcept {
  const int saved_errno = errno;
  std::fenv_t original_environment;
  bool prefer_low_offset = false;
  if (hold_codec_environment(original_environment)) {
    const double offset = silk_Quantization_Offsets_Q10[state.indices.signalType >> 1][state.indices.quantOffsetType] / 1024.0;
    double zero_excitation_power = 0.0, residual_power = 0.0;
    for (int subframe = 0; subframe < state.nb_subfr; ++subframe) {
      const double zero_excitation = static_cast<double>(control.Gains[subframe]) * offset;
      zero_excitation_power += zero_excitation * zero_excitation;
      residual_power += static_cast<double>(control.ResNrg[subframe]) / state.subfr_length;
    }
    prefer_low_offset = std::isfinite(zero_excitation_power) && std::isfinite(residual_power) &&
                        residual_power >= 0.0 && zero_excitation_power > residual_power;
    std::fesetenv(&original_environment);
  }
  errno = saved_errno;
  return prefer_low_offset;
}

static void silk_process_gains_FLP(silk_encoder_state_FLP* psEnc, silk_encoder_control_FLP* psEncCtrl, int condCoding, opus_int32 (&pGains_Q16)[4], unsigned empty_subframes) {
  silk_shape_state_FLP* psShapeSt = &psEnc->sShape;
  int k;
  float InvMaxSqrVal, gain;
  const float s = psEnc->sCmn.indices.signalType == 2 ? 1.0f - 0.5f * silk_sigmoid(0.25f * (psEncCtrl->LTPredCodGain - 12.0f)) : 1.0f;
  InvMaxSqrVal = (std::pow(2.0f, 0.33f * (21.0f - psEnc->sCmn.SNR_dB_Q7 * (1 / 128.0f))) / psEnc->sCmn.subfr_length);
  for (k = 0; k < psEnc->sCmn.nb_subfr; k++) {
    if (psEnc->sCmn.indices.signalType == 2)
      psEncCtrl->Gains[k] *= s;
    gain = std::sqrt(psEncCtrl->Gains[k] * psEncCtrl->Gains[k] + psEncCtrl->ResNrg[k] * InvMaxSqrVal);
    psEncCtrl->Gains[k] = std::min(gain, 32767.0f);
    psEncCtrl->GainsUnq_Q16[k] = pGains_Q16[k] = static_cast<opus_int32>(psEncCtrl->Gains[k] * 65536.0f);
  }
  psEncCtrl->lastGainIndexPrev = psShapeSt->LastGainIndex;
  silk_gains_quant(psEnc->sCmn.indices.GainsIndices, pGains_Q16, &psShapeSt->LastGainIndex, condCoding == 2, psEnc->sCmn.nb_subfr, empty_subframes, psEnc->sCmn.indices.signalType);
  for (int index = 0; index < psEnc->sCmn.nb_subfr; ++index) {
    psEncCtrl->Gains[index] = pGains_Q16[index] / 65536.0f;
  }
  if (psEnc->sCmn.indices.signalType == 2) {
    psEnc->sCmn.indices.quantOffsetType = psEncCtrl->LTPredCodGain + psEnc->sCmn.input_tilt_Q15 * (1.0f / 32768.0f) > 1.0f ? 0 : 1;
  }
  if (psEnc->sCmn.indices.signalType != 2 && psEnc->sCmn.indices.quantOffsetType == 1 &&
      silk_zero_offset_floor_exceeds_residual(psEnc->sCmn, *psEncCtrl))
    psEnc->sCmn.indices.quantOffsetType = 0;
  psEncCtrl->Lambda = silk_lambda_FLP(*psEnc, *psEncCtrl, psEnc->sCmn.indices.quantOffsetType);
}

static void silk_NSQ_prepare_FLP(silk_nsq_preparation& prepared, const silk_encoder_state_FLP* psEnc, const silk_encoder_control_FLP* psEncCtrl, bool receiver_expands_prediction) {
  const auto& indices = psEnc->sCmn.indices;
  for (int subframe = 0; subframe < psEnc->sCmn.nb_subfr; ++subframe) {
    for (int index = 0; index < psEnc->sCmn.shapingLPCOrder; ++index) {
      prepared.shaping[static_cast<std::size_t>(subframe * 24 + index)] = static_cast<opus_int16>(float2int(psEncCtrl->AR[subframe * 24 + index] * 8192.0f));
    }
    prepared.low_frequency[subframe] = wrap_shift_left(float2int(psEncCtrl->LF_AR_shp[subframe] * 16384.0f), 16) | static_cast<opus_uint16>(float2int(psEncCtrl->LF_MA_shp[subframe] * 16384.0f));
    prepared.tilt[subframe] = float2int(psEncCtrl->Tilt[subframe] * 16384.0f);
    prepared.harmonic[subframe] = float2int(psEncCtrl->HarmShapeGain[subframe] * 16384.0f);
  }
  for (int row = indices.NLSFInterpCoef_Q2 == 4 ? 1 : 0; row < 2; ++row) {
    auto* const prediction_Q12 = prepared.prediction.data() + row * 16;
    silk_FLP_to_Q<12>(prediction_Q12, psEncCtrl->PredCoef[row], psEnc->sCmn.predictLPCOrder);
    if (receiver_expands_prediction)
      silk_bwexpander(prediction_Q12, static_cast<std::size_t>(psEnc->sCmn.predictLPCOrder), 63570);
  }
  prepared.ltp_scale = indices.signalType == 2 ? silk_LTPScales_table_Q14[indices.LTP_scaleIndex] : 0;
}

static void silk_encode_frame_FLP(silk_encoder_state_FLP* psEnc, silk_lbrr_channel_state* lbrr, opus_int32* pnBytesOut, ec_enc* psRangeEnc, int condCoding, int maxBits, int useCBR, int lbrr_gain_reduction, bool protect_quiet_lbrr, opus_int16* input_buffer, silk_lbrr_channel_state* sealed) {
  silk_encoder_control_FLP sEncCtrl;
  const auto lbrr_pre_frame_nlsf = psEnc->sCmn.prev_NLSFq_Q15;
  psEnc->sCmn.indices.Seed = psEnc->sCmn.frameCounter++ & 3;
  const int lookahead = 5 * psEnc->sCmn.fs_kHz;
  const auto history = static_cast<std::size_t>(psEnc->sCmn.ltp_mem_length + lookahead);
  const auto frame = static_cast<std::size_t>(psEnc->sCmn.frame_length);
  std::array<float, 720> x_buffer;
  psEnc->x_buf.unpack(x_buffer.data(), history);
  auto* x_frame = x_buffer.data() + psEnc->sCmn.ltp_mem_length;
  auto& low_pass = psEnc->sCmn.sLP;
  if (low_pass.mode != 0) {
    constexpr auto transition_frames = 5120 / (5 * 4);
    std::array<opus_int32, 3> B_Q28{};
    std::array<opus_int32, 2> A_Q28{};
    auto fac_Q16 = wrap_shift_left(transition_frames - low_pass.transition_frame_no, 16 - 6);
    const auto index = fac_Q16 >> 16;
    fac_Q16 -= wrap_shift_left(index, 16);
    silk_LP_interpolate_filter_taps(B_Q28, A_Q28, index, fac_Q16);
    low_pass.transition_frame_no = std::clamp(low_pass.transition_frame_no + low_pass.mode, 0, transition_frames);
    silk_biquad_alt_stride1(input_buffer + 1, B_Q28.data(), A_Q28.data(), low_pass.In_LP_State.data(), input_buffer + 1,
                            psEnc->sCmn.frame_length);
  }
  silk_Q_to_FLP<0>(x_frame + lookahead, input_buffer + 1, psEnc->sCmn.frame_length);
  for (int i = 0; i < 8; i++) {
    x_frame[lookahead + i * (psEnc->sCmn.frame_length >> 3)] += (1 - (i & 2)) * 1e-6f;
  }
  if (psEnc->sCmn.prefillFlag) {
    psEnc->x_buf.commit(input_buffer + 1, frame, history);
    *pnBytesOut = 0;
    return;
  }
  unsigned empty_subframes = 0;
  if (psEnc->sCmn.nChannelsInternal == 1 && !(psEnc->sCmn.first_frame_after_reset && psEnc->sCmn.frameCounter == 1)) {
    const auto silent = [](const float* begin, const float* end) {
      return std::all_of(begin, end, [](float sample) {
        return std::abs(sample) < .5f;
      });
    };
    for (int k = 1; k + 1 < psEnc->sCmn.nb_subfr; ++k) {
      const auto* subframe_end = x_frame + (k + 1) * psEnc->sCmn.subfr_length;
      if (silent(subframe_end - psEnc->sCmn.subfr_length - std::max(psEnc->sCmn.subfr_length, psEnc->sCmn.la_shape), subframe_end) &&
          !silent(subframe_end, subframe_end + psEnc->sCmn.la_shape))
        empty_subframes |= 1U << k;
    }
  }
  silk_nsq_preparation prepared;
  opus_int32 pGains_Q16[4];
  const bool lbrr_deferred_generate = (lbrr != nullptr && (lbrr->enabled & 3));
  SideInfoIndices lbrr_original_indices;
  float lbrr_original_lambda;
  opus_int8 lbrr_original_last_gain_index;
  {
    std::array<float, silk_pitch_scratch_size> pitch_residual;
    auto* res_pitch_frame = pitch_residual.data() + psEnc->sCmn.ltp_mem_length;
    silk_find_pitch_lags_FLP(psEnc, &sEncCtrl, pitch_residual.data(), x_frame);
    silk_noise_shape_analysis_FLP(psEnc, &sEncCtrl, res_pitch_frame, x_frame, lbrr_deferred_generate);
    silk_find_pred_coefs_FLP(psEnc, &sEncCtrl, pitch_residual, x_frame, condCoding, prepared.ltp.data());
    const auto shaped_quant_offset_type = psEnc->sCmn.indices.quantOffsetType;
    silk_process_gains_FLP(psEnc, &sEncCtrl, condCoding, pGains_Q16, empty_subframes);
    if (lbrr_deferred_generate) {
      lbrr_original_indices = psEnc->sCmn.indices;
      if (lbrr_original_indices.signalType != 2)
        lbrr_original_indices.quantOffsetType = shaped_quant_offset_type;
      lbrr_original_lambda = lbrr_original_indices.quantOffsetType != psEnc->sCmn.indices.quantOffsetType
                                 ? silk_lambda_FLP(*psEnc, sEncCtrl, lbrr_original_indices.quantOffsetType)
                                 : sEncCtrl.Lambda;
      lbrr_original_last_gain_index = psEnc->sShape.LastGainIndex;
    }
  }
  std::array<opus_int8, silk_max_frame_length> frame_pulses;
  std::array<opus_int16, silk_max_frame_length> nsq_samples;
  copy_n_items(psEnc->x_buf.samples.data() + psEnc->sCmn.ltp_mem_length, static_cast<std::size_t>(lookahead), nsq_samples.data());
  copy_n_items(input_buffer + 1, static_cast<std::size_t>(psEnc->sCmn.frame_length - lookahead), nsq_samples.data() + lookahead);
  for (int index = 0; index < lookahead; index += 5) {
    const int history_index = psEnc->sCmn.ltp_mem_length + index;
    const auto tag = (psEnc->x_buf.tags[history_index / 20] >> (2 * ((history_index / 5) % 4))) & 3;
    if (tag == 1 || tag == 2)
      nsq_samples[index] = static_cast<opus_int16>(float2int(x_frame[index]));
  }
  for (int index = 0; index < 8; ++index) {
    const int sample = lookahead + index * (psEnc->sCmn.frame_length >> 3);
    if (sample < psEnc->sCmn.frame_length)
      nsq_samples[sample] = static_cast<opus_int16>(float2int(x_frame[sample]));
  }
  const bool receiver_expands_prediction = psEnc->sCmn.dtx_omitted == 1;
  silk_NSQ_prepare_FLP(prepared, psEnc, &sEncCtrl, receiver_expands_prediction);
  bool use_reconstructed_lbrr_target = true;
  constexpr int max_iterations = 6;
  silk_gain_search_bound lower, upper;
  opus_int32 gainsID = silk_gains_ID(psEnc->sCmn.indices.GainsIndices, psEnc->sCmn.nb_subfr);
  opus_int16 gainMult_Q8 = 256;
  opus_int8 LastGainIndex_copy2 = 0;
  int gain_lock[4] = {};
  opus_int16 best_gain_mult[4];
  int best_sum[4];
  silk_nsq_state nsq_working;
  silk_nsq_history sNSQ_best;
  ec_enc sRangeEnc_copy, sRangeEnc_copy2;
  sRangeEnc_copy = *psRangeEnc;
  const opus_int32 seed_copy = psEnc->sCmn.indices.Seed;
  const silk_entropy_context entry_context{psEnc->sCmn};
  opus_uint8 ec_buf_copy[1275];
  const auto lower_tuple = std::as_writable_bytes(std::span{x_buffer});
  static_assert(decltype(lower_tuple)::extent >= sizeof(SideInfoIndices) + silk_max_frame_length);
  const int bits_margin = useCBR ? 5 : maxBits / 4;
  const auto replay = [&](SideInfoIndices& indices, opus_int8* pulses, const opus_int32* gains, silk_nsq_role nsq_role) {
    silk_nsq_transfer(nsq_working, psEnc->sCmn.sNSQ);
    silk_NSQ_wrapper_FLP(psEnc, &sEncCtrl, &indices, &nsq_working, pulses, nsq_samples.data(), prepared, gains, nsq_role);
  };
  for (int iter = 0;; ++iter) {
    opus_int32 nBits;
    if (gainsID == lower.id) {
      nBits = lower.bits;
    } else if (gainsID == upper.id) {
      nBits = upper.bits;
    } else {
      if (iter > 0) {
        *psRangeEnc = sRangeEnc_copy;
        psEnc->sCmn.indices.Seed = seed_copy;
        psEnc->sCmn.ec_prevLagIndex = entry_context.ec_prevLagIndex;
        psEnc->sCmn.ec_prevSignalType = entry_context.ec_prevSignalType;
      }
      replay(psEnc->sCmn.indices, frame_pulses.data(), pGains_Q16, iter > 0 && lower.id < 0 ? silk_nsq_role::cap_retry : silk_nsq_role::ordinary);
      silk_encode_indices_and_pulses(&psEnc->sCmn, psEnc->sCmn.indices, psRangeEnc, condCoding, frame_pulses.data(), false);
      nBits = ec_tell(psRangeEnc);
      if (iter == max_iterations && lower.id < 0 && nBits > maxBits) {
        auto& common = psEnc->sCmn;
        const int samples = common.frame_length;
        *psRangeEnc = sRangeEnc_copy;
        auto& gain_index = psEnc->sShape.LastGainIndex;
        gain_index = sEncCtrl.lastGainIndexPrev;
        auto* gain_indices = common.indices.GainsIndices;
        std::fill_n(gain_indices, static_cast<std::size_t>(common.nb_subfr), opus_int8{4});
        if (condCoding != 2)
          gain_indices[0] = gain_index;
        common.ec_prevLagIndex = entry_context.ec_prevLagIndex;
        common.ec_prevSignalType = entry_context.ec_prevSignalType;
        zero_n_items(frame_pulses.data(), static_cast<std::size_t>(samples));
        silk_encode_indices_and_pulses(&common, common.indices, psRangeEnc, condCoding, frame_pulses.data(), false);

        std::array<opus_int32, 4> zero_gains{};
        auto previous_gain = gain_index;
        silk_gains_dequant(zero_gains.data(), gain_indices, &previous_gain, condCoding == 2, common.nb_subfr);
        use_reconstructed_lbrr_target = false;
        if (!lbrr_deferred_generate || (lbrr->enabled & 8)) {
          replay(common.indices, frame_pulses.data(), zero_gains.data(), silk_nsq_role::fixed);
        } else {
          std::array<float, silk_binary32_gains ? 0 : 4> probe_gains;
          if constexpr (!silk_binary32_gains)
            for (int subframe = 0; subframe < common.nb_subfr; ++subframe)
              probe_gains[subframe] = zero_gains[subframe] / 65536.f;
          auto innovation_indices = common.indices;
          std::array<opus_int8, silk_max_frame_length> proposed{};
          auto innovation_gains = zero_gains;
          if constexpr (!silk_binary32_gains)
            for (int subframe = 0; subframe < common.nb_subfr; ++subframe)
              innovation_gains[subframe] = float2int(probe_gains[subframe] * 65536.f);
          replay(innovation_indices, proposed.data(), innovation_gains.data(), silk_nsq_role::ordinary);
          replay(common.indices, frame_pulses.data(), zero_gains.data(), silk_nsq_role::fixed);
          opus_int64 best_error = silk_squared_error(nsq_samples.data(), nsq_working.xq + common.ltp_mem_length - samples, samples);
          silk_decoder_replay decoder{common, sEncCtrl, common.sNSQ, innovation_indices, prepared, zero_gains.data()};

          unsigned char probe_bytes[1276 * 6];
          int selected_peak = -1;
          std::array<opus_int8, silk_max_frame_length> probe_pulses{};
          for (int peak = 0; peak < samples; ++peak) {
            const auto pulse = proposed[peak];
            if (pulse == 0)
              continue;
            probe_pulses[peak] = pulse;
            auto probe_range = sRangeEnc_copy;
            probe_range.buf = probe_bytes;
            auto probe_context = entry_context;
            silk_encode_indices_and_pulses(&probe_context, innovation_indices, &probe_range, condCoding, probe_pulses.data(), false);
            if (ec_tell(&probe_range) <= maxBits) {
              const auto error = decoder.reconstruction_error(probe_pulses, nsq_samples);
              if (error < best_error) {
                best_error = error;
                selected_peak = peak;
                auto* output = psRangeEnc->buf;
                *psRangeEnc = probe_range;
                psRangeEnc->buf = output;
                std::memcpy(output + sRangeEnc_copy.offs, probe_bytes + sRangeEnc_copy.offs, static_cast<std::size_t>(probe_range.offs - sRangeEnc_copy.offs));
              }
            }
            probe_pulses[peak] = 0;
          }
          if (selected_peak >= 0) {
            frame_pulses[selected_peak] = proposed[selected_peak];
            replay(innovation_indices, frame_pulses.data(), zero_gains.data(), silk_nsq_role::fixed);
            common.indices = innovation_indices;
            use_reconstructed_lbrr_target = true;
          }
        }
      }
      if (!useCBR && iter == 0 && nBits <= maxBits)
        break;
    }
    if (iter == max_iterations) {
      if (lower.id >= 0 && (gainsID == lower.id || nBits > maxBits)) {
        *psRangeEnc = sRangeEnc_copy2;
        std::memcpy(psRangeEnc->buf + sRangeEnc_copy.offs, ec_buf_copy, static_cast<std::size_t>(sRangeEnc_copy2.offs - sRangeEnc_copy.offs));
        silk_nsq_transfer(nsq_working, sNSQ_best);
        std::memcpy(&psEnc->sCmn.indices, lower_tuple.data(), sizeof(SideInfoIndices));
        std::memcpy(frame_pulses.data(), lower_tuple.data() + sizeof(SideInfoIndices), frame);
        psEnc->sShape.LastGainIndex = LastGainIndex_copy2;
      }
      break;
    }
    const auto previous_upper = upper;
    if (nBits > maxBits) {
      if (lower.id < 0 && iter >= 2) {
        sEncCtrl.Lambda = std::max(sEncCtrl.Lambda * 1.5f, 1.5f);
        psEnc->sCmn.indices.quantOffsetType = 0;
        upper = {};
      } else {
        upper = {nBits, gainMult_Q8, gainsID};
      }
    } else if (nBits < maxBits - bits_margin) {
      if (gainsID != lower.id) {
        sRangeEnc_copy2 = *psRangeEnc;
        std::memcpy(ec_buf_copy, psRangeEnc->buf + sRangeEnc_copy.offs, static_cast<std::size_t>(psRangeEnc->offs - sRangeEnc_copy.offs));
        silk_nsq_transfer(sNSQ_best, nsq_working);
        std::memcpy(lower_tuple.data(), &psEnc->sCmn.indices, sizeof(SideInfoIndices));
        std::memcpy(lower_tuple.data() + sizeof(SideInfoIndices), frame_pulses.data(), frame);
        LastGainIndex_copy2 = psEnc->sShape.LastGainIndex;
      }
      lower = {nBits, gainMult_Q8, gainsID};
    } else {
      break;
    }
    if (lower.id < 0 && nBits > maxBits) {
      for (int i = 0; i < psEnc->sCmn.nb_subfr; ++i) {
        int sum = 0;
        for (int j = i * psEnc->sCmn.subfr_length; j < (i + 1) * psEnc->sCmn.subfr_length; ++j) {
          sum += std::abs(frame_pulses[j]);
        }
        if (iter == 0 || (sum < best_sum[i] && !gain_lock[i])) {
          best_sum[i] = sum;
          best_gain_mult[i] = gainMult_Q8;
        } else {
          gain_lock[i] = 1;
        }
      }
    }
    if (lower.id < 0 || upper.id < 0) {
      gainMult_Q8 = nBits > maxBits ? std::min(1024, gainMult_Q8 * 3 / 2) : std::max(64, gainMult_Q8 * 4 / 5);
      if (lbrr_deferred_generate && nBits > maxBits && lower.id < 0 && previous_upper.id >= 0 && upper.id >= 0 &&
          previous_upper.bits > upper.bits && upper.multiplier > previous_upper.multiplier) {
        const int bit_drop = previous_upper.bits - upper.bits;
        const int step = ((nBits - maxBits) * (upper.multiplier - previous_upper.multiplier) + bit_drop - 1) / bit_drop;
        gainMult_Q8 = static_cast<opus_int16>(std::min<int>(gainMult_Q8, upper.multiplier + std::max(1, step)));
      }
    } else {
      gainMult_Q8 = lower.multiplier + ((upper.multiplier - lower.multiplier) * (maxBits - lower.bits)) / (upper.bits - lower.bits);
      const opus_int32 quarter_range = (upper.multiplier - lower.multiplier) >> 2;
      const opus_int32 min_gain_Q8 = upper.multiplier - quarter_range;
      const opus_int32 max_gain_Q8 = lower.multiplier + quarter_range;
      gainMult_Q8 = static_cast<opus_int16>(gainMult_Q8 < min_gain_Q8 ? min_gain_Q8 : std::min<opus_int32>(gainMult_Q8, max_gain_Q8));
    }
    for (int i = 0; i < psEnc->sCmn.nb_subfr; ++i) {
      const opus_int16 tmp = gain_lock[i] ? best_gain_mult[i] : gainMult_Q8;
      const auto gain_Q8 =
          static_cast<opus_int32>((static_cast<opus_int64>(sEncCtrl.GainsUnq_Q16[i]) * static_cast<opus_int16>(tmp)) >> 16);
      const auto clamped_gain_Q8 = std::clamp(gain_Q8, opus_int32_min >> 8, opus_int32_max >> 8);
      pGains_Q16[i] = wrap_shift_left(clamped_gain_Q8, 8);
    }
    psEnc->sShape.LastGainIndex = sEncCtrl.lastGainIndexPrev;
    silk_gains_quant(psEnc->sCmn.indices.GainsIndices, pGains_Q16, &psEnc->sShape.LastGainIndex, condCoding == 2, psEnc->sCmn.nb_subfr, empty_subframes, psEnc->sCmn.indices.signalType);
    gainsID = silk_gains_ID(psEnc->sCmn.indices.GainsIndices, psEnc->sCmn.nb_subfr);
  }
  if (sealed != nullptr)
    capture_sealed_silk_frame(*sealed, psEnc->sCmn.nFramesEncoded, psEnc->sCmn.indices, frame_pulses.data(), *psRangeEnc);
  if (lbrr_deferred_generate) {
    if (receiver_expands_prediction)
      silk_NSQ_prepare_FLP(prepared, psEnc, &sEncCtrl, false);
    sEncCtrl.Lambda = lbrr_original_lambda;
    const int lbrr_ltp = psEnc->sCmn.ltp_mem_length;
    const int lbrr_fl = psEnc->sCmn.frame_length;
    const bool reconstructed_lbrr = use_reconstructed_lbrr_target && lbrr_ltp >= lbrr_fl && lbrr_ltp <= 2 * silk_max_frame_length;
    const opus_int16* lbrr_samples = reconstructed_lbrr ? &nsq_working.xq[lbrr_ltp - lbrr_fl] : nsq_samples.data();
    silk_generate_lbrr(psEnc, lbrr, &sEncCtrl, lbrr_samples, condCoding, lbrr_gain_reduction, protect_quiet_lbrr, prepared,
                       lbrr_original_indices, lbrr_original_last_gain_index, psEnc->sCmn.sNSQ, lbrr_pre_frame_nlsf.data(),
                       reconstructed_lbrr);
    auto regular_lbrr_indices = psEnc->sCmn.indices;
    if (regular_lbrr_indices.signalType == 0)
      regular_lbrr_indices.signalType = 1;
    const bool regular_lbrr_compatible = psEnc->sCmn.indices.signalType == 2 || (condCoding == 0 && lower.id < 0);
    if (reconstructed_lbrr && psEnc->sCmn.nFramesPerPacket == 1 && psEnc->sCmn.nb_subfr == 4 &&
        regular_lbrr_compatible && psEnc->sCmn.dtx_omitted == 0 && (lbrr->flags & 1) &&
        !std::equal(lbrr_samples, lbrr_samples + lbrr_fl, lbrr->nsq.xq + lbrr_ltp - lbrr_fl) &&
        silk_lbrr_frame_cost_less(psEnc->sCmn, regular_lbrr_indices, frame_pulses.data(),
                                  lbrr->indices[0], lbrr->pulses[0].data())) {
      lbrr->indices[0] = regular_lbrr_indices;
      std::copy_n(frame_pulses.begin(), lbrr_fl, lbrr->pulses[0].begin());
      silk_nsq_transfer(lbrr->nsq, nsq_working);
      lbrr->previous_gain_index = psEnc->sShape.LastGainIndex;
    }
  }
  silk_nsq_transfer(psEnc->sCmn.sNSQ, nsq_working);
  psEnc->sCmn.dtx_omitted = static_cast<opus_int8>((psEnc->sCmn.dtx_omitted & 2) | (psEnc->sCmn.dtx_omitted >> 1));
  psEnc->x_buf.commit(input_buffer + 1, frame, history);
  psEnc->sCmn.prevLag = sEncCtrl.pitchL[psEnc->sCmn.nb_subfr - 1];
  psEnc->sCmn.prevSignalType = psEnc->sCmn.indices.signalType;
  psEnc->sCmn.first_frame_after_reset = 0;
  *pnBytesOut = ((ec_tell(psRangeEnc) + 7) >> (3));
}

static void silk_Encode(silk_encoder* psEnc, silk_EncControlStruct* encControl, const opus_res* samplesIn, int nSamplesIn, ec_enc* psRangeEnc, opus_int32* nBytesOut, const int prefillFlag, funded_lbrr_packet* funding) {
  int saved_payload_size_ms, saved_complexity;
  auto* state_Fxx = silk_encoder_channel_states(psEnc);
  const auto& prior_state = state_Fxx[0].sCmn;
  bool headroom_pending = false;
  const bool duration_changed = prior_state.fs_kHz > 0 &&
                                prior_state.frame_length * prior_state.nFramesPerPacket / prior_state.fs_kHz != encControl->payloadSize_ms;
  std::array<std::array<opus_int16, silk_max_frame_length + 2>, celt_max_channels> input_buffers;
  zero_n_items(input_buffers[0].data(), 2);
  const auto side_initialization_count =
      encControl->nChannelsAPI == 2 && encControl->nChannelsInternal == 1 && psEnc->nPrevChannelsInternal == 2
          ? input_buffers[1].size()
          : std::size_t{2};
  zero_n_items(input_buffers[1].data(), side_initialization_count);
  for (int n = 0; n < encControl->nChannelsAPI; ++n) {
    state_Fxx[n].sCmn.nFramesEncoded = 0;
  }
  encControl->switchReady = 0;
  if (encControl->nChannelsInternal > psEnc->nChannelsInternal) {
    silk_init_encoder(&state_Fxx[1]);
    zero_object(psEnc->sStereo.pred_prev_Q13);
    zero_object(psEnc->sStereo.sSide);
    psEnc->sStereo.mid_side_amp_Q0 = {};
    psEnc->sStereo.width_prev_Q14 = 0;
    psEnc->sStereo.smth_width_Q14 = 1 << 14;
    if (psEnc->nChannelsAPI == 2) {
      state_Fxx[1].sCmn.resampler_state = state_Fxx[0].sCmn.resampler_state;
    }
  }
  psEnc->nChannelsAPI = encControl->nChannelsAPI;
  psEnc->nChannelsInternal = encControl->nChannelsInternal;
  const bool stereo_input = encControl->nChannelsAPI == 2;
  const bool stereo_coding = encControl->nChannelsInternal == 2;
  const int nBlocksOf10ms = 100 * nSamplesIn / encControl->API_sampleRate;
  const int tot_blocks = std::max(1, nBlocksOf10ms >> 1);
  if (prefillFlag) {
    saved_payload_size_ms = encControl->payloadSize_ms;
    saved_complexity = encControl->complexity;
    silk_LP_state save_LP;
    if (prefillFlag == 2) {
      save_LP = state_Fxx[0].sCmn.sLP;
      save_LP.saved_fs_kHz = state_Fxx[0].sCmn.fs_kHz;
    }
    for (int n = 0; n < encControl->nChannelsInternal; ++n) {
      silk_init_encoder(&state_Fxx[n]);
      if (prefillFlag == 2) {
        state_Fxx[n].sCmn.sLP = save_LP;
      }
      state_Fxx[n].sCmn.prefillFlag = 1;
    }
    encControl->payloadSize_ms = 10;
    encControl->complexity = 0;
  }
  const bool funded_generate = funding != nullptr && funding->generate;
  const int lbrr_mode = (prefillFlag ? 0 : encControl->LBRR_coded ? 1
                                       : funded_generate          ? 2
                                                                  : 0) |
                        (funded_generate && funding->supplemental ? 8 : 0);
  for (int n = 0; n < encControl->nChannelsInternal; ++n) {
    silk_control_encoder(&state_Fxx[n], encControl, psEnc->allowBandwidthSwitch, n == 1 ? state_Fxx[0].sCmn.fs_kHz : 0);
    if (psEnc->lbrr == nullptr)
      continue;
    auto& lbrr = psEnc->lbrr->channels[static_cast<std::size_t>(n)];
    headroom_pending = headroom_pending || (lbrr.enabled & 3) == 2;
    if (state_Fxx[n].sCmn.first_frame_after_reset || duration_changed) {
      lbrr.flags = 0;
    }
    if (lbrr_mode & 3)
      lbrr.gain_increase = (lbrr.enabled & 3) == (lbrr_mode & 3) ? std::max(7 - encControl->packetLossPercentage / 5, 3) : 7;
    lbrr.enabled = (lbrr.enabled & 4) | lbrr_mode;
  }
  const auto lbrr_gain_reduction = [&](int n, int stereo_reduction) {
    const auto& state = state_Fxx[n].sCmn;
    return state.nb_subfr == 2 ? 1 : encControl->nChannelsInternal == 1 ? (state.nFramesPerPacket == 3 ? -2 : 2)
                                                                        : stereo_reduction;
  };
  const int nSamplesToBufferMax = 10 * nBlocksOf10ms * state_Fxx[0].sCmn.fs_kHz;
  std::array<opus_int16, 4 * silk_max_resampler_batch_size> resampler_input_storage;
  auto* buf = resampler_input_storage.data();
  int packet_has_lbrr = 0, coded_prefix_bits = 0;
  while (true) {
    int nSamplesToBuffer = std::min(state_Fxx[0].sCmn.frame_length, nSamplesToBufferMax);
    const bool blend_mono_resamplers = !stereo_coding && stereo_input && psEnc->nPrevChannelsInternal == 2 &&
                                       state_Fxx[0].sCmn.nFramesEncoded == 0 && state_Fxx[1].sCmn.fs_kHz == state_Fxx[0].sCmn.fs_kHz;
    if (blend_mono_resamplers) {
      nSamplesToBuffer = std::min(nSamplesToBuffer, state_Fxx[1].sCmn.frame_length);
    }
    const int nSamplesFromInput =
        static_cast<opus_int32>(nSamplesToBuffer * state_Fxx[0].sCmn.API_fs_Hz / (state_Fxx[0].sCmn.fs_kHz * 1000));
    auto resample_input = [&](int channel, const opus_int16* input) {
      silk_resampler(&state_Fxx[channel].sCmn.resampler_state, &input_buffers[channel].data()[2], input, nSamplesFromInput);
    };
    if (stereo_coding) {
      const int id = state_Fxx[0].sCmn.nFramesEncoded;
      if (psEnc->nPrevChannelsInternal == 1 && id == 0) {
        state_Fxx[1].sCmn.resampler_state = state_Fxx[0].sCmn.resampler_state;
      }
      auto* right = buf + nSamplesFromInput;
      for (int n = 0; n < nSamplesFromInput; ++n) {
        buf[n] = normalized_pcm16(samplesIn[2 * n]);
        right[n] = normalized_pcm16(samplesIn[2 * n + 1]);
      }
    } else if (stereo_input) {
      const auto saturate_input = [](float scaled) noexcept {
        scaled = scaled > -32768.f ? scaled : -32768.f;
        scaled = scaled < 32767.f ? scaled : 32767.f;
        return pcm_float2int(scaled);
      };
      for (int n = 0; n < nSamplesFromInput; ++n) {
        const float left = samplesIn[2 * n] * 32768.f;
        const float right = samplesIn[2 * n + 1] * 32768.f;
        if (left >= -32768.f && left <= 32767.f && right >= -32768.f && right <= 32767.f) {
          const float mean = std::midpoint(left, right);
          buf[n] = static_cast<opus_int16>(pcm_float2int(std::clamp(mean, -32768.f, 32767.f)));
        } else {
          const int sum = saturate_input(left) + saturate_input(right);
          buf[n] = static_cast<opus_int16>(rounded_rshift(sum, 1));
        }
      }
    } else {
      celt_float2int16_c(samplesIn, buf, static_cast<std::size_t>(nSamplesFromInput));
    }
    const bool projected = stereo_coding && nSamplesToBuffer == state_Fxx[0].sCmn.frame_length &&
                           silk_resampler_exact_third(state_Fxx[0].sCmn.resampler_state) && silk_resampler_exact_third(state_Fxx[1].sCmn.resampler_state);
    if (projected) {
      silk_resampler_joint(state_Fxx[0].sCmn.resampler_state, state_Fxx[1].sCmn.resampler_state, input_buffers[0].data() + 2,
                           input_buffers[1].data() + 2, buf, nSamplesFromInput);
    } else {
      resample_input(0, buf);
      if (stereo_coding)
        resample_input(1, buf + nSamplesFromInput);
    }
    if (blend_mono_resamplers) {
      resample_input(1, buf);
      for (int n = 0; n < nSamplesToBuffer; ++n) {
        input_buffers[0].data()[n + 2] =
            (input_buffers[0].data()[n + 2] + input_buffers[1].data()[n + 2]) >> 1;
      }
    }
    samplesIn += nSamplesFromInput * encControl->nChannelsAPI;
    nSamplesIn -= nSamplesFromInput;
    psEnc->allowBandwidthSwitch = 0;
    if (nSamplesToBuffer >= state_Fxx[0].sCmn.frame_length) {
      if (state_Fxx[0].sCmn.nFramesEncoded == 0 && !prefillFlag) {
        const std::array<opus_uint8, 2> icdf{
            static_cast<opus_uint8>(256 - (256 >> ((state_Fxx[0].sCmn.nFramesPerPacket + 1) * encControl->nChannelsInternal))), 0};
        const bool unfunded =
            psEnc->lbrr != nullptr && headroom_pending && !silk_fund_pending_lbrr(psEnc, state_Fxx, *encControl, funding, icdf.data());
        ec_enc_icdf(psRangeEnc, 0, icdf.data(), 8);
        if (psEnc->lbrr != nullptr) {
          coded_prefix_bits =
              silk_encode_previous_lbrr(psEnc, state_Fxx, *encControl, psRangeEnc, packet_has_lbrr, unfunded, headroom_pending);
          for (int channel = 0; channel < encControl->nChannelsInternal; ++channel) {
            if (funded_generate && !((packet_has_lbrr >> channel) & 1)) {
              auto& gain_increase = psEnc->lbrr->channels[static_cast<std::size_t>(channel)].gain_increase;
              gain_increase = (headroom_pending ? 7 : gain_increase) + lbrr_gain_reduction(channel, 0);
            }
          }
        }
      }
      silk_HP_variable_cutoff(state_Fxx);
      auto& state0 = state_Fxx[0].sCmn;
      const opus_int32 target_lbrr_bits = !prefillFlag && psEnc->lbrr != nullptr ? psEnc->lbrr->average_bits : coded_prefix_bits;
      const opus_int32 frameBits =
          std::max<opus_int32>(0, encControl->bitRate * encControl->payloadSize_ms / 1000 - target_lbrr_bits) / state0.nFramesPerPacket;
      opus_int32 TargetRate_bps = frameBits * (encControl->payloadSize_ms == 10 ? 100 : 50) - 2 * psEnc->nBitsExceeded;
      if (!prefillFlag && state0.nFramesEncoded > 0) {
        const opus_int32 bitsBalance = ec_tell(psRangeEnc) - coded_prefix_bits - frameBits * state0.nFramesEncoded;
        TargetRate_bps -= 2 * bitsBalance;
      }
      TargetRate_bps = std::clamp(TargetRate_bps, std::min(5000, encControl->bitRate),
                                  std::max(5000, encControl->bitRate) - 2 * std::min(0, psEnc->nBitsExceeded));
      opus_int32 MStargetRates_bps[2];
      const int frame_index = state0.nFramesEncoded;
      if (stereo_coding) {
        // Until the mid VAD has run since init, speech_activity_Q8 is its zero initializer, not observed inactivity. Prefill keeps the collapse.
        const bool allow_low_activity_collapse = prefillFlag != 0 || state0.sVAD.counter != silk_vad_initial_counter;
        silk_stereo_LR_to_MS(&psEnc->sStereo, &input_buffers[0].data()[2], &input_buffers[1].data()[2], psEnc->sStereo.predIx[frame_index],
                             &psEnc->sStereo.mid_only_flags[frame_index], MStargetRates_bps, TargetRate_bps, state0.speech_activity_Q8,
                             allow_low_activity_collapse, encControl->toMono, encControl->preserveStereo, state0.fs_kHz, state0.frame_length, projected);
        if (psEnc->sStereo.mid_only_flags[frame_index] == 0) {
          if (psEnc->prev_decode_only_middle == 1) {
            silk_reset_coding_state(&state_Fxx[1]);
          }
          silk_encode_do_VAD(&state_Fxx[1].sCmn, input_buffers[1].data());
        } else {
          state_Fxx[1].sCmn.VAD_flags[frame_index] = 0;
        }

        if (!prefillFlag) {
          silk_stereo_process_side_info<true>(psRangeEnc, psEnc->sStereo.predIx[frame_index], state_Fxx[1].sCmn.VAD_flags[frame_index] != 0, psEnc->sStereo.mid_only_flags[frame_index]);
        }
      } else {
        silk_stereo_swap_history(psEnc->sStereo.sMid, input_buffers[0].data(), state_Fxx[0].sCmn.frame_length);
      }
      silk_encode_do_VAD(&state_Fxx[0].sCmn, input_buffers[0].data());
      bool side_worth_protecting = false;
      if (!prefillFlag && psEnc->lbrr != nullptr && (psEnc->lbrr->channels[1].enabled & 3) && encControl->nChannelsInternal == 2 &&
          psEnc->sStereo.mid_only_flags[static_cast<std::size_t>(state0.nFramesEncoded)] == 0) {
        opus_int64 mid_energy = 0, side_energy = 0;
        for (int i = 0; i < state0.frame_length; ++i) {
          const opus_int32 mid_sample = input_buffers[0].data()[i + 1];
          const opus_int32 side_sample = input_buffers[1].data()[i + 1];
          mid_energy += static_cast<opus_int64>(mid_sample) * mid_sample;
          side_energy += static_cast<opus_int64>(side_sample) * side_sample;
        }
        side_worth_protecting = side_energy * 8 > mid_energy;
      }
      for (int n = 0; n < encControl->nChannelsInternal; ++n) {
        int maxBits = encControl->maxBits + (funding == nullptr ? 0 : funding->prefix_bits);
        const opus_int32 coded_prefix = std::min<opus_int32>(coded_prefix_bits, encControl->maxBits);
        const opus_int32 normal_capacity = encControl->maxBits - coded_prefix;
        if (tot_blocks == 2 && frame_index == 0) {
          maxBits = coded_prefix + normal_capacity * 3 / 5;
        } else if (tot_blocks == 3 && frame_index < 2)
          maxBits = coded_prefix + normal_capacity * (frame_index + 1) / 3;
        int useCBR = encControl->useCBR && frame_index == tot_blocks - 1;
        const opus_int32 channelRate_bps = stereo_coding ? MStargetRates_bps[n] : TargetRate_bps;
        if (encControl->nChannelsInternal == 2 && n == 0 && MStargetRates_bps[1] > 0) {
          useCBR = 0;
          opus_int32 side_reserve = 0;
          if (!prefillFlag) {
            const opus_int32 available_bits = std::max<opus_int32>(0, maxBits - static_cast<opus_int32>(ec_tell(psRangeEnc)));
            const opus_int32 total_rate = MStargetRates_bps[0] + MStargetRates_bps[1];
            side_reserve = static_cast<opus_int32>((static_cast<opus_int64>(available_bits) * MStargetRates_bps[1]) / total_rate);
          }
          maxBits -= side_reserve;
        }
        if (channelRate_bps > 0) {
          auto initial_target_bps = channelRate_bps;
          if (!prefillFlag) {
            const auto available_bits = std::max<opus_int32>(0, maxBits - static_cast<opus_int32>(ec_tell(psRangeEnc)));
            const auto capacity_samples = static_cast<opus_int64>(available_bits) * state_Fxx[n].sCmn.fs_kHz * 1000;
            if (static_cast<opus_int64>(initial_target_bps) * state_Fxx[n].sCmn.frame_length > capacity_samples)
              initial_target_bps = static_cast<opus_int32>(capacity_samples / state_Fxx[n].sCmn.frame_length);
          }
          silk_control_SNR(&state_Fxx[n].sCmn, initial_target_bps);
          const int condCoding = state0.nFramesEncoded - n <= 0 ? 0 : (n > 0 && psEnc->prev_decode_only_middle ? 1 : 2);
          auto* lbrr = psEnc->lbrr == nullptr ? nullptr : &psEnc->lbrr->channels[static_cast<std::size_t>(n)];
          auto* sealed = lbrr != nullptr && encControl->nChannelsAPI == 1 && state0.nFramesPerPacket == 3 &&
                                 state0.fs_kHz == 16 && encControl->useInBandFEC && encControl->packetLossPercentage > 0 &&
                                 !prefillFlag && !encControl->useCBR
                             ? &psEnc->lbrr->channels[1]
                             : nullptr;
          silk_encode_frame_FLP(&state_Fxx[n], lbrr, nBytesOut, psRangeEnc, condCoding, maxBits, useCBR,
                                lbrr_gain_reduction(n, encControl->packet_cbr ? 2 : 0),
                                n == 0 || (n == 1 && side_worth_protecting), input_buffers[n].data(), sealed);
        }
        state_Fxx[n].sCmn.nFramesEncoded++;
      }
      psEnc->prev_decode_only_middle = psEnc->sStereo.mid_only_flags[state0.nFramesEncoded - 1];
      if (*nBytesOut > 0 && state0.nFramesEncoded == state0.nFramesPerPacket) {
        int flags = 0;
        for (int n = 0; n < encControl->nChannelsInternal; ++n) {
          for (int i = 0; i < state_Fxx[n].sCmn.nFramesPerPacket; ++i)
            flags = wrap_shift_left(flags, 1) | state_Fxx[n].sCmn.VAD_flags[i];
          flags = wrap_shift_left(flags, 1) | ((packet_has_lbrr >> n) & 1);
        }
        ec_enc_patch_initial_bits(psRangeEnc, flags, (state0.nFramesPerPacket + 1) * encControl->nChannelsInternal);
        if (funding != nullptr && funding->reserved_bytes > 0) {
          const int virtual_bytes = (static_cast<int>(ec_tell_frac(psRangeEnc)) - funding->prefix_frac + 63) / 64;
          funding->silk_bytes = std::max(0, static_cast<int>(*nBytesOut) - virtual_bytes);
        }
        psEnc->nBitsExceeded += (*nBytesOut - (funding == nullptr ? 0 : funding->silk_bytes)) * 8;
        psEnc->nBitsExceeded -= static_cast<opus_int32>(encControl->bitRate * encControl->payloadSize_ms / 1000);
        psEnc->nBitsExceeded = std::clamp(psEnc->nBitsExceeded, -10000, 10000);
        const int switch_threshold =
            fixed_q<8>(0.05f) + silk_mul_wb(fixed_q<24>((1.0f - 0.05f) / 5000.0f), psEnc->timeSinceSwitchAllowed_ms);
        psEnc->allowBandwidthSwitch = state0.speech_activity_Q8 < switch_threshold;
        psEnc->timeSinceSwitchAllowed_ms = psEnc->allowBandwidthSwitch ? 0 : psEnc->timeSinceSwitchAllowed_ms + encControl->payloadSize_ms;
      }
      if (nSamplesIn != 0) {
        continue;
      }
    }
    break;
  }
  psEnc->nPrevChannelsInternal = encControl->nChannelsInternal;
  encControl->allowBandwidthSwitch = psEnc->allowBandwidthSwitch;
  encControl->inWBmodeWithoutVariableLP = state_Fxx[0].sCmn.fs_kHz == 16 && state_Fxx[0].sCmn.sLP.mode == 0;
  encControl->internalSampleRate = state_Fxx[0].sCmn.fs_kHz * 1000;
  encControl->stereoWidth_Q14 = encControl->toMono ? 0 : psEnc->sStereo.smth_width_Q14;
  if (prefillFlag) {
    encControl->payloadSize_ms = saved_payload_size_ms;
    encControl->complexity = saved_complexity;
    for (int n = 0; n < encControl->nChannelsInternal; ++n)
      state_Fxx[n].sCmn.prefillFlag = 0;
  }
  encControl->signalType = state_Fxx[0].sCmn.indices.signalType;
  encControl->offset = silk_Quantization_Offsets_Q10[state_Fxx[0].sCmn.indices.signalType >> 1][state_Fxx[0].sCmn.indices.quantOffsetType];
}

namespace {
void assign_error(int* error, int value) noexcept {
  if (error != nullptr) {
    *error = value;
  }
}

static inline bool init_derived_tables() noexcept {
  static const bool ready = []() noexcept {
    if (!fill_celt_tables(celt_tables)) {
      return false;
    }
    silk_fill_nlsf_weights(silk_NLSF_CB1_Wght_Q9, silk_NLSF_CB1_NB_MB_Q8, 10);
    silk_fill_nlsf_weights(silk_NLSF_CB1_WB_Wght_Q9, silk_NLSF_CB1_WB_Q8, 16);
    return true;
  }();
  return ready;
}

template <bool Encoder>
[[nodiscard]] auto create_codec_state(int Fs, int channels, int application, int* error) noexcept -> std::conditional_t<Encoder, OpusEncoder, OpusDecoder>* {
  const bool valid_args = is_supported_sample_rate(Fs) && is_supported_channel_count(channels) &&
                          (!Encoder || application == OPUS_APPLICATION_VOIP || application == OPUS_APPLICATION_AUDIO ||
                           application == OPUS_APPLICATION_RESTRICTED_LOWDELAY);
  if (const int status = !valid_args ? OPUS_BAD_ARG : init_derived_tables() ? OPUS_OK
                                                                            : OPUS_INTERNAL_ERROR;
      status != OPUS_OK) {
    assign_error(error, status);
    return nullptr;
  }
  using state_type = std::conditional_t<Encoder, OpusEncoder, OpusDecoder>;
  using celt_type = std::conditional_t<Encoder, CeltEncoderInternal, CeltDecoderInternal>;
  const int celt_offset = Encoder ? encoder_celt_offset(channels, application) : align(sizeof(OpusDecoder)) + align(silk_decoder_get_size());
  const auto celt_samples = Encoder ? celt_encoder_storage_count(channels) : celt_decoder_storage_count(channels);
  auto* allocation = std::malloc(static_cast<std::size_t>(celt_offset + static_cast<int>(sizeof(celt_type) + celt_samples * sizeof(celt_sig))));
  if (allocation == nullptr) {
    assign_error(error, OPUS_ALLOC_FAIL);
    return nullptr;
  }
  auto* state = std::construct_at(static_cast<state_type*>(allocation));
  auto* celt = offset_ptr<celt_type>(state, celt_offset);
  state->stream_channels = state->channels = channels;
  state->Fs = Fs;
  celt_init(celt, Fs, channels, celt_samples);
  if constexpr (Encoder) {
    std::uninitialized_value_construct_n(encoder_delay_buffer(state), encoder_delay_buffer_count(channels, application));
    state->silk_enc_offset = encoder_silk_offset(channels, application);
    state->celt_enc_offset = celt_offset;
    const bool use_silk = encoder_uses_silk(application);
    if (use_silk) {
      auto* silk = std::construct_at(encoder_silk_state(state));
      std::uninitialized_default_construct_n(silk_encoder_channel_states(silk), static_cast<std::size_t>(channels));
      reset_encoder_silk_state(state);
    }
    state->silk_mode.API_sampleRate = Fs;
    state->silk_mode.complexity = 9;
    state->use_vbr = 1;
    state->vbr_constraint = 1;
    state->user_bitrate_bps = -1000;
    state->application = application;
    state->encoder_buffer = use_silk ? Fs / 100 : 0;
    state->delay_compensation = Fs / 250;
    set_ref_encoder_defaults(state);
    celt->complexity = state->silk_mode.complexity;
  } else {
    std::memset(decoder_silk_state(state), 0, static_cast<std::size_t>(silk_decoder_get_size()));
  }
  assign_error(error, OPUS_OK);
  return state;
}

template <typename T> [[nodiscard]] static inline auto ctl_write_value(va_list& ap, T value) noexcept -> int {
  auto* out = va_arg(ap, T*);
  if (out == nullptr) {
    return OPUS_BAD_ARG;
  }
  *out = value;
  return OPUS_OK;
}

template <int Maximum, typename Apply> [[nodiscard]] static inline auto ctl_apply_bounded(va_list& ap, Apply&& apply) noexcept -> int {
  const auto value = va_arg(ap, opus_int32);
  return value < 0 || value > Maximum ? OPUS_BAD_ARG : apply(value);
}

template <int Maximum, typename... Commit> [[nodiscard]] static inline auto ctl_read_bounded(va_list& ap, int& destination, Commit&&... commit) noexcept -> int {
  return ctl_apply_bounded<Maximum>(ap, [&](opus_int32 value) {
    destination = value;
    (commit(), ...);
    return OPUS_OK;
  });
}

[[nodiscard]] auto dispatch_encoder_control(OpusEncoder* st, int request, va_list& ap) noexcept -> int {
  switch (request) {
  case OPUS_SET_BITRATE_REQUEST:
  case OPUS_SET_VBR_REQUEST:
  case OPUS_SET_VBR_CONSTRAINT_REQUEST: {
    if (request == OPUS_SET_BITRATE_REQUEST) {
      auto value = va_arg(ap, opus_int32);
      if (value > 0) {
        value = std::clamp(value, static_cast<opus_int32>(500), static_cast<opus_int32>(750000 * st->channels));
      } else if (value != OPUS_AUTO && value != OPUS_BITRATE_MAX) {
        return OPUS_BAD_ARG;
      }
      st->user_bitrate_bps = value;
    } else if (const auto error = ctl_read_bounded<1>(ap, request == OPUS_SET_VBR_REQUEST ? st->use_vbr : st->vbr_constraint); error != OPUS_OK) {
      return error;
    }
    reset_vbr_budget(st);
    st->rate_servo_bits = 0;
    return OPUS_OK;
  }
  case OPUS_GET_BITRATE_REQUEST:
    return ctl_write_value(ap, user_bitrate_to_bitrate(st, st->prev_framesize ? st->Fs / st->prev_framesize : 400, 1276));
  case OPUS_GET_VBR_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->use_vbr));
  case OPUS_SET_DTX_REQUEST:
    return ctl_read_bounded<1>(ap, st->use_dtx, [&] {
      st->nb_no_activity_ms_Q1 = 0;
      st->dtx_smoothed_energy = 0;
    });
  case OPUS_GET_DTX_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->use_dtx));
  case OPUSCPP_SET_VOICE_DENOISE_REQUEST:
    return ctl_apply_bounded<1>(ap, [&](opus_int32 value) {
      if (value == 0) {
        std::free(st->voice_denoise);
        st->voice_denoise = nullptr;
      } else if (st->application == OPUS_APPLICATION_VOIP && st->channels == 1 && st->voice_denoise == nullptr) {
        st->voice_denoise = static_cast<VoiceDenoiseState*>(std::malloc(sizeof(VoiceDenoiseState)));
        if (st->voice_denoise == nullptr) {
          return OPUS_ALLOC_FAIL;
        }
        reset_voice_denoise_state(*st->voice_denoise);
      }
      return OPUS_OK;
    });
  case OPUSCPP_GET_VOICE_DENOISE_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->voice_denoise != nullptr));
  case OPUS_GET_VBR_CONSTRAINT_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->vbr_constraint));
  case OPUS_SET_COMPLEXITY_REQUEST:
    return ctl_read_bounded<10>(ap, st->silk_mode.complexity, [&] {
      encoder_celt_state(st)->complexity = st->silk_mode.complexity;
    });
  case OPUS_GET_COMPLEXITY_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->silk_mode.complexity));
  case OPUS_SET_INBAND_FEC_REQUEST:
    return ctl_apply_bounded<2>(ap, [&](opus_int32 value) {
      if (value != 0 && !ensure_encoder_lbrr_state(st)) {
        return OPUS_ALLOC_FAIL;
      }
      st->silk_mode.useInBandFEC = value;
      if (!value) {
        st->silk_mode.LBRR_coded = 0;
      }
      return OPUS_OK;
    });
  case OPUS_GET_INBAND_FEC_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->silk_mode.useInBandFEC));
  case OPUS_SET_PACKET_LOSS_PERC_REQUEST:
    return ctl_read_bounded<100>(ap, st->silk_mode.packetLossPercentage, [&] {
      encoder_celt_state(st)->loss_rate = static_cast<opus_uint8>(st->silk_mode.packetLossPercentage);
    });
  case OPUS_GET_PACKET_LOSS_PERC_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->silk_mode.packetLossPercentage));
  case OPUS_GET_LOOKAHEAD_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->Fs / 400 + encoder_delay_compensation(st)));
  case OPUS_GET_FINAL_RANGE_REQUEST:
    return ctl_write_value(ap, st->rangeFinal);
  case OPUS_GET_IN_DTX_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(encoder_is_in_dtx(st)));
  case OPUS_RESET_STATE:
    reset_ref_encoder_state(st, encoder_celt_state(st));
    return OPUS_OK;
  default:
    return OPUS_UNIMPLEMENTED;
  }
}

[[nodiscard]] auto dispatch_decoder_control(OpusDecoder* st, int request, va_list& ap) noexcept -> int {
  switch (request) {
  case OPUS_GET_LAST_PACKET_DURATION_REQUEST:
    return ctl_write_value(ap, static_cast<opus_int32>(st->last_packet_duration));
  case OPUS_GET_FINAL_RANGE_REQUEST:
    return ctl_write_value(ap, st->rangeFinal);
  case OPUSCPP_SET_DECODE_POSTFILTER_REQUEST:
    return ctl_apply_bounded<3>(ap, [](opus_int32) {
      return OPUS_OK;
    });
  case OPUSCPP_GET_DECODE_POSTFILTER_REQUEST:
    return ctl_write_value(ap, opus_int32{0});
  case OPUS_RESET_STATE: {
    celt_decoder_reset_state(decoder_celt_state(st));
    silk_ResetDecoder(decoder_silk_state(st));
    zero_object_tail(*st, offsetof(OpusDecoder, stream_channels));
    st->stream_channels = st->channels;
    return OPUS_OK;
  }
  default:
    return OPUS_UNIMPLEMENTED;
  }
}
}

OpusEncoder* opus_encoder_create(int Fs, int channels, int application, int* error) noexcept {
  return create_codec_state<true>(Fs, channels, application, error);
}

void opus_encoder_destroy(OpusEncoder* st) noexcept {
  if (st != nullptr) {
    if (encoder_uses_silk(st->application)) {
      std::free(encoder_silk_state(st)->lbrr);
    }
    std::free(st->voice_denoise);
  }
  std::free(st);
}

int opus_encoder_ctl(OpusEncoder* st, int request, ...) noexcept {
  va_list ap;
  va_start(ap, request);
  const int ret = st == nullptr ? OPUS_BAD_ARG : dispatch_encoder_control(st, request, ap);
  va_end(ap);
  return ret;
}

OpusDecoder* opus_decoder_create(int Fs, int channels, int* error) noexcept {
  return create_codec_state<false>(Fs, channels, 0, error);
}

void opus_decoder_destroy(OpusDecoder* st) noexcept {
  if (st != nullptr) {
    auto* decoder = decoder_silk_state(st);
    silk_release_decoder_channel(decoder->channel_state);
    silk_release_decoder_channel(decoder->side_channel_state);
  }
  std::free(st);
}

int opus_decoder_ctl(OpusDecoder* st, int request, ...) noexcept {
  va_list ap;
  va_start(ap, request);
  const int ret = st == nullptr ? OPUS_BAD_ARG : dispatch_decoder_control(st, request, ap);
  va_end(ap);
  return ret;
}

[[nodiscard]] auto opus_strerror(int error) noexcept -> const char* {
  static constexpr char messages[] =
      "success\0invalid argument\0buffer too small\0internal error\0corrupted stream\0request not implemented\0invalid "
      "state\0memory allocation failed\0unknown error";
  static constexpr std::array<unsigned char, 9> offsets{0, 8, 25, 42, 57, 74, 98, 112, 137};
  const auto index = (error <= 0 && error >= -7) ? static_cast<unsigned>(-error) : 8U;
  return messages + offsets[index];
}

#if defined(OPUSCPP_X86_TARGET_SCOPE)
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif
#undef OPUSCPP_X86_TARGET_SCOPE
#endif
