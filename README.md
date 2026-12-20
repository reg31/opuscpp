# opuscpp

The current figures use benchmark corpus replacement-benchmark-v2 with 99 pinned audio fixtures, including corrected clean references for two contaminated speech inputs and the multilingual composite. Current and official measurements share these inputs. Quality values from earlier fixture sets retain their original baseline.

`opuscpp` is a C++23 implementation of the standard Opus single-stream codec API,
derived from [Xiph's official Opus project](https://github.com/xiph/opus) version 1.6.1.
It uses AVX2 intrinsics on x86-64 and NEON intrinsics on AArch64 by default.

To embed the codec, compile `src/opus_codec.cpp` with your application and include
`src/opus_codec.h`. See the [source guide](src/README.md) for build options and the
supported API and CTLs.

Minimal integration looks like:

```cpp
#include "opus_codec.h"
```

## Highlights

- C++23 source embedding with no separate library.
- AVX2 intrinsics on x86-64 and NEON intrinsics on AArch64 by default.
  Define `OPUSCPP_NO_SIMD` to select the portable C++ paths.
- Standard Opus packet format and a focused single-stream API/CTL subset.
- Optional in-band FEC, guarded DTX and a mono-VOIP denoiser, each disabled by default.

## Quick start

Keep the three files in `src/` together. Include `opus_codec.h` where you use the API and compile
`opus_codec.cpp` with your application. For x86-64 CPUs without AVX2, define `OPUSCPP_NO_SIMD`
when compiling the codec. Portable builds also support embedding just `opus_codec.cpp` and `opus_codec.h`.

Use the normal supported Opus-style API:

```cpp
#include "opus_codec.h"

int err = OPUS_OK;
OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
opus_encoder_ctl(enc, OPUS_SET_BITRATE(48000));

opus_int16 pcm_i16[960 * 2] = {};
unsigned char packet[1500];
const int bytes = opus_encode(enc, std::span{pcm_i16}, std::span{packet});

opus_encoder_destroy(enc);
```

No prebuilt DLL or static library is required; this repository is intended to be embedded from
source. The repository intentionally does not ship a top-level `CMakeLists.txt`; consumers are
expected to add `src/opus_codec.cpp` to their own build.

For an existing C or C++ caller that includes `<opus.h>`, compile the codec with
[`OPUSCPP_C_ABI`](src/README.md#linking-an-existing-single-stream-caller) and keep the caller's
header. This covers the 12 single-stream functions listed below.

## Supported API surface

See `src/README.md` for the supported functions, constants, and CTLs. The short version:

- Encoder: create/destroy/ctl, `opus_encode`, `opus_encode_float`, and a zero-copy C++23 `std::span` overload for `opus_encode`.
- Decoder: create/destroy/ctl, `opus_decode`, `opus_decode_float`, and a zero-copy C++23 `std::span` overload for `opus_decode`.
- Utility: `opus_packet_get_nb_samples`, `opus_strerror`.
- CTLs: bitrate, VBR, constrained VBR, in-band FEC, expected packet loss, guarded DTX, complexity, reset, final range, last packet duration, plus `OPUSCPP_SET_VOICE_DENOISE(x)`, see the [measured speech-processing quality and cost](https://github.com/reg31/opuscpp/tree/main/tests#optional-speech-denoiser).

Unsupported families include custom Opus, multistream helpers, repacketizer helpers, projection
APIs, and unsupported CTLs not listed in `src/README.md`.

## Published benchmark snapshot vs official Opus

Both builds use `-O2 -DNDEBUG`. The official Opus build enables x86 intrinsics. Measurements use Windows MinGW GCC 16.2 / AMD Ryzen 7 8840HS, nine 60-second stereo AUDIO runs. Ratios above `1.00x` indicate faster processing. [Complete metrics](tests/metrics/README.md).

| Bitrate | AUDIO encode speed vs official | AUDIO decode speed vs official | PESQ-style delta | ViSQOL-style delta | opuscpp effective bitrate | official Opus effective bitrate |
|---:|---:|---:|---:|---:|---:|---:|
| 16&nbsp;kbps | 1.328x | 2.674x | +0.5554 | +0.3132 | 16.771 kbps | 17.065 kbps |
| 24&nbsp;kbps | 1.380x | 1.871x | +0.6136 | +0.1478 | 25.103 kbps | 25.229 kbps |
| 32&nbsp;kbps | 1.372x | 1.847x | +0.5224 | +0.0940 | 33.603 kbps | 33.613 kbps |
| 48&nbsp;kbps | 1.363x | 1.756x | +0.6600 | +0.0649 | 48.457 kbps | 48.560 kbps |
| 64&nbsp;kbps | 1.466x | 1.657x | +0.6615 | +0.0497 | 64.485 kbps | 64.613 kbps |
| 96&nbsp;kbps | 1.440x | 1.699x | +0.3992 | +0.0383 | 96.408 kbps | 96.697 kbps |
| 128&nbsp;kbps | 1.510x | 1.751x | +0.2713 | +0.0293 | 128.407 kbps | 128.759 kbps |
| 192&nbsp;kbps | 1.500x | 1.767x | +0.0754 | +0.0182 | 192.404 kbps | 192.900 kbps |
| 256&nbsp;kbps | 1.849x | 2.086x | +0.0359 | +0.0139 | 256.400 kbps | 256.737 kbps |

At 256 kbps, timing varied across runs. Three isolated repeats gave a median of 1.482x for encoding and 1.839x for decoding. [Timing details](tests/metrics/README.md#speed-and-processing-costs).

VOIP mono speech-like quality spot check (phase-integrated voiced/formant fixture with 30 dB breath-noise SNR):

| Bitrate | PESQ-style delta | ViSQOL-style delta | opuscpp effective bitrate | official Opus effective bitrate |
|---:|---:|---:|---:|---:|
| 16&nbsp;kbps | +0.1911 | +0.0372 | 15.675 kbps | 12.072 kbps |
| 24&nbsp;kbps | +0.1772 | +0.0131 | 24.167 kbps | 24.020 kbps |
| 32&nbsp;kbps | +0.2084 | +0.0133 | 32.188 kbps | 32.088 kbps |
| 48&nbsp;kbps | +0.2925 | +0.0063 | 48.221 kbps | 48.409 kbps |
| 64&nbsp;kbps | +0.3821 | +0.0072 | 64.253 kbps | 64.515 kbps |
| 96&nbsp;kbps | +0.6923 | +0.0075 | 96.187 kbps | 96.499 kbps |
| 128&nbsp;kbps | +0.8667 | +0.0053 | 128.137 kbps | 128.489 kbps |
| 192&nbsp;kbps | +1.1001 | +0.0058 | 192.069 kbps | 192.472 kbps |
| 256&nbsp;kbps | +1.1016 | +0.0057 | 256.057 kbps | 256.464 kbps |

## Memory snapshot

Memory uses 256 instances per group across three fresh processes with FEC and denoising disabled; values are process-private allocation deltas.

| State | opuscpp | official Opus | Difference |
|---:|---:|---:|---:|
| Encoder mono | 22,832 B | 31,696 B | -28.0% |
| Encoder stereo | 34,624 B | 48,880 B | -29.2% |
| Decoder mono | 10,784 B | 18,368 B | -41.3% |
| Decoder stereo | 18,320 B | 27,392 B | -33.1% |

## Compatibility coverage

**RFC 8251 decode conformance — PASS (24/24).**

In the legacy RFC 6716 comparison, opuscpp and pinned official Opus both scored
14/24 and missed the same 10 cases.

[Build and run instructions](tests/README.md) · [Detailed metrics](tests/metrics/README.md).

## License

This project is derived from Opus 1.6.1 and retains the upstream Opus license text in `LICENSE`.

## Real-world use: Melo

`opuscpp` powers the voice path in Melo, an ultra-lightweight translator built for fast, natural
conversations across languages. The goal is the same as this codec: no bloat, no lag, just clear
human connection.

Available on [Android](https://play.google.com/store/apps/details?id=dands.technologies.melo),
[Windows](https://storage.googleapis.com/dnstech-release/executables/Melo.exe),
[iOS](https://apps.apple.com/us/app/melo/id1037721120), and
[macOS](https://apps.apple.com/us/app/melo/id1037721124?mt=12).
