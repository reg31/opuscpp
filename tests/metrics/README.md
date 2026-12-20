# Complete production metrics

The current figures use benchmark corpus replacement-benchmark-v2 with 99 pinned audio fixtures, including corrected clean references for two contaminated speech inputs and the multilingual composite. Current and official measurements share these inputs. Quality values from earlier fixture sets retain their original baseline.

These benchmarks compare Opuscpp with official Opus.

## Quality

The two suites overlap. Across 971 distinct runs, 360 scores fell below official Opus, down from 379 on the same inputs. The encoder closed 19 deficits without adding or worsening any. [Comparison details](quality_run_metadata.json).

| Suite | Cases | Fields | Below official |
|---|---:|---:|---:|
| Matrix | 498 | 12 | 274 |
| Publication | 806 | 12 | 208 |

| Metric | Better direction | Below official / 498 matrix cases | Below official / 806 publication cases |
|---|---|---:|---:|
| snr_db | Higher | 13 | 3 |
| segmental_snr_db | Higher | 6 | 4 |
| rms_error | Lower | 13 | 3 |
| mean_abs_error | Lower | 6 | 3 |
| pesq_style | Higher | 6 | 4 |
| visqol_style | Higher | 21 | 13 |
| logband_corr | Higher | 26 | 19 |
| logband_error | Lower | 20 | 12 |
| celt_quality | Higher | 38 | 26 |
| celt_masked_error | Lower | 38 | 26 |
| celt_highband_error | Lower | 74 | 88 |
| stereo_width_error | Lower | 13 | 7 |

In the retained scalar S17 checkpoint, music EOF quality met the frozen tolerance in 107/108 fields across 9 rates. Music16 high-band error retained its pre-audit miss. Each 60-second stereo clip uses one 20 ms drain. [Music EOF quality and payload rates](quality_run_metadata.json).

[Matrix](production_quality_matrix.csv) · [Publication](production_quality_published.csv) · [Headline controls](quality_official_full_precision.csv) · [Denoising](voice_denoise_broad.csv) · [Boundary rates](voice_denoise_boundary.csv).

## Speed and processing costs

All speed tables use the ratio of median times across nine repetitions. At 256 kbps, the AUDIO encode ratio was 1.849x and the median of the nine paired ratios was 1.491x. At 256 kbps, the AUDIO decode ratio was 2.086x and the median of the nine paired ratios was 1.885x. Three separate 256 kbps runs gave a median of 1.482x for encoding and 1.839x for decoding. The tables keep the first complete run. [Raw measurements](run_metadata.json) · [256 kbps recheck](speed_run_metadata.json).

| Workload | Encode ratios | Decode ratios |
|---|---:|---:|
| AUDIO | 1.33x to 1.85x | 1.66x to 2.67x |
| Speech and FEC60 | 1.29x to 1.63x | 1.76x to 2.14x |

[Durations, ratios and payload rates](speed_vs_official_intrinsics_60s.csv) · [Encode](encode_speed_vs_official.csv) · [Decode](decode_speed_vs_official.csv) · [Speech and FEC60 data](voice_speed_vs_official.csv).

Two focused 24 kbps FEC60 repeats used the same executable and inputs. The three-run mean encode ratios were 1.289x for Hazel and 1.317x for David. Opuscpp encoded faster in 3/3 Hazel runs and 3/3 David runs. The table uses the initial complete suite. [Repeat results](speed_run_metadata.json).

The retained 2026-12-07 A9 Pro Hazel FEC60 recheck measured -0.19% and -0.13% decoder CPU time across the two link orders, compared with the source before the stride-4 refinement. These values are historical. [Native recheck and control](speed_run_metadata.json).

[Denoiser timing](voice_denoise_timing.csv) · [Raw timing samples](run_metadata.json).

## Memory and object size

| State | Private bytes/instance | Working-set bytes/instance | Official API bytes |
|---|---:|---:|---:|
| current_encoder_ch1 | 22832 | 23072 | Not exposed |
| official_encoder_ch1 | 31696 | 31872 | 31668 |
| current_decoder_ch1 | 10784 | 10176 | Not exposed |
| official_decoder_ch1 | 18368 | 18544 | 18468 |
| current_encoder_ch2 | 34624 | 34496 | Not exposed |
| official_encoder_ch2 | 48880 | 48720 | 48684 |
| current_decoder_ch2 | 18320 | 18368 | Not exposed |
| official_decoder_ch2 | 27392 | 27264 | 27236 |

[Memory data](memory_vs_official.csv).

| State | Bytes |
|---|---:|
| Optional denoiser | 76 |

| Object | Text bytes | Data bytes | BSS bytes | Total bytes |
|---|---:|---:|---:|---:|
| host | 632652 | 0 | 15136 | 647788 |
| android | 582148 | 344 | 17176 | 599668 |

[Object-size data](binary_size.csv).

## FEC and DTX

| FEC metric | Value |
|---|---:|
| Strict source comparison | PASS |
| Standard interoperability comparison | PASS |
| Scored recovery wins | 18/18 |
| Maximum recovery-error ratio | 0.876003 |
| Recovery-error ratio | 0.414133 |
| Packet-byte ratio | 0.988727 |
| Backup coverage: opuscpp | 18/18 |
| Backup coverage: official | 15/18 |
| Configurations | 36 |
| Direction rows | 72 |
| C1 | 18/18 |
| C2 | 18/18 |
| C3 | 18/18 |
| C4 | 18/18 |

[FEC direction fields](fec_interop_metrics.csv) · [Source comparisons](fec_source_metrics.json) · [Ratios and raw output](fec_run_metadata.json).

| DTX field | Value |
|---|---:|
| dtx_comparison | PASS |
| false_positive_opuscpp | 0 |
| false_positive_official | 0 |
| reentry_nrmse_opuscpp | 0.299173 |
| reentry_nrmse_official | 0.762239 |
| reentry_gain_db_opuscpp | 0.820104 |
| reentry_gain_db_official | 1.646307 |
| silence_dtx_opuscpp | 406 |
| silence_dtx_official | 406 |
| steady_noise_dtx_opuscpp | 120 |
| steady_noise_dtx_official | 0 |

[DTX fields](dtx_metrics.csv).

## Compatibility

| Measurement | Result |
|---|---:|
| RFC 8251 decode conformance | PASS (24/24) |
| Encode interoperability cases | 96/96 |

In the legacy RFC 6716 comparison, opuscpp and pinned official Opus both scored
14/24 and missed the same 10 cases.

[API and compatibility data](compatibility_validation.json).

## Mode selection

| Signal | silk_pct | hybrid_pct | celt_pct |
|---|---:|---:|---:|
| speech_like | 0.0 | 88.0 | 12.0 |
| harmonic_music | 0.0 | 5.7 | 94.3 |

[Mode data](mode_balance_metrics.json).

[Metric coverage](readme_metric_coverage.json) · [Artifact hashes](benchmark_metric_inventory.json).
