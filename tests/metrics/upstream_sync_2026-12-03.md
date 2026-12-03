# Xiph Opus upstream sync, 2026-12-03

Source and comparison reference: [Xiph Opus main at 20d68ddd](https://github.com/xiph/opus/commit/20d68ddd27e124a046f77b27c9cc7b97e9605044).
Review window: November 3 through December 3 UTC, 21 main-branch commits.
The port retains its standalone C++23 source layout rather than vendoring the
upstream C tree. The official comparison script now pins the new reference.

| Main-branch commits | Disposition |
|---|---|
| `6b43d3b7` | Port the effective multiframe packet cap. The old MAX-rate CBR path padded a 120 ms packet to a 65,536-byte caller buffer. |
| `7ccc7164`, `70f1c41d`, `b587a66d`, `20d68ddd` | Port CELT intra coding on the first frame and after DTX; defer mode and SILK bandwidth changes during DTX; switch to CELT immediately when the outer packet budget cannot carry transition redundancy. |
| `0145a624`, `18d0565b`, `564b7243` | Already covered by the equal-rate SILK resampler guard, the existing DTX counter, and tracking whether CELT has usable history. No duplicate state or code. |
| `28ff2502`, `f1afc422`, `a136e7f0` | The experimental PFA implementation, BBWENet's activation helper, and the standalone repacketizer extension API are not present. |
| `fed7c79c`, `316c675f`, `2ce024eb`, `31b4b362`, `7c798a7a`, `bc52f708`, `e4f35662` | OSCE, DRED, neural weights, and their build/test wiring are outside the supported build. |
| `ba1d664c`, `9bac46c8`, `423b2ec8` | Projection/ambisonic changes are outside the single-stream API. |

The Claude Opus High review found the existing SILK transition assignment was
accidentally scoped to the Hybrid branch. A 16 kHz VOIP/FEC fixture reproduced
the failed narrowband-to-wideband switch before the repair and verified both
directions afterward. The new DTX fixture separately exercises a bitrate
change while packets are being omitted and then a return to active speech.

The updated issues were [#535](https://github.com/xiph/opus/issues/535),
[#534](https://github.com/xiph/opus/issues/534), [#527](https://github.com/xiph/opus/issues/527),
[#512](https://github.com/xiph/opus/issues/512), [#507](https://github.com/xiph/opus/issues/507),
[#505](https://github.com/xiph/opus/issues/505), and [#382](https://github.com/xiph/opus/issues/382).
The first three and #507 concern omitted components or APIs; the reporting case
in #512 is covered by averaging in-range samples before int16 conversion. The
FEC burst in #505 and tonal-noise report in #382 are independent of this sync.

Reviewed the updated PRs as well: #499, #508, #511, #514–526, #528, #529,
and #533. The local rotation, FFT, and several SIMD paths already differ from
the upstream implementations; runtime dispatch, multistream, and unexposed
CTL changes were not imported. Open experiments such as branchless PVQ
indexing and new MDCT kernels need their own equivalence and performance
evidence before changing the existing implementations.

## Validation

- RFC 8251 decode: 24/24. Official decoder acceptance: 96/96, covering
  384,750 frames with no decoder return mismatches.
- On the legacy RFC 6716 vectors, both builds passed the same 14/24 cases.
  Use RFC 8251 as the conformance gate.
- Packet-duration, DTX, SILK rate-switch, and FEC interoperability checks
  passed. The long-packet CBR limit, DTX mode hold, and upward SILK transition
  were each checked against the pre-sync build.
- The synthetic quality spot check uses PESQ/ViSQOL-style proxies, not
  licensed PESQ or external ViSQOL runs. The 16 kbps stereo CELT quality
  delta of -0.9514 versus this official revision is also present on the
  prior opuscpp build; it is not new to this sync.

## Throughput

Windows, Ryzen 7 8840HS, MinGW GCC 16.2, `-O2 -DNDEBUG`, official x86
intrinsics enabled. Both opuscpp builds were measured against the same
official revision. Each entry is the ratio of official processing time
to opuscpp time, using nine 60-second stereo runs per bitrate.

| kbps | Encode | Decode |
|---:|---:|---:|
| 16 | 1.189x | 2.228x |
| 24 | 1.272x | 1.589x |
| 32 | 1.246x | 1.588x |
| 48 | 1.229x | 1.494x |
| 64 | 1.250x | 1.452x |
| 96 | 1.277x | 1.412x |
| 128 | 1.285x | 1.393x |
| 192 | 1.243x | 1.332x |
| 256 | 1.241x | 1.265x |

Relative to opuscpp `108bf049`, the median change in those ratios was
+0.01% for encode and -0.69% for decode. The synthetic AUDIO timing case
uses 20 ms frames with DTX disabled; it does not quantify DTX re-entry
quality or long-packet throughput.
