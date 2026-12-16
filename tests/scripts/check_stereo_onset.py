import argparse
import hashlib
import math
from pathlib import Path
import subprocess


DRUMS_SHA256 = "89f9a0e07fb2e3efe677abd6564ceb89cee257a9358172897bfe64c340fcd4cc"


def measure(scorer, audio, rate, seconds):
    result = subprocess.run([
        scorer.resolve(), "--input", audio, "--reference", audio,
        "--application", "audio", "--bitrate", str(rate), "--complexity", "10",
        "--current-postfilter", "0", "--skip-memory", "--max-seconds", str(seconds),
    ], text=True, capture_output=True)
    if result.returncode:
        raise RuntimeError(f"{scorer} failed at {rate} bps for {seconds} s\n{result.stderr}{result.stdout}")
    rows = [fields[1:] for fields in map(str.split, result.stdout.splitlines()) if fields[:1] == ["current"]]
    if len(rows) != 1:
        raise ValueError(f"{scorer} returned {len(rows)} current scores")
    row = dict(field.split("=", 1) for field in rows[0])
    values = tuple(float(row[key]) for key in ("stereo_width_error", "celt_quality", "avg_packet_bytes"))
    if not all(map(math.isfinite, values)) or values[0] < 0 or values[2] <= 0 or int(row["packets"]) != seconds * 50:
        raise ValueError(f"{scorer} returned invalid scores at {rate} bps for {seconds} s")
    return values


def main():
    parser = argparse.ArgumentParser(description="Compare stereo onset and full-clip scores at matched rates.")
    parser.add_argument("baseline", type=Path, help="baseline perceptual_memory_validation executable")
    parser.add_argument("candidate", type=Path, help="candidate perceptual_memory_validation executable")
    parser.add_argument("audio", type=Path, help="replacement v2 mus_drums_stereo WAV")
    args = parser.parse_args()
    if not args.audio.is_file() or hashlib.sha256(args.audio.read_bytes()).hexdigest() != DRUMS_SHA256:
        parser.error("expected the pinned mus_drums_stereo WAV")

    passed = True
    for rate in (24000, 25000):
        for seconds in (0.5, 6):
            old_width, old_quality, old_bytes = measure(args.baseline, args.audio, rate, seconds)
            width, quality, size = measure(args.candidate, args.audio, rate, seconds)
            ok = width <= old_width and quality >= old_quality and size == old_bytes
            print(f"{'PASS' if ok else 'FAIL'} {rate} bps {seconds} s  "
                  f"width error {old_width:.8f} -> {width:.8f}  "
                  f"CELT {old_quality:.8f} -> {quality:.8f}  "
                  f"bytes/packet {old_bytes} -> {size}")
            passed &= ok
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
