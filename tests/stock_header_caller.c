#include <opus.h>
#include <stdio.h>
#include <string.h>

#define CHECK(test)                                                                                                         \
  do {                                                                                                                      \
    if (!(test)) {                                                                                                          \
      fprintf(stderr, "%d Hz, %d channel(s), application %d, line %d: %s\n", rate, channels, application, __LINE__, #test); \
      return 1;                                                                                                             \
    }                                                                                                                       \
  } while (0)

static int check_stream(int rate, int channels, int application) {
  int error = OPUS_BAD_ARG;
  OpusEncoder* encoder = opus_encoder_create(rate, channels, application, &error);
  CHECK(encoder && error == OPUS_OK);
  OpusDecoder* decoder = opus_decoder_create(rate, channels, &error);
  CHECK(decoder && error == OPUS_OK);

  opus_int32 value = 0;
  CHECK(opus_encoder_ctl(encoder, OPUS_SET_BITRATE(32000)) == OPUS_OK);
  CHECK(opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(10)) == OPUS_OK);
  CHECK(opus_encoder_ctl(encoder, OPUS_GET_LOOKAHEAD(&value)) == OPUS_OK);
  CHECK(value == (application == OPUS_APPLICATION_RESTRICTED_LOWDELAY ? rate / 400 : rate * 13 / 2000));
  CHECK(opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(11)) == OPUS_BAD_ARG);
  CHECK(opus_encoder_ctl(encoder, OPUS_GET_COMPLEXITY(&value)) == OPUS_OK && value == 10);

  const int frame = rate / 50;
  opus_int16 input[1920], output[1920];
  float float_input[1920], float_output[1920];
  unsigned char packet[1276];
  for (int i = 0; i < frame * channels; ++i) {
    input[i] = (opus_int16)((i % 241 - 120) * 70);
    float_input[i] = input[i] / 32768.f;
  }

  for (int vbr = 1; vbr >= 0; --vbr) {
    const int bitrate = vbr ? 32000 : 24000;
    CHECK(opus_encoder_ctl(encoder, OPUS_SET_BITRATE(bitrate)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder, OPUS_SET_VBR(vbr)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder, OPUS_RESET_STATE) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder, OPUS_GET_BITRATE(&value)) == OPUS_OK && value == bitrate);
    CHECK(opus_encoder_ctl(encoder, OPUS_GET_VBR(&value)) == OPUS_OK && value == vbr);
    CHECK(opus_decoder_ctl(decoder, OPUS_RESET_STATE) == OPUS_OK);

    for (int i = 0; i < 8; ++i) {
      const int bytes = i % 2 ? opus_encode_float(encoder, float_input, frame, packet, sizeof packet)
                              : opus_encode(encoder, input, frame, packet, sizeof packet);
      CHECK(bytes > 0 && bytes <= (int)sizeof packet && (vbr || bytes == 60));
      CHECK(opus_packet_get_nb_samples(packet, bytes, rate) == frame);
      const int decoded = i % 2 ? opus_decode_float(decoder, packet, bytes, float_output, frame, 0)
                                : opus_decode(decoder, packet, bytes, output, frame, 0);
      CHECK(decoded == frame);
      CHECK(opus_decoder_ctl(decoder, OPUS_GET_LAST_PACKET_DURATION(&value)) == OPUS_OK && value == frame);
      opus_uint32 encoded_range = 0, decoded_range = 0;
      CHECK(opus_encoder_ctl(encoder, OPUS_GET_FINAL_RANGE(&encoded_range)) == OPUS_OK);
      CHECK(opus_decoder_ctl(decoder, OPUS_GET_FINAL_RANGE(&decoded_range)) == OPUS_OK);
      CHECK(decoded_range == encoded_range);
    }
    CHECK(opus_decode(decoder, NULL, 0, output, frame, 0) == frame);
  }

  if (application == OPUS_APPLICATION_VOIP && rate <= 16000) {
    const int samples = rate * 60 / 1000;
    memset(input, 0, sizeof input);
    CHECK(opus_encoder_ctl(encoder, OPUS_SET_VBR(1)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder, OPUS_RESET_STATE) == OPUS_OK);
    CHECK(opus_encode(encoder, input, samples, packet, sizeof packet) > 0);
    CHECK(opus_encoder_ctl(encoder, OPUS_SET_BITRATE(OPUS_AUTO)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder, OPUS_GET_BITRATE(&value)) == OPUS_OK && value == rate * channels + 60 * rate / samples);
  }

  CHECK(strcmp(opus_strerror(OPUS_OK), "success") == 0);
  opus_encoder_destroy(encoder);
  opus_decoder_destroy(decoder);
  return 0;
}

int main(void) {
  const int rates[] = {8000, 12000, 16000, 24000, 48000};
  const int applications[] = {OPUS_APPLICATION_VOIP, OPUS_APPLICATION_AUDIO, OPUS_APPLICATION_RESTRICTED_LOWDELAY};
  for (size_t i = 0; i < sizeof rates / sizeof *rates; ++i)
    for (size_t j = 0; j < sizeof applications / sizeof *applications; ++j)
      for (int channels = 1; channels <= 2; ++channels)
        if (check_stream(rates[i], channels, applications[j]))
          return 1;
  puts("Single-stream caller passed");
  return 0;
}
