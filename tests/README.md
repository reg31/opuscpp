# Tests and Metrics

The current figures use benchmark corpus replacement-benchmark-v1 with 97 pinned audio fixtures. Current and official measurements share these inputs. Quality values from earlier fixture sets retain their original baseline.

The current figures use benchmark corpus replacement-benchmark-v1 with 97 pinned audio fixtures. Current and official measurements share these inputs. Quality values from earlier fixture sets retain their original baseline.

This directory contains portable test harnesses and benchmark documentation for `opuscpp`.

## Voice conditioning release regression

[`voice_conditioning_release.cpp`](voice_conditioning_release.cpp) checks that provisional and normal cues use the same falling-score envelope, provisional state expires, rumble/DC protection still attacks promptly, and clean input recovers after contamination. Its 133 explicit checks remain active with `-DNDEBUG`; the previous coefficient selection fails 61 checks specific to the provisional fall. The harness includes the implementation and builds on its own:

```sh
g++ -std=c++23 -O2 -DNDEBUG -Isrc tests/voice_conditioning_release.cpp -o voice_conditioning_release_test
```

## NSQ quantization-level regression

[`nsq_quant_levels.cpp`](nsq_quant_levels.cpp) checks every clamped residual, all four offset cells and 15 Lambda boundary/extreme values in both zero-pulse modes: 7,495,800 comparisons of all six output fields. It checks lookup bounds before access and passes a null table pointer on the zero-pulse path. The harness includes the implementation and builds on its own:

```sh
g++ -std=c++23 -O2 -DNDEBUG -Isrc tests/nsq_quant_levels.cpp -o nsq_quant_levels_test
```

## Quick start

### Option 1 - Run the full conformance and benchmark report in one command (recommended)

The commands below download the current `opuscpp` test bundle and run the full
official-comparison/report flow automatically. You can run them from any folder: they create an
`opuscpp-report` workspace in your current folder, run the report workflow there, and keep the
downloaded checkout and generated artifacts so you can inspect them afterward. The final Markdown
report is saved at `./opuscpp-report/full_report.md`.

macOS / Linux:

```bash
/bin/sh -c "$(curl -fsSL https://raw.githubusercontent.com/reg31/opuscpp/main/tests/scripts/run_full_report.sh)"
```

Windows PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -Command "Invoke-WebRequest -Uri 'https://raw.githubusercontent.com/reg31/opuscpp/main/tests/scripts/run_full_report.ps1' -OutFile run_full_report.ps1; ./run_full_report.ps1"
```

These one-liners expect Python 3, a C++23 compiler, `git`, and `cmake` to already be installed and
available on your PATH. On Windows, add `-Cleanup` if you want the helper workspace removed at the
end.

### Option 2 - Manual prerequisites

Install the following yourself:

- Python 3
- A C++23 compiler (`g++`, `clang++`, or equivalent)
- `git`
- `cmake`
- either `ninja` or `make`

## Official comparison setup

The [December 2026 upstream sync](metrics/upstream_sync_2026-12-03.md)
records the changes reviewed and the new Xiph `main` reference at `20d68ddd`.

### Option 1 - Run the setup script (recommended)

This script can:

- clone official Opus (upstream `main`),
- build it as a static comparison build with intrinsics enabled,
- build the `opuscpp` decoder conformance harness,
- and download the RFC vector bundles into `tests/external/testvectors`.

macOS / Linux:

```bash
python3 tests/scripts/setup_official_compare.py --cxx c++
```

Windows:

```powershell
py tests\scripts\setup_official_compare.py --cxx g++
```

By default it downloads the current RFC 8251 vector bundle. To also fetch the legacy RFC 6716 bundle:

```bash
python3 tests/scripts/setup_official_compare.py --download-vectors both
```

### Option 2 - Manual setup

If you prefer to do it yourself, the equivalent manual steps are:

1. Obtain the official Opus RFC test vector set.
2. Build official Opus (upstream `main`) as a static library with intrinsics enabled at `-O2 -DNDEBUG`
   flags for the public benchmark comparison.
3. Build the `opuscpp` decoder harness.

## Optional local listening samples

Generate local listening samples:

```bash
python3 tests/generate_synthetic_wav.py --out tests/generated_audio
```

The generated files are ignored by git.

The mono "voice-like" fixture is a voiced formant synthesis: a glottal impulse train with an
accumulated-phase pitch contour (so the instantaneous pitch stays near the intended 120-140 Hz
range) shaped by three formant resonators, then gated by a syllable-rate envelope with breath
noise mixed at a controlled 30 dB SNR. It is a deterministic stress fixture, not recorded speech;
use a real 48 kHz mono WAV when a speech-representative check is needed. The
phase-modulated two-tone fixture is still generated as `synthetic_tonal_stress_mono.wav` for
tonal-stress testing.

## Optional WER validation for speech-to-text

`run_wer_validation.py` is a speech-to-text validation tool for VOIP tuning. It encodes and decodes
48 kHz PCM16 speech samples, optionally attenuates quiet-talker cases, adds deterministic noise at
several SNR levels, runs an ASR command on the decoded WAVs, then reports WER/CER against the
reference transcript.

Create a manifest like `tests/wer_manifest.example.json` with exact transcripts, then run:

```bash
python3 tests/scripts/run_wer_validation.py \
    --manifest tests/wer_manifest.json \
    --asr-command "python3 my_asr.py {wav}" \
    --bitrate 16000,24000,32000,48000 \
    --application voip \
    --gain-db 0,-12,-24 \
    --snr-db clean,20,10,5,0 \
    --max-average-wer 0.12 \
    --max-case-wer 0.30
```

The ASR command can be Azure, Whisper, Android Speech, or any local recognizer; it only needs to
print the recognized text to stdout. Use `OPUSCPP_ASR_COMMAND` instead of `--asr-command` if you
prefer environment configuration. Reports are written under `build/wer_validation/`.
`--gain-db` is applied before encoding and before optional noise injection; use it to validate quiet
voice robustness without needing separate low-volume source files.
For regression gating, pass `--baseline tests/metrics/wer_results.json --max-wer-regression 0.02`.
Add `--update-baseline` only after listening/ASR review confirms the new result is better.

## RFC decode conformance

Decode official RFC 6716 vectors updated by RFC 8251 and compare output with reference PCM using `opus_compare`. Vector files are downloaded by `tests/scripts/setup_official_compare.py`.

To build the decoder harness:

```bash
c++ -std=c++23 -O2 -DNDEBUG -I src \
    tests/conformance_decode.cpp src/opus_codec.cpp \
    -o build/conformance_decode
```

Coverage: 24 RFC 8251 updated decode vectors, mono/stereo; final-range checks are supported by the harness.

## Encode interoperability validation

The encoder may emit any valid Opus packet; validation checks that the official decoder accepts generated packets. Harness files: `conformance_encode.cpp`, `official_encode_validation.cpp`, and `encode_conformance_shared.h`.

Coverage: 96 generated encode-interoperability cases.

## Focused test commands

Focused internal transient-budget command:

```sh
c++ -std=c++23 -O2 -DNDEBUG -DOPUSCPP_ENABLE_TEST_HOOKS -I src \
    tests/hybrid_transient_budget.cpp src/opus_codec.cpp -o build/hybrid_transient_budget
```

FEC source-quality command (using current and official gate executables):

```text
python tests/scripts/check_fec_source_quality.py current_gate.exe official_gate.exe --output fec_source_results.json
```

## Perceptual and memory harness

`perceptual_memory_validation.cpp` accepts generated or user-provided 16-bit PCM WAV input and reports quality proxies, effective bitrate, encode time and optional process memory. Quality is delay-aligned and uses per-channel scoring.

Both positive and negative quality deltas are retained. Source hashes, flags and scope are
recorded in [run metadata](metrics/run_metadata.json).

## Speed metrics vs official Opus

Both builds use `-O2 -DNDEBUG` with x86 SIMD enabled. Measurements use Windows MinGW GCC 16.2 / AMD Ryzen 7 8840HS and nine 60-second stereo runs. Ratios above `1.00x` indicate faster processing.

| Bitrate | Encode speed vs official | Decode speed vs official | opuscpp encode real-time | Official encode real-time | opuscpp decode real-time | Official decode real-time |
|---:|---:|---:|---:|---:|---:|---:|
| 16&nbsp;kbps | 1.183x | 2.050x | 337x | 285x | 2318x | 1131x |
| 24&nbsp;kbps | 1.234x | 1.567x | 320x | 259x | 1447x | 923x |
| 32&nbsp;kbps | 1.249x | 1.554x | 323x | 258x | 1508x | 970x |
| 48&nbsp;kbps | 1.225x | 1.550x | 297x | 242x | 1216x | 785x |
| 64&nbsp;kbps | 1.259x | 1.445x | 262x | 208x | 1034x | 716x |
| 96&nbsp;kbps | 1.256x | 1.494x | 215x | 171x | 779x | 521x |
| 128&nbsp;kbps | 1.326x | 1.322x | 202x | 153x | 628x | 475x |
| 192&nbsp;kbps | 1.232x | 1.331x | 175x | 142x | 536x | 403x |
| 256&nbsp;kbps | 1.196x | 1.229x | 168x | 141x | 460x | 374x |

## Quality metrics vs official Opus

AUDIO quality proxies compare both encoders at complexity10 on the same six-second synthetic music-like input. Deltas are `opuscpp - official`; positive is better. Effective bitrates are measured payload rates from the same validation run; decoding uses the default unfiltered output.

| Bitrate | PESQ-style delta | ViSQOL-style delta | CELT proxy delta | opuscpp effective bitrate | official Opus effective bitrate |
|---:|---:|---:|---:|---:|---:|
| 16&nbsp;kbps | +0.5554 | +0.3132 | +0.9449 | 16.771 kbps | 17.065 kbps |
| 24&nbsp;kbps | +0.6136 | +0.1478 | +0.4668 | 25.103 kbps | 25.229 kbps |
| 32&nbsp;kbps | +0.5224 | +0.0940 | +0.1021 | 33.603 kbps | 33.613 kbps |
| 48&nbsp;kbps | +0.6600 | +0.0649 | +0.0711 | 48.457 kbps | 48.560 kbps |
| 64&nbsp;kbps | +0.6615 | +0.0497 | +0.0443 | 64.485 kbps | 64.613 kbps |
| 96&nbsp;kbps | +0.3992 | +0.0383 | +0.0617 | 96.408 kbps | 96.697 kbps |
| 128&nbsp;kbps | +0.2713 | +0.0293 | +0.0459 | 128.407 kbps | 128.759 kbps |
| 192&nbsp;kbps | +0.0754 | +0.0182 | +0.0215 | 192.404 kbps | 192.900 kbps |
| 256&nbsp;kbps | +0.0359 | +0.0139 | +0.0213 | 256.400 kbps | 256.737 kbps |

## VOIP quality metrics vs official Opus

VOIP uses a separate synthetic mono speech-like validation sample because its mode-selection semantics differ from AUDIO.

| Bitrate | PESQ-style delta | ViSQOL-style delta | CELT proxy delta | opuscpp effective bitrate | official Opus effective bitrate |
|---:|---:|---:|---:|---:|---:|
| 16&nbsp;kbps | +0.1911 | +0.0372 | +0.3349 | 15.675 kbps | 12.072 kbps |
| 24&nbsp;kbps | +0.1772 | +0.0131 | +0.1009 | 24.167 kbps | 24.020 kbps |
| 32&nbsp;kbps | +0.2084 | +0.0133 | +0.2772 | 32.188 kbps | 32.088 kbps |
| 48&nbsp;kbps | +0.2925 | +0.0063 | +0.2383 | 48.221 kbps | 48.409 kbps |
| 64&nbsp;kbps | +0.3821 | +0.0072 | +0.0142 | 64.253 kbps | 64.515 kbps |
| 96&nbsp;kbps | +0.7488 | +0.0097 | +0.3960 | 96.153 kbps | 96.499 kbps |
| 128&nbsp;kbps | +0.9389 | +0.0068 | +0.3929 | 128.112 kbps | 128.489 kbps |
| 192&nbsp;kbps | +1.1001 | +0.0058 | +0.4237 | 192.069 kbps | 192.472 kbps |
| 256&nbsp;kbps | +1.1016 | +0.0057 | +0.4510 | 256.057 kbps | 256.464 kbps |

The voiced/formant fixture uses phase-integrated pitch and breath noise at 30 dB SNR; its complete fields and fixture metadata are in [quality_official_full_precision.csv](metrics/quality_official_full_precision.csv) and [quality_run_metadata.json](metrics/quality_run_metadata.json).

### Broader content check

Coverage includes the broad ladder, stereo/content holdouts, four mono speech recordings, and the retained tonal-stress fixture.

| Set | Comparisons | Negative PESQ-style | Negative ViSQOL-style | Negative CELT proxy |
|---:|---:|---:|---:|---:|
| Broad ladder | 99 | 3 | 6 | 9 |
| Stereo/content holdouts | 30 | 2 | 5 | 10 |
| Mono speech recordings | 36 | 0 | 0 | 3 |
| Retained tonal stress | 9 | 0 | 0 | 0 |

All signed deltas and effective bitrates are in [quality_broad.csv](metrics/quality_broad.csv).

### Optional speech denoiser

The optional encoder denoiser targets sustained broadband noise in mono VOIP capture and is disabled by default.

The on/off comparison uses mono speech mixed with sustained 6 dB white noise and is scored against clean speech after codec-delay alignment.

The 15.5/20 kbps cases have PESQ-style gains +0.2539/+0.3045 and ViSQOL-style gains +0.1597/+0.1674. The boundary benchmark passes 25/25 rates.

Across 246 on/off comparisons covering 41 clean/noisy/content conditions at 6 rates, 39 have negative PESQ-style deltas, 38 negative ViSQOL-style deltas, and 52 negative CELT-proxy deltas. All 12 fields are retained in `metrics/voice_denoise_broad.csv`.


Encode overhead includes downstream coding work. Timings are medians of five paired runs on the same 3.68-second input, alternating which setting runs first.

Optional denoiser state: 76 bytes; state/bounds/reset coverage: 90 configurations.

| Bitrate | PESQ-style gain | ViSQOL-style gain | Encode overhead |
|---:|---:|---:|---:|
| 16&nbsp;kbps | +0.2806 | +0.1558 | 2.6% |
| 24&nbsp;kbps | +0.3138 | +0.1631 | 3.3% |
| 32&nbsp;kbps | +0.2796 | +0.1551 | 8.0% |
| 48&nbsp;kbps | +0.2877 | +0.1596 | -5.1% |
| 64&nbsp;kbps | +0.2667 | +0.1771 | 16.4% |
| 96&nbsp;kbps | +0.2772 | +0.1913 | 4.3% |
| 128&nbsp;kbps | +0.2801 | +0.1947 | 10.3% |
| 192&nbsp;kbps | +0.2826 | +0.1971 | 11.7% |
| 256&nbsp;kbps | +0.2833 | +0.1971 | 4.1% |

Sources: `metrics/voice_denoise_quality_voip.csv`, `metrics/voice_denoise_timing.csv`, `metrics/voice_denoise_boundary.csv`, and `metrics/voice_denoise_provenance.json`.

The state/bounds/reset command covers five sample rates, six frame durations and complexities0,5,10:

```bash
c++ -std=c++23 -O2 -DNDEBUG tests/voice_denoise_state.cpp -o build/voice_denoise_state
build/voice_denoise_state
```

## Memory metrics

Memory uses 256 instances across three processes with FEC and denoising disabled; values are private allocation deltas. [Run metadata](metrics/run_metadata.json).

| State | opuscpp | official Opus | Difference |
|---:|---:|---:|---:|
| Encoder mono | 21,392 B | 31,824 B | -32.8% |
| Encoder stereo | 32,064 B | 49,072 B | -34.7% |
| Decoder mono | 10,576 B | 18,416 B | -42.6% |
| Decoder stereo | 18,240 B | 27,408 B | -33.5% |

Source CSV:

- `metrics/memory_vs_official.csv`

## Binary size

| Build | Text | Data | Total measured image (text+data+bss) |
|---:|---:|---:|---:|
| Host MinGW GCC `-O2` | 419,268 B | 0 B | 434,404 B |
| Android arm64 Clang `-O2` | 393,604 B | 344 B | 409,068 B |
