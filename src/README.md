# Source API

The current figures use benchmark corpus replacement-benchmark-v2 with 99 pinned audio fixtures, including corrected clean references for two contaminated speech inputs and the multilingual composite. Current and official measurements share these inputs. Quality values from earlier fixture sets retain their original baseline.

`src/` contains only the embeddable library:

- `opus_codec.h` - public API declarations and constants.
- `opus_codec.cpp` - C++23 implementation.
- `opus_simd.h` - internal AVX2 and NEON kernels for the default 64-bit builds.

Compile `opus_codec.cpp` directly in your application and include `opus_codec.h`.

## SIMD builds

The default build selects AVX2 intrinsics on x86-64 and NEON intrinsics on
AArch64 at compile time. Keep `opus_simd.h` beside `opus_codec.cpp`. The
x86-64 SIMD build requires AVX2 support in the CPU and operating system.

Define `OPUSCPP_NO_SIMD` when compiling `opus_codec.cpp` to select the portable
C++ paths. This build needs only `opus_codec.cpp` and `opus_codec.h`. ARM64EC
and other targets select the portable paths automatically.

The qualified SIMD configurations are GCC 16.2 on Windows x86-64 and Clang 21
from the Android NDK on AArch64. Use `-ffp-contract=off` when comparing
floating-point results across builds.

The current Windows AVX2 benchmark measures opuscpp ahead of pinned official Opus in
17/17 encoding cases and 17/17 decoding cases. [Full benchmark
results](../tests/metrics/README.md).

On the A9 Pro, the NEON encoder cut CPU time on a 16 kbps plucked-stereo clip by 22.8%
against the previous build and 7.5% against official Opus. These are the median savings
across 24 paired trials. Both builds of opuscpp produced identical packets and kept both
channels. Official Opus downmixed the opposite-phase channels to mono. [Device
timings](../tests/metrics/speed_run_metadata.json).

Separate A9 Pro tests measured 4.13% / 4.66% / 4.05% less encoding CPU time for the NEON
paired forward pitch FFT and 0.96% / 1.04% / 1.14% less for the 5–7-lag correlation tail
at 16, 24 and 48 kbps, respectively. Both variants matched the ARM baseline on packet
bytes and decoded PCM.

A9 Pro decoder tests also measured 3.3–5.8% less CPU time on Hybrid and wideband SILK
after vectorizing the twelve older LPC taps. The four newest taps remain scalar. Packed
2× upsampler output saved 7.2–16.5% across seven workloads using the resampler. Together
the changes saved 10.6–18.7% on those workloads. Both changes matched PCM16 and float
PCM on the eight decoder workloads and all 24 RFC 8251 streams.

The CELT decode body's 128-byte alignment controls code placement in GCC and
Clang AVX2 builds. The subframe call boundary preserves
floating-point status in the tested AArch64 Clang build. The cause of the
inlined build's status difference remains unresolved. Recheck floating-point
status when qualifying another compiler.

## Compatibility goal

The supported API mirrors the commonly used single-stream Opus API. It produces and consumes standard Opus packets, so decoder/encoder interoperability does not require custom packet handling. Existing user code can usually keep the same include-and-call pattern as official Opus, provided it stays within the supported CTL subset documented here.

Custom Opus is unsupported.

## Linking an existing single-stream caller

If your application already includes `<opus.h>` or `<opus/opus.h>` and uses only the
[public functions](#public-functions) and controls listed here, keep those includes and
compile `opus_codec.cpp` with `OPUSCPP_C_ABI`. Link that object in place of libopus with
a C++ linker. The flag gives the 12 pointer-based and utility functions C linkage.

```sh
c++ -std=c++23 -O2 -DOPUSCPP_C_ABI -c src/opus_codec.cpp -o opus_codec.o
c++ caller.o opus_codec.o -o application
```

Use one API header per translation unit. If any translation units use `opus_codec.h`,
give them the same linkage setting as the codec. The span overloads and ownership
helpers keep C++ linkage. Existing source-embedded C++ builds can leave the flag off.
`OPUSCPP_NO_SIMD` works independently of the linkage setting.

Create and destroy each state with the same implementation. This mode does not provide
the full library ABI or a shared state layout. For example,
callers that allocate their own state with `opus_encoder_get_size` and `opus_encoder_init`
need APIs outside this subset. Encoders can choose different valid packets at the same
requested bitrate.

## Public constants

Error/status constants:

- `OPUS_OK`
- `OPUS_BAD_ARG`
- `OPUS_BUFFER_TOO_SMALL`
- `OPUS_INTERNAL_ERROR`
- `OPUS_INVALID_PACKET`
- `OPUS_UNIMPLEMENTED`
- `OPUS_INVALID_STATE`
- `OPUS_ALLOC_FAIL`

Applications:

- `OPUS_APPLICATION_VOIP`
- `OPUS_APPLICATION_AUDIO`
- `OPUS_APPLICATION_RESTRICTED_LOWDELAY`

Bitrate helpers:

- `OPUS_AUTO`
- `OPUS_BITRATE_MAX`

Frame-size constants:

- `OPUS_FRAME_SIZE_2MS5`
- `OPUS_FRAME_SIZE_5MS`
- `OPUS_FRAME_SIZE_10MS`
- `OPUS_FRAME_SIZE_20MS`

## Public functions

Encoder:

```cpp
OpusEncoder* opus_encoder_create(int Fs, int channels, int application, int* error) noexcept;
void opus_encoder_destroy(OpusEncoder* st) noexcept;
int opus_encoder_ctl(OpusEncoder* st, int request, ...) noexcept;
int opus_encode(OpusEncoder* st, const int16_t* pcm, int frame_size, unsigned char* data, int max_data_bytes) noexcept;
int opus_encode(OpusEncoder* st, std::span<const int16_t> pcm, std::span<unsigned char> packet) noexcept;
int opus_encode_float(OpusEncoder* st, const float* pcm, int frame_size, unsigned char* data, int max_data_bytes) noexcept;
```

Float PCM is normally in `[-1, 1]`. Nonfinite samples or excessive input energy return `OPUS_BAD_ARG` before encoding.

Decoder:

```cpp
OpusDecoder* opus_decoder_create(int Fs, int channels, int* error) noexcept;
void opus_decoder_destroy(OpusDecoder* st) noexcept;
int opus_decoder_ctl(OpusDecoder* st, int request, ...) noexcept;
int opus_decode(OpusDecoder* st, const unsigned char* data, int len, int16_t* pcm, int frame_size, int decode_fec) noexcept;
int opus_decode(OpusDecoder* st, std::span<const unsigned char> packet, std::span<int16_t> pcm, int decode_fec = 0) noexcept;
int opus_decode_float(OpusDecoder* st, const unsigned char* data, int len, float* pcm, int frame_size, int decode_fec) noexcept;
```

The `std::span` overloads are zero-copy and derive the per-channel frame size or capacity from the codec's channel count and the supplied spans.

Utility:

```cpp
int opus_packet_get_nb_samples(const unsigned char* data, int len, int Fs) noexcept;
const char* opus_strerror(int error) noexcept;
```

C++ RAII helpers:

```cpp
std::unique_ptr<OpusEncoder> make_opus_encoder(int Fs, int channels, int application, int* error) noexcept;
std::unique_ptr<OpusDecoder> make_opus_decoder(int Fs, int channels, int* error) noexcept;
```

## Supported encoder CTLs

| CTL | Macro | Notes |
|---|---|---|
| `OPUS_SET_BITRATE_REQUEST` | `OPUS_SET_BITRATE(x)` | Supports explicit bps, `OPUS_AUTO`, and `OPUS_BITRATE_MAX`. |
| `OPUS_GET_BITRATE_REQUEST` | `OPUS_GET_BITRATE(&x)` | Returns current effective bitrate. |
| `OPUS_SET_VBR_REQUEST` | `OPUS_SET_VBR(x)` | `1` for VBR, `0` for CBR-style packet padding; default is VBR on. |
| `OPUS_GET_VBR_REQUEST` | `OPUS_GET_VBR(&x)` | Returns VBR setting. |
| `OPUS_SET_INBAND_FEC_REQUEST` | `OPUS_SET_INBAND_FEC(x)` | Accepts `0` (off), `1` (on and may force SILK), or `2` (on without forcing SILK for confidently music-like input); default is `0`. |
| `OPUS_GET_INBAND_FEC_REQUEST` | `OPUS_GET_INBAND_FEC(&x)` | Returns the in-band FEC setting. |
| `OPUS_SET_PACKET_LOSS_PERC_REQUEST` | `OPUS_SET_PACKET_LOSS_PERC(x)` | Sets expected packet loss from `0..100`; used to decide when FEC is worthwhile. |
| `OPUS_GET_PACKET_LOSS_PERC_REQUEST` | `OPUS_GET_PACKET_LOSS_PERC(&x)` | Returns expected packet loss. |
| `OPUS_SET_DTX_REQUEST` | `OPUS_SET_DTX(x)` | Enables guarded discontinuous transmission; default is off. |
| `OPUS_GET_DTX_REQUEST` | `OPUS_GET_DTX(&x)` | Returns the DTX setting. |
| `OPUS_GET_IN_DTX_REQUEST` | `OPUS_GET_IN_DTX(&x)` | Reports whether the encoder is currently suppressing inactive frames. |
| `OPUS_SET_VBR_CONSTRAINT_REQUEST` | `OPUS_SET_VBR_CONSTRAINT(x)` | Enables/disables constrained VBR; default is constrained VBR on. SILK-only and CELT-only frames use the additional packet-credit budget; hybrid frames use native rate control. Constrained VBR does not impose a universal per-packet ceiling. |
| `OPUS_GET_VBR_CONSTRAINT_REQUEST` | `OPUS_GET_VBR_CONSTRAINT(&x)` | Returns constrained-VBR setting. |
| `OPUS_SET_COMPLEXITY_REQUEST` | `OPUS_SET_COMPLEXITY(x)` | Accepts `0..10`; higher values enable more encoder analysis. |
| `OPUS_GET_COMPLEXITY_REQUEST` | `OPUS_GET_COMPLEXITY(&x)` | Returns effective complexity. |
| `OPUSCPP_SET_VOICE_DENOISE_REQUEST` | `OPUSCPP_SET_VOICE_DENOISE(x)` | Accepts `0` (off) or `1` (on) for the optional mono-VOIP broadband-noise suppressor; default is `0` and unsupported encoder configurations accept but ignore `1`. |
| `OPUSCPP_GET_VOICE_DENOISE_REQUEST` | `OPUSCPP_GET_VOICE_DENOISE(&x)` | Returns the voice-denoise setting. |
| `OPUS_GET_LOOKAHEAD_REQUEST` | `OPUS_GET_LOOKAHEAD(&x)` | Returns codec delay for pre-skip/time alignment: 312 samples at 48 kHz for VOIP/AUDIO and 120 for restricted low delay. |
| `OPUS_GET_FINAL_RANGE_REQUEST` | `OPUS_GET_FINAL_RANGE(&x)` | Final entropy range for validation/debug. |
| `OPUS_RESET_STATE` | `OPUS_RESET_STATE` | Resets encoder state while preserving encoder configuration CTLs. |

DTX reuses speech/music analysis, protects quiet or tonal content, and emits standard one-byte Opus DTX packets after sustained inactivity.

The optional voice denoiser targets sustained broadband capture noise in mono VOIP. It uses the existing three-region filter bank, preserves the noise estimate through speech, recovers gain immediately at speech onsets, and leaves frames unchanged while the measured noise is far below that estimate. It is disabled by default; reset clears its calibration.

```cpp
opus_encoder_ctl(encoder, OPUSCPP_SET_VOICE_DENOISE(1));
```

| Setting | Recommended use |
|---:|---|
| `0` (off) | Clean capture, music, stereo, non-VOIP applications, or external noise suppression. This is the default. |
| `1` (on) | Mono `OPUS_APPLICATION_VOIP` capture with sustained broadband noise. Stereo and other applications accept but ignore the request, so the getter remains `0`. |

Denoiser comparisons and boundary coverage are listed in [`tests/metrics/README.md`](../tests/metrics/README.md).

## In-band FEC

In-band FEC is optional and disabled by default. When enabled for SILK or hybrid packets, the
encoder can place a lower-rate copy of the previous speech frame in the next packet. CELT-only
packets cannot carry this redundancy. Its extra encoder state is allocated lazily on first enable
and released with the encoder. `opuscpp` spends more of the redundancy budget on recoverable
detail than official Opus and keeps a mono VOIP stream in a FEC-capable mode through
32&nbsp;kbps, or stereo through 48&nbsp;kbps, when packet protection is explicitly requested.
Mode `2` keeps confidently music-like input in CELT-only mode rather than forcing SILK solely for FEC; those
CELT-only packets cannot carry redundancy.

Quiet-frame protection uses the standard unvoiced signal type in the redundant copy; the main frame's activity classification is unchanged.

```cpp
opus_encoder_ctl(encoder, OPUS_SET_INBAND_FEC(1));
opus_encoder_ctl(encoder, OPUS_SET_PACKET_LOSS_PERC(10));
```

Recovery requires one packet of delay. If packet `N` is missing and packet `N+1` arrives, decode
`N+1` first with `decode_fec = 1` to recover `N`, then decode the same packet normally with
`decode_fec = 0` to obtain `N+1`. If no redundant frame is present, the decoder returns packet-loss concealment output. Recovery metrics and the full packet/configuration coverage are in [`tests/metrics/README.md`](../tests/metrics/README.md).

## PCM16 playback

`opus_decode` soft-clips peaks above full scale before rounding to PCM16. The
decoder tracks the end of each channel's waveform across packet boundaries.
Ordinary `opus_decode_float` calls return the unshaped samples and clear that
history. Loss concealment and FEC requests leave it unchanged. `OPUS_RESET_STATE`
clears it.

## Supported decoder CTLs

| CTL | Macro | Notes |
|---|---|---|
| `OPUS_GET_LAST_PACKET_DURATION_REQUEST` | `OPUS_GET_LAST_PACKET_DURATION(&x)` | Returns last decoded packet duration. |
| `OPUS_GET_FINAL_RANGE_REQUEST` | `OPUS_GET_FINAL_RANGE(&x)` | Final entropy range for validation/debug. |
| `OPUS_RESET_STATE` | `OPUS_RESET_STATE` | Resets decoder state. |

The retired opuscpp playback postfilter controls remain available to existing
`opus_codec.h` callers. `OPUSCPP_SET_DECODE_POSTFILTER(x)` accepts levels 0–3
without changing the audio, and `OPUSCPP_GET_DECODE_POSTFILTER(&x)` reports 0.
The [compatibility test](../tests/postfilter_bypass.cpp) covers both PCM formats.

## Unsupported API areas

Unsupported requests return `OPUS_UNIMPLEMENTED` or `OPUS_BAD_ARG` depending on the call. Notable unsupported areas:

- Custom Opus (`opus_custom_*`).
- Multistream/projection APIs.
- Repacketizer APIs.
- Bandwidth/signal/gain/LSB-depth CTLs not listed above.

This is deliberate: the implementation focuses on the common single-stream Opus API and keeps unused feature surfaces out of the public contract.
