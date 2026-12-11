#!/usr/bin/env python3
"""Report focused codec-repair gains and regressions from a paired trial report."""

import argparse
import json
import math
from pathlib import Path
import sys


def geometry_option(text):
    case, separator, packets = text.partition("=")
    if not separator or not case:
        raise argparse.ArgumentTypeError("expected CASE=PACKET[,PACKET...]")
    try:
        indices = {int(packet) for packet in packets.split(",")}
    except ValueError as exc:
        raise argparse.ArgumentTypeError("packet indices must be integers") from exc
    if min(indices) < 0:
        raise argparse.ArgumentTypeError("packet indices must be nonnegative")
    return case, indices


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("--focus", required=True, help="case with the intended gain")
    parser.add_argument("--metric", required=True, help="signed delta key, with positive better")
    parser.add_argument("--min-gain", required=True, type=float)
    parser.add_argument("--guard", action="append", default=[], help="additional required case")
    parser.add_argument("--unchanged", action="append", default=[], help="require byte identity")
    parser.add_argument("--geometry", type=geometry_option, action="append", default=[])
    args = parser.parse_args()
    if not math.isfinite(args.min_gain) or args.min_gain <= 0:
        parser.error("--min-gain must be finite and positive")

    try:
        report = json.loads(args.report.read_text(encoding="utf-8-sig"))
        rows = report["rows"]
        cases = {row["case"]: row for row in rows}
        if len(cases) != len(rows):
            raise ValueError("report has duplicate cases")
        geometry = dict(args.geometry)
        required = {args.focus, *args.guard, *args.unchanged, *geometry}
        missing = required - cases.keys()
        if missing:
            raise ValueError(f"missing cases {', '.join(sorted(missing))}")

        focus_deltas = cases[args.focus]["delta"]["delta"]
        gain = focus_deltas[args.metric]
        reasons = []
        for name, row in cases.items():
            deltas = row["delta"]["delta"]
            if deltas.keys() != focus_deltas.keys():
                raise ValueError(f"{name} has a different set of metric deltas")
            for metric, delta in deltas.items():
                if type(delta) not in (int, float) or not math.isfinite(delta):
                    raise ValueError(f"{name} {metric} needs a finite numeric delta")
                if delta < -1e-9:
                    reasons.append(f"{name} {metric} {delta:+.9g}")
            sizes = row["sizes"]
            actual_geometry = row["geometry"]
            for indices in (sizes, actual_geometry):
                if not isinstance(indices, list) or any(type(i) is not int or i < 0 for i in indices):
                    raise ValueError(f"{name} needs lists of nonnegative packet indices")
            if sizes:
                reasons.append(f"{name} size changes in {len(sizes)} packets, starting at {sizes[:6]}")
            expected_geometry = geometry.get(name, set())
            if set(actual_geometry) != expected_geometry:
                unexpected = sorted(set(actual_geometry) - expected_geometry)
                missing = sorted(expected_geometry - set(actual_geometry))
                reasons.append(f"{name} geometry differs (unexpected {unexpected}, missing {missing})")
            if name in args.unchanged and row["exact"] is not True:
                reasons.append(f"{name} expected byte identity")
        if gain < args.min_gain:
            reasons.insert(0, f"{args.focus} {args.metric} gain {gain:.9g} below {args.min_gain:.9g}")
    except (AttributeError, OSError, KeyError, TypeError, ValueError) as exc:
        print(f"Incomplete repair report ({exc})", file=sys.stderr)
        return 2

    print(f"Focus {args.focus}  {args.metric} {gain:+.9g}")
    print(f"Screen {'FAIL' if reasons else 'PASS'} across {len(rows)} cases")
    for reason in reasons:
        print(f"- {reason}")
    return int(bool(reasons))


if __name__ == "__main__":
    sys.exit(main())
