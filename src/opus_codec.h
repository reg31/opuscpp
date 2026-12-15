#ifndef OPUSCPP_OPUS_CODEC_H
#define OPUSCPP_OPUS_CODEC_H

#include <cstdint>
#include <memory>
#include <span>

using opus_int16 = std::int16_t;
using opus_int32 = std::int32_t;
using opus_uint32 = std::uint32_t;

inline constexpr int OPUS_OK = 0;
inline constexpr int OPUS_BAD_ARG = -1;
inline constexpr int OPUS_BUFFER_TOO_SMALL = -2;
inline constexpr int OPUS_INTERNAL_ERROR = -3;
inline constexpr int OPUS_INVALID_PACKET = -4;
inline constexpr int OPUS_UNIMPLEMENTED = -5;
inline constexpr int OPUS_INVALID_STATE = -6;
inline constexpr int OPUS_ALLOC_FAIL = -7;

inline constexpr int OPUS_APPLICATION_VOIP = 2048;
inline constexpr int OPUS_APPLICATION_AUDIO = 2049;
inline constexpr int OPUS_APPLICATION_RESTRICTED_LOWDELAY = 2051;

inline constexpr int OPUS_AUTO = -1000;
inline constexpr int OPUS_BITRATE_MAX = -1;

inline constexpr int OPUS_SET_BITRATE_REQUEST = 4002;
inline constexpr int OPUS_GET_BITRATE_REQUEST = 4003;
inline constexpr int OPUS_SET_VBR_REQUEST = 4006;
inline constexpr int OPUS_GET_VBR_REQUEST = 4007;
inline constexpr int OPUS_SET_COMPLEXITY_REQUEST = 4010;
inline constexpr int OPUS_GET_COMPLEXITY_REQUEST = 4011;
inline constexpr int OPUS_SET_INBAND_FEC_REQUEST = 4012;
inline constexpr int OPUS_GET_INBAND_FEC_REQUEST = 4013;
inline constexpr int OPUS_SET_PACKET_LOSS_PERC_REQUEST = 4014;
inline constexpr int OPUS_GET_PACKET_LOSS_PERC_REQUEST = 4015;
inline constexpr int OPUS_SET_DTX_REQUEST = 4016;
inline constexpr int OPUS_GET_DTX_REQUEST = 4017;
inline constexpr int OPUS_SET_VBR_CONSTRAINT_REQUEST = 4020;
inline constexpr int OPUS_GET_VBR_CONSTRAINT_REQUEST = 4021;
inline constexpr int OPUS_GET_LOOKAHEAD_REQUEST = 4027;
inline constexpr int OPUS_RESET_STATE = 4028;
inline constexpr int OPUS_GET_FINAL_RANGE_REQUEST = 4031;
inline constexpr int OPUS_GET_LAST_PACKET_DURATION_REQUEST = 4039;
inline constexpr int OPUS_GET_IN_DTX_REQUEST = 4049;
inline constexpr int OPUSCPP_SET_DECODE_POSTFILTER_REQUEST = 5100;
inline constexpr int OPUSCPP_GET_DECODE_POSTFILTER_REQUEST = 5101;
inline constexpr int OPUSCPP_SET_VOICE_DENOISE_REQUEST = 5102;
inline constexpr int OPUSCPP_GET_VOICE_DENOISE_REQUEST = 5103;

#define OPUS_SET_BITRATE(x) OPUS_SET_BITRATE_REQUEST, static_cast<int>(x)
#define OPUS_GET_BITRATE(x) OPUS_GET_BITRATE_REQUEST, (x)
#define OPUS_SET_COMPLEXITY(x) OPUS_SET_COMPLEXITY_REQUEST, static_cast<int>(x)
#define OPUS_GET_COMPLEXITY(x) OPUS_GET_COMPLEXITY_REQUEST, (x)
#define OPUS_SET_VBR(x) OPUS_SET_VBR_REQUEST, static_cast<int>(x)
#define OPUS_GET_VBR(x) OPUS_GET_VBR_REQUEST, (x)
#define OPUS_SET_INBAND_FEC(x) OPUS_SET_INBAND_FEC_REQUEST, static_cast<int>(x)
#define OPUS_GET_INBAND_FEC(x) OPUS_GET_INBAND_FEC_REQUEST, (x)
#define OPUS_SET_PACKET_LOSS_PERC(x) OPUS_SET_PACKET_LOSS_PERC_REQUEST, static_cast<int>(x)
#define OPUS_GET_PACKET_LOSS_PERC(x) OPUS_GET_PACKET_LOSS_PERC_REQUEST, (x)
#define OPUS_SET_DTX(x) OPUS_SET_DTX_REQUEST, static_cast<int>(x)
#define OPUS_GET_DTX(x) OPUS_GET_DTX_REQUEST, (x)
#define OPUS_SET_VBR_CONSTRAINT(x) OPUS_SET_VBR_CONSTRAINT_REQUEST, static_cast<int>(x)
#define OPUS_GET_VBR_CONSTRAINT(x) OPUS_GET_VBR_CONSTRAINT_REQUEST, (x)
#define OPUS_GET_LOOKAHEAD(x) OPUS_GET_LOOKAHEAD_REQUEST, (x)
#define OPUS_GET_IN_DTX(x) OPUS_GET_IN_DTX_REQUEST, (x)
#define OPUS_GET_FINAL_RANGE(x) OPUS_GET_FINAL_RANGE_REQUEST, (x)
#define OPUS_GET_LAST_PACKET_DURATION(x) OPUS_GET_LAST_PACKET_DURATION_REQUEST, (x)
#define OPUSCPP_SET_DECODE_POSTFILTER(x) OPUSCPP_SET_DECODE_POSTFILTER_REQUEST, static_cast<int>(x)
#define OPUSCPP_GET_DECODE_POSTFILTER(x) OPUSCPP_GET_DECODE_POSTFILTER_REQUEST, (x)
#define OPUSCPP_SET_VOICE_DENOISE(x) OPUSCPP_SET_VOICE_DENOISE_REQUEST, static_cast<int>(x)
#define OPUSCPP_GET_VOICE_DENOISE(x) OPUSCPP_GET_VOICE_DENOISE_REQUEST, (x)

inline constexpr int OPUS_FRAME_SIZE_2MS5 = 120;
inline constexpr int OPUS_FRAME_SIZE_5MS = 240;
inline constexpr int OPUS_FRAME_SIZE_10MS = 480;
inline constexpr int OPUS_FRAME_SIZE_20MS = 960;

struct OpusEncoder;
struct OpusDecoder;

#if defined(OPUSCPP_C_ABI)
extern "C" {
#endif

OpusEncoder* opus_encoder_create(int Fs, int channels, int application, int* error) noexcept;
void opus_encoder_destroy(OpusEncoder* st) noexcept;
int opus_encoder_ctl(OpusEncoder* st, int request, ...) noexcept;
int opus_encode(OpusEncoder* st, const opus_int16* pcm, int frame_size, unsigned char* data, int max_data_bytes) noexcept;
int opus_encode_float(OpusEncoder* st, const float* pcm, int frame_size, unsigned char* data, int max_data_bytes) noexcept;

OpusDecoder* opus_decoder_create(int Fs, int channels, int* error) noexcept;
void opus_decoder_destroy(OpusDecoder* st) noexcept;
int opus_decoder_ctl(OpusDecoder* st, int request, ...) noexcept;
int opus_decode(OpusDecoder* st, const unsigned char* data, int len, opus_int16* pcm, int frame_size, int decode_fec) noexcept;
int opus_decode_float(OpusDecoder* st, const unsigned char* data, int len, float* pcm, int frame_size, int decode_fec) noexcept;

int opus_packet_get_nb_samples(const unsigned char* data, int len, int Fs) noexcept;
const char* opus_strerror(int error) noexcept;

#if defined(OPUSCPP_C_ABI)
}
#endif

int opus_encode(OpusEncoder* st, std::span<const opus_int16> pcm, std::span<unsigned char> packet) noexcept;
int opus_decode(OpusDecoder* st, std::span<const unsigned char> packet, std::span<opus_int16> pcm, int decode_fec = 0) noexcept;

namespace std {
template <> struct default_delete<OpusEncoder> {
  constexpr default_delete() noexcept = default;
  void operator()(OpusEncoder* st) const noexcept {
    opus_encoder_destroy(st);
  }
};

template <> struct default_delete<OpusDecoder> {
  constexpr default_delete() noexcept = default;
  void operator()(OpusDecoder* st) const noexcept {
    opus_decoder_destroy(st);
  }
};
}

[[nodiscard]] inline auto make_opus_encoder(int Fs, int channels, int application, int* error) noexcept -> std::unique_ptr<OpusEncoder> {
  return std::unique_ptr<OpusEncoder>{opus_encoder_create(Fs, channels, application, error)};
}

[[nodiscard]] inline auto make_opus_decoder(int Fs, int channels, int* error) noexcept -> std::unique_ptr<OpusDecoder> {
  return std::unique_ptr<OpusDecoder>{opus_decoder_create(Fs, channels, error)};
}

#endif
