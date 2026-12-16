# Repair effectiveness

Use this screen before committing a codec repair. Keep the full benchmark for candidates that pass the focused comparison.

## 1. Freeze the comparison

Record the current commit, the proposed change, the official Opus reference, the fixture hashes and the encoder settings. Name the packets or time windows where the defect occurs. Set a minimum change for the metric the repair is meant to improve before looking at candidate results.

Pick the reproducer, an independent case with the same mechanism, and a nearby case expected to stay unchanged. Add each case that justified the behavior being changed. For the SILK stereo collapse threshold, include the 48 kbps high-band guard alongside the release tone and reference music.

### Speech references

For replacement corpus v1, run `python tests/scripts/align_quality_references.py <v1> <new-v2-directory>` on the same volume. Use the resulting v2 manifest, quality recipe and audio together. Treat both fixture directories as immutable because the unchanged files share storage. The original 97 inputs and references remain available.

The two contaminated Hazel inputs require clean Hazel references normalized over the corresponding capture duration. The multilingual challenge uses its own clean composite. The v1 recipe compared all three with David. Re-score both encoders against the same references and report this baseline correction separately from codec changes.

## 2. Require the repair to address the cause

First reproduce the failure on the current encoder. Trace the first decision or state change that causes it. Run a control with the intervention disabled and verify that it reproduces the current packet tape. Change one producer at a time and verify that it changes the intended decision.

A decoder splice, forced decision or fixed packet ledger can show where a gain is possible. Run the same change through the ordinary encoder at the requested rate before starting qualification. Record both results when they disagree. A matched replay can prove the local decision improves quality while natural VBR exposes a separate budgeting defect.

## 3. Run the focused comparison

| Check | Evidence |
|---|---|
| Intended gain | Same scorer and alignment, source window and full-clip deltas |
| Rate | Encoded and transmitted bytes, with padding recorded per packet |
| Signal geometry | Expected changes in mode, bandwidth, duration and channels |
| Compatibility | Pinned official decoder, decoded duration and matching encoder/decoder final ranges |
| Regressions | All quality fields against the current build, plus affected official comparison and historical guards |

Save the absolute scores and signed deltas alongside the wire check. Report where each decline first appears. A focal gain can coexist with a worse full-clip score or an error that moves to a neighboring packet.

The [screen checker](scripts/check_repair_screen.py) reads the paired trial report after those measurements. It checks the declared gain, packet ledger, geometry and quality fields. This command shows the stereo repair example.

```sh
python tests/scripts/check_repair_screen.py path/to/results.json \
    --focus release_tone_stereo-r1 --metric celt_quality --min-gain 0.05 \
    --guard reference_music-r1 --unchanged target-r0-cap0
```

Set the gain floor from the task and measurement precision. For intentional geometry changes, pass the expected packet indices with `--geometry CASE=17,18`. The checker expects a `rows` array with a case name, `delta.delta` containing all signed metric deltas, and `sizes` and `geometry` listing the changed packet indices. Signed deltas are positive for an improvement. The checker uses the paired scorer's `1e-9` floor for numerical roundoff. Record `exact: true` only after verifying byte identity for an unchanged control. The harness supplies the compatibility evidence and must record every changed packet length, including coded and transmitted sizes.

### Stereo attacks

Build `perceptual_memory_validation` against each codec revision with the same toolchain and official reference. Run the [onset check](scripts/check_stereo_onset.py) with the replacement v2 drum fixture.

```sh
python tests/scripts/check_stereo_onset.py path/to/baseline path/to/candidate path/to/9885a46f9b52-mus_drums_stereo.wav
```

The first half-second and the full six seconds must each preserve stereo width and the CELT proxy at both 24 and 25 kbps. A better overall score can hide a wider stereo error. The check also compares packet counts and mean packet sizes. Use the separate wire check above to verify individual packet lengths.

## 4. Repair the regression before widening the run

If the focused screen fails, save the original reproducer and make the new loss a guard for the next attempt. Compare baseline, candidate and one control that isolates the first divergence. Match the packet ledger to isolate rate, inspect the first changed frame to isolate a local decision, and trace subsequent frames to identify carried state. Modify the responsible stage and rerun the original and new cases together. If the gain depends on the failing tradeoff, hold the patch and state what would have to change to make it viable.

If a temporary tradeoff is explicitly accepted as part of a larger fix, record its exact cases, deltas and follow-up criterion in the [ledger](metrics/LEDGER.md). Keep that decision explicit in the report.

## 5. Qualify the candidate

Run the independent and relevant published quality, rate, conformance and performance checks after the focused screen passes. Compare the final candidate at the same fixture and reference versions. Report deficits closed, new deficits and worsened deficits separately for each required inventory. Before pushing, also time the affected cases directly against the previous release. A win against official Opus can hide a slowdown against our own build. Match the compiler, flags, inputs and CPU affinity, alternate execution order, and decode the same official packets. Keep paired times for both builds and check each case separately. If a slowdown appears, repeat the comparison and isolate the first changed commit before accepting the repair.

Commit the reviewed diff and keep the scoped proof. Run the full benchmark and refresh published metrics when authorized.
