#!/usr/bin/env python3
"""Prepare local assets for official-opus comparison and RFC decode conformance."""
from __future__ import annotations

import argparse
import csv
import hashlib
from concurrent.futures import ThreadPoolExecutor
import json
import math
import os
import pathlib
import re
import shutil
import subprocess
import sys
import datetime
import tarfile
import urllib.request
import wave

OFFICIAL_OPUS_REPO = "https://github.com/xiph/opus.git"
OFFICIAL_OPUS_TAG = "main"
OFFICIAL_OPUS_COMMIT = "20d68ddd27e124a046f77b27c9cc7b97e9605044"
RFC6716_VECTORS_URL = "https://opus-codec.org/static/testvectors/opus_testvectors.tar.gz"
RFC8251_VECTORS_URL = "https://opus-codec.org/static/testvectors/opus_testvectors-rfc8251.tar.gz"
BITRATES = (16000, 24000, 32000, 48000, 64000, 96000, 128000, 192000, 256000)


def run(cmd: list[str], cwd: pathlib.Path | None = None) -> None:
    print("+", " ".join(cmd))
    subprocess.run(cmd, cwd=str(cwd) if cwd else None, check=True)


def capture(cmd: list[str], cwd: pathlib.Path | None = None) -> str:
    print("+", " ".join(cmd))
    result = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        check=True,
        text=True,
        capture_output=True,
    )
    if result.stdout:
        print(result.stdout, end="")
    if result.stderr:
        print(result.stderr, end="", file=sys.stderr)
    return result.stdout


def write_csv_rows(path: pathlib.Path, rows: list[dict[str, str]], fieldnames: list[str]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=fieldnames, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def resolve_tool_path(tool: str) -> pathlib.Path | None:
    resolved = shutil.which(tool)
    if resolved:
        return pathlib.Path(resolved)
    candidate = pathlib.Path(tool)
    return candidate if candidate.exists() else None


def prepend_tool_directory_to_path(tool: str) -> None:
    tool_path = resolve_tool_path(tool)
    if tool_path is None:
        return
    tool_dir = str(tool_path.parent)
    current_path = os.environ.get("PATH", "")
    if tool_dir not in current_path.split(os.pathsep):
        os.environ["PATH"] = tool_dir + os.pathsep + current_path


def find_size_tool(cxx: str) -> str | None:
    cxx_path = resolve_tool_path(cxx)
    if cxx_path is not None:
        for name in ("size.exe", "size"):
            candidate = cxx_path.parent / name
            if candidate.exists():
                return str(candidate)
    return shutil.which("size")


def parse_size_output(output: str) -> dict[str, str]:
    lines = [line.strip() for line in output.splitlines() if line.strip()]
    if len(lines) < 2:
        return {}
    parts = lines[-1].split()
    if len(parts) < 4:
        return {}
    return {"text": parts[0], "data": parts[1], "bss": parts[2], "total": parts[3]}


def effective_kbps(avg_packet_bytes: str) -> str:
    """Convert 20 ms Opus frame bytes to payload kbps."""
    return f"{float(avg_packet_bytes) * 0.4:.3f}"


def normalize_signed_zero(value: str) -> str:
    """Keep rounded zero metrics from rendering as negative zero."""
    return value.lstrip("-") if float(value) == 0 else value


def emit_metrics_report(
    output_dir: pathlib.Path,
    rfc: dict[str, str],
    encode: dict[str, str],
    api_behavior: list[str],
    perceptual_rows: list[dict[str, str]],
    voip_perceptual_rows: list[dict[str, str]],
    benchmark_rows: list[dict[str, str]],
    detector_rows: list[str],
    memory_rows: list[dict[str, str]],
    binary_size: dict[str, str],
    toolchains: list[str],
) -> pathlib.Path:
    report_dir = output_dir
    report_dir.mkdir(parents=True, exist_ok=True)
    sections = {
        "speed_vs_official": benchmark_rows,
        "quality_vs_official_audio": perceptual_rows,
        "quality_vs_official_voip": voip_perceptual_rows,
        "memory_vs_official": memory_rows,
        "rfc_decode_conformance": rfc,
        "encode_validation_conformance": encode,
        "api_behavior_validation": api_behavior,
        "detector_mode_balance": detector_rows,
        "binary_size": binary_size,
        "toolchains": toolchains,
    }

    json_path = report_dir / "metrics_summary.json"
    json_path.write_text(json.dumps(sections, indent=2), encoding="utf-8")

    md_path = report_dir / "metrics_summary.md"
    memory_summary: list[tuple[str, str]] = []
    memory_map = {row["label"]: row for row in memory_rows if "label" in row}
    memory_pairs = [
        ("Encoder mono", "current_encoder_ch1", "official_encoder_ch1"),
        ("Encoder stereo", "current_encoder_ch2", "official_encoder_ch2"),
        ("Decoder mono", "current_decoder_ch1", "official_decoder_ch1"),
        ("Decoder stereo", "current_decoder_ch2", "official_decoder_ch2"),
    ]
    for title, current_key, official_key in memory_pairs:
        current = memory_map.get(current_key)
        official = memory_map.get(official_key)
        if not current or not official:
            continue
        current_bytes = float(current["private_per_instance"])
        official_bytes = float(official["private_per_instance"])
        delta_pct = 100.0 * (current_bytes - official_bytes) / official_bytes
        memory_summary.append((title, f"{delta_pct:.1f}%"))

    detector_table: list[tuple[str, str, str, str]] = []
    for line in detector_rows:
        if "," in line and "_pct=" in line:
            parts = line.split(",")
            row = dict(item.split("=", 1) for item in parts[1:] if "=" in item)
            if {"silk_pct", "hybrid_pct", "celt_pct"} <= row.keys():
                detector_table.append(
                    (
                        parts[0].replace("_", " "),
                        f"{float(row['silk_pct']):.1f}%",
                        f"{float(row['hybrid_pct']):.1f}%",
                        f"{float(row['celt_pct']):.1f}%",
                    )
                )
            continue
        row = dict(item.split("=", 1) for item in line.split() if "=" in item)
        if {"class", "frames", "silk", "hybrid", "celt"} <= row.keys():
            frames = max(1, int(row["frames"]))
            detector_table.append(
                (
                    row["class"].replace("_", " "),
                    f"{100.0 * int(row['silk']) / frames:.1f}%",
                    f"{100.0 * int(row['hybrid']) / frames:.1f}%",
                    f"{100.0 * int(row['celt']) / frames:.1f}%",
                )
            )

    size = parse_size_output(binary_size.get("output", ""))
    lines: list[str] = [
        "# Official Comparison Report",
        "",
        "This report is generated by `tests/scripts/setup_official_compare.py`.",
        "It records the locally measured comparison produced by this run.",
        "",
        f"Benchmark setup: `opuscpp` is built with `{OPUSCPP_OPT_FLAG} -DNDEBUG`; official Opus is built with `-O2 -DNDEBUG` and intrinsics enabled for the public comparison.",
        "The speed harness uses nine repetitions, changes bitrate sweep order, and alternates implementation order to reduce CPU boost and thermal-order bias.",
        "",
        "## RFC decode conformance",
        "",
        "- Official Opus checkout prepared locally.",
        "- Official `opus_demo` / `opus_compare` build prepared locally.",
        "- `opuscpp` decoder conformance harness built locally.",
        f"- Vector set: {rfc.get('vector_set', 'unknown')}.",
        f"- Local result: {rfc.get('passed', '0')}/{rfc.get('total', '0')} RFC decode vectors passed.",
        "",
        "## Encode interoperability validation",
        "",
        f"- Local result: {encode.get('passed', '0')}/96 generated encode cases produced packets accepted by official Opus.",
        "",
        "## API behavior validation",
        "",
    ]
    if api_behavior:
        lines.extend(f"- `{line}`" for line in api_behavior)
    else:
        lines.append("- No API behavior validation was run.")

    lines += [
        "",
        "## Perceptual and memory harness",
        "",
        "- Local run includes perceptual proxy metrics, effective-bitrate measurements, encode timing, and memory figures.",
        "- Proxy quality uses the default unfiltered decoder output.",
        "- The CELT-style spectral proxy applies a roughly -60 dBFS audibility floor.",
        "- Source harness: `tests/perceptual_memory_validation.cpp`.",
        "",
        "## Speed metrics vs official Opus",
        "",
        "| Bitrate | Encode speedup | Decode speedup |",
        "|---:|---:|---:|",
    ]
    for row in benchmark_rows:
        bitrate = row.get("bitrate", "")
        bitrate_kbps = int(bitrate) // 1000 if bitrate.isdigit() else bitrate
        lines.append(f"| {bitrate_kbps} kbps | {row.get('encode_speedx', '')}x | {row.get('decode_speedx', '')}x |")

    lines += [
        "",
        "## AUDIO quality metrics vs official Opus",
        "",
        "| Bitrate | SNR delta | RMS error delta | Mean abs error delta | PESQ-style delta | ViSQOL-style delta | Log-band corr delta | CELT delta | opuscpp effective bitrate | official Opus effective bitrate |",
        "|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for row in perceptual_rows:
        bitrate = row.get("bitrate", "")
        bitrate_kbps = int(bitrate) // 1000 if bitrate.isdigit() else bitrate
        lines.append(
            f"| {bitrate_kbps} kbps | {row.get('snr_delta', '')} | {row.get('rms_error_delta', '')} | "
            f"{row.get('mean_abs_error_delta', '')} | {row.get('pesq_delta', '')} | {row.get('visqol_delta', '')} | "
            f"{row.get('logband_corr_delta', '')} | {row.get('celt_delta', '')} | "
            f"{row.get('opuscpp_effective_kbps', '')} kbps | {row.get('official_effective_kbps', '')} kbps |"
        )

    lines += [
        "",
        "## VOIP quality metrics vs official Opus",
        "",
        "| Bitrate | SNR delta | RMS error delta | Mean abs error delta | PESQ-style delta | ViSQOL-style delta | Log-band corr delta | CELT delta | opuscpp effective bitrate | official Opus effective bitrate |",
        "|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for row in voip_perceptual_rows:
        bitrate = row.get("bitrate", "")
        bitrate_kbps = int(bitrate) // 1000 if bitrate.isdigit() else bitrate
        lines.append(
            f"| {bitrate_kbps} kbps | {row.get('snr_delta', '')} | {row.get('rms_error_delta', '')} | "
            f"{row.get('mean_abs_error_delta', '')} | {row.get('pesq_delta', '')} | {row.get('visqol_delta', '')} | "
            f"{row.get('logband_corr_delta', '')} | {row.get('celt_delta', '')} | "
            f"{row.get('opuscpp_effective_kbps', '')} kbps | {row.get('official_effective_kbps', '')} kbps |"
        )

    lines += [
        "",
        "## Detector mode-balance spot check",
        "",
        "| Material class | SILK | Hybrid | CELT |",
        "|---|---:|---:|---:|",
    ]
    for material, silk, hybrid, celt in detector_table:
        lines.append(f"| {material} | {silk} | {hybrid} | {celt} |")

    lines += [
        "",
        "## Memory metrics",
        "",
        "| State | Difference |",
        "|---|---:|",
    ]
    for title, delta in memory_summary:
        lines.append(f"| {title} | {delta} |")

    lines += [
        "",
        "## Binary size",
        "",
        "| Build | Text | Data | Total measured image (text+data+bss) |",
        "|---|---:|---:|---:|",
        f"| Host C++23 `{OPUSCPP_OPT_FLAG}` | {size.get('text', 'n/a')} B | {size.get('data', 'n/a')} B | {size.get('total', 'n/a')} B |",
        "",
        "## Toolchains checked",
        "",
        "| Toolchain | Status |",
        "|---|---|",
    ]
    for line in toolchains:
        lines.append(f"| {line} | checked |")

    md_path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return md_path

def find_vector_dir(vector_root: pathlib.Path) -> pathlib.Path:
    for preferred in ("rfc8251", "rfc6716"):
        preferred_root = vector_root / preferred
        if preferred_root.exists():
            for candidate in preferred_root.rglob("testvector01.bit"):
                return candidate.parent
    for candidate in vector_root.rglob("testvector01.bit"):
        return candidate.parent
    raise FileNotFoundError(f"Could not find extracted RFC vector files under {vector_root}")


def find_official_library(build_dir: pathlib.Path) -> pathlib.Path:
    candidates = [
        *build_dir.rglob("libopus.a"),
        *build_dir.rglob("opus.lib"),
        *build_dir.rglob("libopus.lib"),
    ]
    if not candidates:
        raise FileNotFoundError(f"Could not find official Opus static library under {build_dir}")
    return candidates[0]


def current_alias_macros(prefix: str) -> list[str]:
    names = [
        "OpusEncoder",
        "OpusDecoder",
        "opus_encoder_create",
        "opus_encoder_destroy",
        "opus_encoder_ctl",
        "opus_encode",
        "opus_encode_float",
        "opus_decoder_create",
        "opus_decoder_destroy",
        "opus_decoder_ctl",
        "opus_decode",
        "opus_decode_float",
        "opus_packet_get_nb_samples",
        "opus_strerror",
    ]
    macros: list[str] = []
    for name in names:
        if name in ("OpusEncoder", "OpusDecoder"):
            macros.append(f"-D{name}={prefix}_{name}")
        else:
            macros.append(f"-D{name}={prefix}_{name}")
    return macros


OPUSCPP_OPT_FLAG = "-O2"


def compile_object(
    cxx: str,
    source: pathlib.Path,
    output: pathlib.Path,
    includes: list[pathlib.Path],
    extra_args: list[str],
) -> pathlib.Path:
    output.parent.mkdir(parents=True, exist_ok=True)
    cmd = [cxx, "-std=c++23", OPUSCPP_OPT_FLAG, "-DNDEBUG"]
    for include in includes:
        cmd.extend(["-I", str(include)])
    cmd.extend(extra_args)
    cmd.extend(["-c", str(source), "-o", str(output)])
    run(cmd)
    return output


def link_executable(
    cxx: str,
    sources: list[pathlib.Path],
    objects: list[pathlib.Path],
    includes: list[pathlib.Path],
    output: pathlib.Path,
    libs: list[pathlib.Path],
) -> pathlib.Path:
    output.parent.mkdir(parents=True, exist_ok=True)
    cmd = [cxx, "-std=c++23", OPUSCPP_OPT_FLAG, "-DNDEBUG"]
    for include in includes:
        cmd.extend(["-I", str(include)])
    cmd.extend(str(src) for src in sources)
    cmd.extend(str(obj) for obj in objects)
    cmd.extend(str(lib) for lib in libs)
    if os.name != "nt":
        cmd.append("-lm")
    cmd.extend(["-o", str(output)])
    run(cmd)
    return output


def run_rfc_decode_conformance(harness: pathlib.Path, opus_compare: pathlib.Path, vector_dir: pathlib.Path, report_dir: pathlib.Path) -> dict[str, str]:
    out_dir = report_dir / "rfc_decode"
    log_dir = out_dir / "logs"
    out_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    def stereo_reference_for_mono(dec_path: pathlib.Path) -> pathlib.Path:
        """opus_compare expects its reference input as stereo, even for mono tests."""
        if not dec_path.name.endswith("m.dec"):
            return dec_path
        stereo_sibling = dec_path.with_name(dec_path.stem.removesuffix("m") + ".dec")
        if stereo_sibling.exists() and dec_path.stat().st_size == stereo_sibling.stat().st_size:
            return dec_path
        stereo_path = out_dir / f"{dec_path.stem}_stereo_ref.dec"
        source = dec_path.read_bytes()
        stereo = bytearray(len(source) * 2)
        for index in range(0, len(source), 2):
            sample = source[index : index + 2]
            stereo[2 * index : 2 * index + 2] = sample
            stereo[2 * index + 2 : 2 * index + 4] = sample
        stereo_path.write_bytes(stereo)
        return stereo_path

    passed = 0
    total = 24
    for channels in (1, 2):
        for index in range(1, 13):
            stem = f"testvector{index:02d}"
            bit_path = vector_dir / f"{stem}.bit"
            out_path = out_dir / f"{stem}_{channels}ch.pcm"
            capture([str(harness), "48000", str(channels), str(bit_path), str(out_path), "1"])
            compare_args = [str(opus_compare)]
            if channels == 2:
                compare_args.append("-s")
            compare_args.extend(["-r", "48000"])
            if channels == 1:
                dec_candidates = [vector_dir / f"{stem}m.dec", vector_dir / f"{stem}.dec"]
            else:
                dec_candidates = [vector_dir / f"{stem}.dec", vector_dir / f"{stem}m.dec"]
            matched = False
            matched_reference = ""
            compare_logs: list[tuple[pathlib.Path, int]] = []
            for dec_path in dec_candidates:
                if not dec_path.is_file():
                    continue
                compare_dec_path = stereo_reference_for_mono(dec_path) if channels == 1 else dec_path
                result = subprocess.run(
                    compare_args + [str(compare_dec_path), str(out_path)],
                    text=True,
                    capture_output=True,
                )
                log_path = log_dir / f"{stem}_{channels}ch_vs_{dec_path.stem}.log"
                log_path.write_text((result.stdout or "") + (result.stderr or ""), encoding="utf-8")
                compare_logs.append((log_path, result.returncode))
                if result.returncode == 0:
                    matched = True
                    matched_reference = dec_path.name
                    break
            if not matched:
                for log_path, return_code in compare_logs:
                    print(f"  compare failed rc={return_code}: {log_path}")
                raise RuntimeError(f"RFC decode mismatch for {stem} channels={channels}")
            passed += 1
            print(f"RFC vector PASS {stem} channels={channels} reference={matched_reference}")
    vector_set = "rfc8251" if "rfc8251" in vector_dir.parts else "rfc6716" if "rfc6716" in vector_dir.parts else vector_dir.name
    return {"passed": str(passed), "total": str(total), "vector_set": vector_set}


def run_encode_validation_conformance(
    cxx: str,
    repo_root: pathlib.Path,
    official_lib: pathlib.Path,
    vector_dir: pathlib.Path,
    report_dir: pathlib.Path,
) -> dict[str, object]:
    build_dir = report_dir / "encode_validation"
    build_dir.mkdir(parents=True, exist_ok=True)
    validation_exe = build_dir / ("official_encode_validation.exe" if os.name == "nt" else "official_encode_validation")
    conformance_exe = build_dir / ("conformance_encode.exe" if os.name == "nt" else "conformance_encode")
    codex_obj = compile_object(
        cxx,
        repo_root / "src" / "opus_codec.cpp",
        build_dir / "codex_opus_codec.o",
        [repo_root / "src"],
        current_alias_macros("codex"),
    )
    link_executable(
        cxx,
        [repo_root / "tests" / "official_encode_validation.cpp"],
        [],
        [repo_root / "tests"],
        validation_exe,
        [official_lib],
    )
    link_executable(
        cxx,
        [repo_root / "tests" / "conformance_encode.cpp"],
        [codex_obj],
        [repo_root / "src", repo_root / "tests"],
        conformance_exe,
        [official_lib],
    )
    validation_path = build_dir / "encode_validation.bin"
    capture([str(validation_exe), str(vector_dir), str(validation_path)])
    output = capture([str(conformance_exe), str(vector_dir), str(validation_path)])
    match = re.search(r"Encode conformance completed \((\d+) case checks passed\)", output)
    passed = match.group(1) if match else "0"
    comparisons = []
    case = None
    for line in output.splitlines():
        if line.startswith("PACKET_ACCEPTANCE_PASS "):
            case = line.removeprefix("PACKET_ACCEPTANCE_PASS ")
        elif line.startswith("NATIVE_OFF_WAVEFORM "):
            record = json.loads(line.removeprefix("NATIVE_OFF_WAVEFORM "))
            record["case"] = case
            comparisons.append(record)
    return {
        "passed": passed,
        "packet_acceptance": {"passed": passed, "criterion": "Existing official decode return count; optional encoder packet/final-range bitexact checks are unchanged."},
        "native_off_waveform": {
            "status": "MEASURED" if comparisons else "NOT_RECORDED",
            "reference_library": str(official_lib),
            "configured_official_commit": OFFICIAL_OPUS_COMMIT,
            "scope": "Independent fresh 48kHz Float32 Native/OFF decoder defaults per case, continuous same packets, decode_fec=0, raw frame support without lookahead crop; numeric errors exclude reported nonfinite pairs.",
            "acceptance_threshold": None,
            "cases_expected": int(passed),
            "cases_reported": len(comparisons),
            "frames_expected": sum(row["frames_expected"] for row in comparisons),
            "frames_compared": sum(row["frames_compared"] for row in comparisons),
            "samples": sum(row["samples"] for row in comparisons),
            "differing_samples": sum(row["differing_samples"] for row in comparisons),
            "nonfinite_samples": sum(row["nonfinite_samples"] for row in comparisons),
            "native_return_mismatches": sum(row["native_return_mismatches"] for row in comparisons),
            "official_return_mismatches": sum(row["official_return_mismatches"] for row in comparisons),
            "max_absolute_error": max((row["max_absolute_error"] for row in comparisons), default=None),
            "sum_square_error": sum(row["sum_square_error"] for row in comparisons),
            "bit_exact_cases": sum(row["bit_exact"] is True for row in comparisons),
            "records": comparisons,
        },
    }


def run_perceptual_and_memory(
    cxx: str,
    repo_root: pathlib.Path,
    official_lib: pathlib.Path,
    report_dir: pathlib.Path,
) -> dict[str, object]:
    build_dir = report_dir / "perceptual"
    build_dir.mkdir(parents=True, exist_ok=True)
    curr_obj = compile_object(
        cxx,
        repo_root / "src" / "opus_codec.cpp",
        build_dir / "curr_opus_codec.o",
        [repo_root / "src"],
        current_alias_macros("curr"),
    )
    exe = link_executable(
        cxx,
        [repo_root / "tests" / "perceptual_memory_validation.cpp"],
        [curr_obj],
        [repo_root / "tests"],
        build_dir / ("perceptual_memory_validation.exe" if os.name == "nt" else "perceptual_memory_validation"),
        [official_lib],
    )
    alignment_check = link_executable(
        cxx,
        [repo_root / "tests" / "perceptual_alignment.cpp"],
        [curr_obj],
        [repo_root / "tests"],
        build_dir / ("perceptual_alignment.exe" if os.name == "nt" else "perceptual_alignment"),
        [official_lib],
    )
    run([str(alignment_check)])
    generated_audio = report_dir / "generated_audio"
    run([sys.executable, str(repo_root / "tests" / "generate_synthetic_wav.py"), "--out", str(generated_audio), "--seconds", "6"])
    rows: list[dict[str, str]] = []
    voip_rows: list[dict[str, str]] = []
    memory_output = ""

    def measure_rows(application: str, input_name: str, capture_memory: bool) -> list[dict[str, str]]:
        nonlocal memory_output
        measured: list[dict[str, str]] = []
        for bitrate in BITRATES:
            args = [
                str(exe),
                "--input",
                str(generated_audio / input_name),
                "--bitrate",
                str(bitrate),
                "--application",
                application,
            ]
            if not capture_memory or bitrate != BITRATES[0]:
                args.append("--skip-memory")
            output = capture(args)
            if capture_memory and bitrate == BITRATES[0]:
                memory_output = output
            delta_pattern = (
                r"delta current_minus_official.*?snr_db=([^\s]+).*?"
                r"rms_error=([^\s]+).*?mean_abs_error=([^\s]+).*?"
                r"pesq_style=([^\s]+).*?visqol_style=([^\s]+).*?"
                r"logband_corr=([^\s]+).*?celt_quality=([^\s]+).*?"
                r"packet_bytes_pct=[^\s]+.*?encode_speed_ratio_current_vs_official=([^\s]+)"
            )
            delta_match = re.search(delta_pattern, output)
            if not delta_match:
                raise RuntimeError(f"Could not parse perceptual output for {application} bitrate {bitrate}")
            current_match = re.search(r"^\s*current\s+.*?avg_packet_bytes=([^\s]+)", output, re.MULTILINE)
            official_match = re.search(r"^\s*official\s+.*?avg_packet_bytes=([^\s]+)", output, re.MULTILINE)
            if not current_match or not official_match:
                raise RuntimeError(f"Could not parse effective bitrate for {application} bitrate {bitrate}")
            row = {
                "application": application,
                "bitrate": str(bitrate),
                "snr_delta": normalize_signed_zero(delta_match.group(1)),
                "rms_error_delta": normalize_signed_zero(delta_match.group(2)),
                "mean_abs_error_delta": normalize_signed_zero(delta_match.group(3)),
                "pesq_delta": normalize_signed_zero(delta_match.group(4)),
                "visqol_delta": normalize_signed_zero(delta_match.group(5)),
                "logband_corr_delta": normalize_signed_zero(delta_match.group(6)),
                "celt_delta": normalize_signed_zero(delta_match.group(7)),
                "opuscpp_effective_kbps": effective_kbps(current_match.group(1)),
                "official_effective_kbps": effective_kbps(official_match.group(1)),
            }
            for metric in ("pesq_delta", "visqol_delta", "celt_delta"):
                if float(row[metric]) < 0:
                    print(f"Quality deficit: {metric} for {application} bitrate {bitrate}: {row[metric]}", file=sys.stderr)
            measured.append(row)
        return measured

    rows = measure_rows("audio", "synthetic_music_like_stereo.wav", True)
    voip_rows = measure_rows("voip", "synthetic_voice_like_mono.wav", False)
    memory_pattern = re.compile(
        r"^memory label=([^\s]+).*?private_per_instance=([^\s]+).*?"
        r"working_set_per_instance=([^\s]+)(?:.*?official_api_state_bytes=([^\s]+))?$",
        re.MULTILINE,
    )
    memory_rows = [
        {
            "label": match.group(1),
            "private_per_instance": match.group(2),
            "working_set_per_instance": match.group(3),
            "official_api_state_bytes": match.group(4) or "",
        }
        for match in memory_pattern.finditer(memory_output)
    ]
    if len(memory_rows) != 8:
        raise RuntimeError("Could not parse memory footprint output")
    return {"rows": rows, "voip_rows": voip_rows, "memory_rows": memory_rows}


def publish_metrics_csvs(
    repo_root: pathlib.Path,
    perceptual_rows: list[dict[str, str]],
    voip_rows: list[dict[str, str]],
    memory_rows: list[dict[str, str]],
    benchmark_rows: list[dict[str, str]],
) -> None:
    metrics_dir = repo_root / "tests" / "metrics"
    quality_fields = list(perceptual_rows[0])
    write_csv_rows(metrics_dir / "quality_vs_official.csv", perceptual_rows, quality_fields)
    write_csv_rows(metrics_dir / "quality_vs_official_voip.csv", voip_rows, quality_fields)
    write_csv_rows(
        metrics_dir / "memory_vs_official.csv",
        memory_rows,
        ["label", "private_per_instance", "working_set_per_instance", "official_api_state_bytes"],
    )
    encode_rows = [
        {
            "bitrate": row["bitrate"],
            "opuscpp_encode_ms": row["current_encode_ms"],
            "official_encode_ms": row["official_encode_ms"],
            "speed_ratio": row["encode_speedx"],
            "opuscpp_effective_kbps": row["opuscpp_effective_kbps"],
            "official_effective_kbps": row["official_effective_kbps"],
        }
        for row in benchmark_rows
    ]
    decode_rows = [
        {
            "bitrate": row["bitrate"],
            "opuscpp_decode_ms": row["current_decode_ms"],
            "official_decode_ms": row["official_decode_ms"],
            "speed_ratio": row["decode_speedx"],
        }
        for row in benchmark_rows
    ]
    write_csv_rows(metrics_dir / "encode_speed_vs_official.csv", encode_rows, list(encode_rows[0]))
    write_csv_rows(metrics_dir / "decode_speed_vs_official.csv", decode_rows, list(decode_rows[0]))
    realtime_rows = [
        {
            "bitrate": row["bitrate"],
            "encode_speed_ratio": row["encode_speedx"],
            "decode_speed_ratio": row["decode_speedx"],
            "opuscpp_encode_realtime": f"{60000.0 / float(row['current_encode_ms']):.3f}",
            "official_encode_realtime": f"{60000.0 / float(row['official_encode_ms']):.3f}",
            "opuscpp_decode_realtime": f"{60000.0 / float(row['current_decode_ms']):.3f}",
            "official_decode_realtime": f"{60000.0 / float(row['official_decode_ms']):.3f}",
        }
        for row in benchmark_rows
    ]
    write_csv_rows(metrics_dir / "speed_vs_official_intrinsics_60s.csv", realtime_rows, list(realtime_rows[0]))


def run_benchmark_vs_official(
    cxx: str,
    repo_root: pathlib.Path,
    official_lib: pathlib.Path,
    report_dir: pathlib.Path,
) -> list[dict[str, str]]:
    build_dir = report_dir / "benchmark"
    build_dir.mkdir(parents=True, exist_ok=True)
    curr_obj = compile_object(
        cxx,
        repo_root / "src" / "opus_codec.cpp",
        build_dir / "curr_opus_codec.o",
        [repo_root / "src"],
        current_alias_macros("curr"),
    )
    exe = link_executable(
        cxx,
        [repo_root / "tests" / "benchmark_vs_official.cpp"],
        [curr_obj],
        [repo_root / "tests"],
        build_dir / ("benchmark_vs_official.exe" if os.name == "nt" else "benchmark_vs_official"),
        [official_lib],
    )
    output = capture([str(exe)])
    rows = list(csv.DictReader(output.splitlines()))
    return rows


def run_detector_mode_balance(cxx: str, repo_root: pathlib.Path, report_dir: pathlib.Path) -> list[str]:
    build_dir = report_dir / "detector"
    build_dir.mkdir(parents=True, exist_ok=True)
    curr_obj = compile_object(
        cxx,
        repo_root / "src" / "opus_codec.cpp",
        build_dir / "curr_opus_codec.o",
        [repo_root / "src"],
        current_alias_macros("curr"),
    )
    exe = link_executable(
        cxx,
        [repo_root / "tests" / "detector_mode_balance.cpp"],
        [curr_obj],
        [repo_root / "tests"],
        build_dir / ("detector_mode_balance.exe" if os.name == "nt" else "detector_mode_balance"),
        [],
    )
    output = capture([str(exe)])
    return [line for line in output.splitlines() if line.strip()]


def run_lpc_analysis_validation(
    cxx: str,
    repo_root: pathlib.Path,
    official_lib: pathlib.Path,
    build_dir: pathlib.Path,
    opus_compare: pathlib.Path | None = None,
) -> str:
    build_dir.mkdir(parents=True, exist_ok=True)
    suffix = ".exe" if os.name == "nt" else ""
    comparator = opus_compare or official_lib.with_name(f"opus_compare{suffix}")
    if not comparator.is_file():
        raise FileNotFoundError(comparator)
    current_test = compile_object(cxx, repo_root / "tests/lpc_analysis_filter.cpp",
        build_dir / "lpc_analysis_filter.o", [], current_alias_macros("curr"))
    exe = link_executable(cxx, [repo_root / "tests/lpc_reconstruction_vs_official.cpp"],
        [current_test], [repo_root / "tests"], build_dir / f"lpc_analysis_filter{suffix}", [official_lib])
    matrix = build_dir / "lpc_matrix"
    matrix.mkdir(parents=True, exist_ok=True)
    text = capture([str(exe), str(matrix)]).strip()
    if "lpc_helper_checks=PASS" not in text or "lpc_packet_checks=PASS" not in text:
        raise RuntimeError("LPC helper/public packet markers missing")
    expected = [(c, b) for c in (0, 5, 9, 10) for b in (16000, 24000, 32000, 48000)]
    rows = re.findall(r"^lpc_case complexity=(\d+) bitrate=(\d+) frames=(\d+) silk_frames=(\d+) hybrid_frames=(\d+) celt_frames=(\d+)$", text, re.M)
    if [(int(x[0]), int(x[1])) for x in rows] != expected or any(int(x[2]) != 200 or sum(map(int, x[3:])) != 200 for x in rows):
        raise RuntimeError("LPC original16x200 matrix incomplete")
    def digest(path: pathlib.Path) -> str:
        with path.open("rb") as file:
            return hashlib.file_digest(file, "sha256").hexdigest()
    cases = []
    failures = []
    for row in rows:
        complexity, bitrate, frames, silk, hybrid, celt = map(int, row)
        case = matrix / f"c{complexity}_b{bitrate}"
        native = case / "native16_mono.pcm"
        reference = case / "official48_stereo.pcm"
        if native.stat().st_size != 200 * 320 * 2 or reference.stat().st_size != 200 * 960 * 2 * 2:
            raise RuntimeError("LPC complete PCM sizes mismatch")
        args = [str(comparator), "-r", "16000", str(reference), str(native)]
        start = datetime.datetime.now(datetime.timezone.utc).isoformat()
        result = subprocess.run(args, capture_output=True, text=True)
        end = datetime.datetime.now(datetime.timezone.utc).isoformat()
        (case / "compare.stdout.txt").write_text(result.stdout, encoding="utf-8")
        (case / "compare.stderr.txt").write_text(result.stderr, encoding="utf-8")
        (case / "compare.cmd.json").write_text(json.dumps({"argv": args, "exit": result.returncode, "start": start, "end": end}, indent=2), encoding="utf-8")
        quality = re.search(r"Opus quality metric:\s*([-+0-9.eE]+)", result.stdout + result.stderr)
        cases.append({"complexity": complexity, "bitrate": bitrate, "frames": frames,
            "silk_frames": silk, "hybrid_frames": hybrid, "celt_frames": celt,
            "compare_argv": args, "compare_exit": result.returncode,
            "quality_metric": float(quality.group(1)) if quality else None,
            "native_pcm_path": str(native), "native_pcm_sha256": digest(native),
            "reference_pcm_path": str(reference), "reference_pcm_sha256": digest(reference),
            "packet_sha256": digest(case / "packets.bin"), "ranges_sha256": digest(case / "ranges.csv"),
            "stdout_path": str(case / "compare.stdout.txt"), "stderr_path": str(case / "compare.stderr.txt")})
        if result.returncode != 0 or silk + hybrid == 0:
            failures.append(f"c{complexity}_b{bitrate}")
    coverage = sum(x["silk_frames"] + x["hybrid_frames"] for x in cases)
    report = {"status": "PASS" if not failures and coverage > 0 else "FAIL", "cases": cases,
        "failures": failures, "silk_layer_frames": coverage, "total_frames": 3200,
        "native_rate": 16000, "native_channels": 1, "reference_rate": 48000, "reference_channels": 2,
        "format": "headerless signed16 little-endian PCM", "comparator_path": str(comparator),
        "comparator_sha256": digest(comparator), "official_archive_sha256": digest(official_lib),
        "source_sha256": digest(repo_root / "src/opus_codec.cpp"),
        "oracle": "RFC6716 section6 opus_compare exit0 for each configuration plus per-packet exact final ranges; no per-frame PCM tolerance"}
    (matrix / "RESULTS.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    if report["status"] != "PASS":
        raise RuntimeError("LPC opus_compare/coverage failure: " + ",".join(failures))
    return text + "\nlpc_reconstruction_vs_official=PASS (RFC6716 section6 opus_compare;16cases/3200frames;exact final ranges)\nlpc_analysis_filter=PASS (lower helpers and public decoder acceptance)"


def run_api_behavior_validation(
    cxx: str,
    repo_root: pathlib.Path,
    official_lib: pathlib.Path,
    report_dir: pathlib.Path,
) -> list[str]:
    build_dir = report_dir / "api_behavior"
    build_dir.mkdir(parents=True, exist_ok=True)
    results: list[str] = []
    suffix = ".exe" if os.name == "nt" else ""
    for name in ("decoder_channel_remap", "packet_duration_behavior", "vbr_budget_behavior", "dtx_behavior", "postfilter_bypass"):
        exe = link_executable(
            cxx,
            [repo_root / "tests" / f"{name}.cpp", repo_root / "src" / "opus_codec.cpp"],
            [],
            [repo_root / "src"],
            build_dir / f"{name}{suffix}",
            [],
        )
        output = capture([str(exe)])
        results.extend(line for line in output.splitlines() if line.strip())
    results.append(run_lpc_analysis_validation(cxx, repo_root, official_lib, build_dir))
    for name in ("celt_energy_decode", "stereo_policy", "silk_packet_duration"):
        exe = link_executable(
            cxx, [repo_root / "tests" / f"{name}.cpp"], [], [],
            build_dir / f"{name}{suffix}", [],
        )
        results.append(capture([str(exe)]).strip())
    curr_obj = compile_object(
        cxx,
        repo_root / "src" / "opus_codec.cpp",
        build_dir / "current_codec.o",
        [repo_root / "src"],
        current_alias_macros("curr"),
    )
    dtx_exe = link_executable(
        cxx,
        [repo_root / "tests" / "dtx_vs_official.cpp"],
        [curr_obj],
        [repo_root / "tests"],
        build_dir / f"dtx_vs_official{suffix}",
        [official_lib],
    )
    dtx_output = capture([str(dtx_exe)])
    (build_dir / "dtx_vs_official.txt").write_text(dtx_output, encoding="utf-8")
    results.extend(line for line in dtx_output.splitlines() if line.startswith("dtx_comparison="))
    fec_exe = link_executable(
        cxx,
        [repo_root / "tests" / "fec_vs_official.cpp"],
        [curr_obj],
        [repo_root / "tests"],
        build_dir / f"fec_vs_official{suffix}",
        [official_lib],
    )
    fec_output = capture([str(fec_exe)])
    (build_dir / "fec_vs_official.txt").write_text(fec_output, encoding="utf-8")
    results.extend(line for line in fec_output.splitlines() if line.startswith(("fec_interop=", "fec_quiet_packet_validation=", "fec_summary ")))
    return results


def run_binary_size(cxx: str, repo_root: pathlib.Path, report_dir: pathlib.Path) -> dict[str, str]:
    build_dir = report_dir / "binary_size"
    build_dir.mkdir(parents=True, exist_ok=True)
    obj = compile_object(cxx, repo_root / "src" / "opus_codec.cpp", build_dir / "opus_codec.o", [repo_root / "src"], [])
    size_tool = find_size_tool(cxx)
    if not size_tool:
        return {"status": "size tool unavailable"}
    output = capture([size_tool, str(obj)])
    return {"output": output}


def run_toolchain_checks(repo_root: pathlib.Path, cxx: str, report_dir: pathlib.Path) -> list[str]:
    lines = [f"MinGW/current C++23 compiler: {cxx}"]
    ndk_root = os.environ.get("ANDROID_NDK_ROOT")
    if ndk_root:
        clang = pathlib.Path(ndk_root) / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin" / "aarch64-linux-android21-clang++.cmd"
        if not clang.exists():
            clang = clang.with_suffix("")
        if clang.exists():
            out = report_dir / "toolchain_android.o"
            cmd = [
                str(clang),
                "--target=aarch64-linux-android21",
                "-std=c++23",
                OPUSCPP_OPT_FLAG,
                "-DNDEBUG",
                "-c",
                str(repo_root / "src" / "opus_codec.cpp"),
                "-I",
                str(repo_root / "src"),
                "-o",
                str(out),
            ]
            run(cmd)
            lines.append("Android arm64 Clang C++23: build check passed")
    return lines


def download(url: str, destination: pathlib.Path) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    if destination.exists():
        print(f"Using existing archive: {destination}")
        return
    print(f"Downloading {url} -> {destination}")
    with urllib.request.urlopen(url) as response, destination.open("wb") as out:
        shutil.copyfileobj(response, out)


def extract_tarball(archive: pathlib.Path, out_dir: pathlib.Path) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    marker = out_dir / ".extract_complete"
    if marker.exists():
        print(f"Using existing extraction: {out_dir}")
        return
    print(f"Extracting {archive} -> {out_dir}")
    with tarfile.open(archive, "r:gz") as tf:
        tf.extractall(out_dir)
    marker.write_text("ok\n", encoding="utf-8")


def ensure_official_clone(repo_dir: pathlib.Path) -> None:
    if (repo_dir / ".git").exists():
        if capture(["git", "status", "--porcelain", "--untracked-files=all"], cwd=repo_dir).strip():
            raise RuntimeError("Official reference checkout must be clean; user changes are preserved")
        print(f"Using existing official-opus checkout: {repo_dir}")
    else:
        repo_dir.parent.mkdir(parents=True, exist_ok=True)
        run(["git", "clone", "--no-checkout", "--branch", OFFICIAL_OPUS_TAG, "--depth", "1", OFFICIAL_OPUS_REPO, str(repo_dir)])
    run(["git", "fetch", "--depth", "1", "origin", OFFICIAL_OPUS_COMMIT], cwd=repo_dir)
    run(["git", "checkout", "--detach", OFFICIAL_OPUS_COMMIT], cwd=repo_dir)
    if capture(["git", "rev-parse", "HEAD"], cwd=repo_dir).strip() != OFFICIAL_OPUS_COMMIT:
        raise RuntimeError("Official reference commit does not match the immutable pin")


def configure_and_build_official(repo_dir: pathlib.Path, build_dir: pathlib.Path, generator: str | None) -> None:
    build_dir.mkdir(parents=True, exist_ok=True)
    if generator is None and os.name == "nt":
        generator = "MinGW Makefiles"
    cmd = [
        "cmake",
        "-S",
        str(repo_dir),
        "-B",
        str(build_dir),
        "-DBUILD_SHARED_LIBS=OFF",
        "-DOPUS_DISABLE_INTRINSICS=OFF",
        "-DOPUS_BUILD_PROGRAMS=ON",
        "-DOPUS_BUILD_TESTING=ON",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG",
    ]
    if generator:
        cmd.extend(["-G", generator])
    run(cmd)
    run(["cmake", "--build", str(build_dir), "--config", "Release", "--target", "opus_demo", "opus_compare"])


def build_conformance_harness(repo_root: pathlib.Path, build_dir: pathlib.Path, cxx: str) -> pathlib.Path:
    build_dir.mkdir(parents=True, exist_ok=True)
    suffix = ".exe" if os.name == "nt" else ""
    exe = build_dir / f"conformance_decode{suffix}"
    cmd = [
        cxx,
        "-std=c++23",
        OPUSCPP_OPT_FLAG,
        "-DNDEBUG",
        "-I",
        str(repo_root / "src"),
        str(repo_root / "tests" / "conformance_decode.cpp"),
        str(repo_root / "src" / "opus_codec.cpp"),
        "-o",
        str(exe),
    ]
    if os.name != "nt":
        cmd.append("-lm")
    run(cmd)
    return exe


PREPROCESSING_FIELDS = (
    "snr_db", "segmental_snr_db", "rms_error", "mean_abs_error",
    "pesq_style", "visqol_style", "logband_corr", "logband_error",
    "celt_quality", "celt_masked_error", "celt_highband_error", "stereo_width_error",
)
PREPROCESSING_CASES = {0: ("broad", "mixed", 16000), 1: ("broad", "mixed", 24000),
                       169: ("denoiser_broad", "babble_0", 16000)}


def preprocessing_metric_gate(parent: dict, current: dict, official: dict) -> dict:
    for metrics in (parent, current, official):
        if any(field not in metrics or not math.isfinite(metrics[field]) for field in PREPROCESSING_FIELDS):
            raise ValueError("Preprocessing acceptance requires all12 finite metrics")
    decision = dict(new_OFF_deficits=[], worsened_existing_OFF_deficits=[],
                    reduced_positive_OFF_margins=[], comparisons={})
    for field in PREPROCESSING_FIELDS:
        direction = -1 if field.endswith("_error") else 1
        margin = direction * (current[field] - official[field])
        parent_margin = direction * (parent[field] - official[field])
        change = margin - parent_margin
        decision["comparisons"][field] = dict(parent_signed_OFF_margin=parent_margin,
                                              candidate_signed_OFF_margin=margin, margin_change=change)
        if margin < -1e-10 and parent_margin >= -1e-10:
            decision["new_OFF_deficits"].append(field)
        elif margin < -1e-10 and parent_margin < -1e-10 and change < -1e-10:
            decision["worsened_existing_OFF_deficits"].append(field)
        if margin >= -1e-10 and change < -1e-10:
            decision["reduced_positive_OFF_margins"].append(field)
    decision["status"] = "NO_GO" if decision["new_OFF_deficits"] or decision["worsened_existing_OFF_deficits"] else "PASS"
    return decision


def check_preprocessing_quality(result_paths: list[pathlib.Path]) -> list[dict]:
    results = [json.loads(path.read_text()) for path in result_paths]
    if len(results) != 3 or {row["row_index"] for row in results} != PREPROCESSING_CASES.keys():
        raise ValueError("Preprocessing acceptance requires row169 target plus row1 VOIP24 and row0 VOIP16 controls")
    if len({(row["source"]["sha256"], row["object"]["sha256"]) for row in results}) != 1:
        raise ValueError("Preprocessing results must share one candidate source/object pair")
    decisions = []
    for path, row in zip(result_paths, results):
        files = {}
        for key in ("source", "object", "input", "reference", "baseline_report", "candidate_report"):
            binding = row[key]
            file = (path.parent / binding["path"]).resolve()
            if hashlib.sha256(file.read_bytes()).hexdigest() != binding["sha256"]:
                raise ValueError(f"Stale preprocessing binding: {file}")
            files[key] = file
        index = row["row_index"]
        group, sample, bitrate = PREPROCESSING_CASES[index]
        scope = dict(group=group, sample=sample, application="voip", bitrate=bitrate,
                     complexity=10, postfilter=0, denoise=False)
        if row["scope"] != scope:
            raise ValueError(f"Wrong preprocessing case: row{index}")
        frames = []
        for key in ("input", "reference"):
            with wave.open(str(files[key]), "rb") as wav:
                if (wav.getnchannels(), wav.getframerate(), wav.getsampwidth()) != (1, 48000, 2):
                    raise ValueError(f"Wrong preprocessing PCM format: row{index}")
                frames.append(min(wav.getnframes(), 6 * 48000) // 960)
        if frames[0] != frames[1] or not frames[0]:
            raise ValueError(f"Mismatched preprocessing input/reference duration: row{index}")
        reports = {}
        for lane in ("baseline", "candidate"):
            command = row[lane + "_command"]
            expected = ["--input", str(files["input"]), "--reference", str(files["reference"]),
                        "--application", "voip", "--bitrate", str(bitrate), "--complexity", "10",
                        "--max-seconds", "6", "--skip-memory", "--current-postfilter", "0"]
            if command[1:] != expected:
                raise ValueError(f"Wrong preprocessing producer command: row{index} {lane}")
            lines = files[lane + "_report"].read_text().splitlines()
            headers = [line for line in lines if line.startswith("perceptual validation ")]
            if len(headers) != 1:
                raise ValueError(f"Missing preprocessing report header: row{index} {lane}")
            header = headers[0]
            settings = dict(re.findall(r"([A-Za-z0-9_]+)=([^\s]+)", header))
            expected_settings = dict(bitrate=str(bitrate), official_bitrate=str(bitrate), complexity="10",
                                     channels="1", frames=str(frames[0]), current_postfilter_requested_level="0",
                                     current_voice_denoise_requested="0", pcm16="0", official_decoder_complexity="0")
            if (any(settings.get(key) != value for key, value in expected_settings.items())
                    or f" input={files['input']} reference={files['reference']} " not in header):
                raise ValueError(f"Wrong preprocessing report input/config: row{index} {lane}")
            reports[lane] = {}
            for label in ("current", "official"):
                matches = [line for line in lines if line.strip().startswith(label + " ")]
                if len(matches) != 1:
                    raise ValueError(f"Missing preprocessing {label} metrics: row{index} {lane}")
                metrics = {key: float(value) for key, value in re.findall(r"([A-Za-z0-9_]+)=([^\s]+)", matches[0])}
                if metrics.get("packets") != frames[0]:
                    raise ValueError(f"Wrong preprocessing packet count: row{index} {lane} {label}")
                reports[lane][label] = {field: metrics[field] for field in PREPROCESSING_FIELDS if field in metrics}
        if reports["baseline"]["official"] != reports["candidate"]["official"]:
            raise ValueError(f"Preprocessing reports must share pinned official metrics: row{index}")
        decision = preprocessing_metric_gate(reports["baseline"]["current"], reports["candidate"]["current"],
                                             reports["baseline"]["official"])
        decision.update(row_index=index, role="target" if index == 169 else "control")
        decisions.append(decision)
    return decisions


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Set up official Opus comparison assets and the opuscpp RFC decode harness."
    )
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"), help="C++23 compiler to use for our harness.")
    parser.add_argument("--preprocessing-results", type=pathlib.Path, nargs="+",
                        help="Check bound public reports for row169 target and row0/row1 controls; see tests/README.md.")
    parser.add_argument(
        "--generator",
        default=None,
        help="Optional CMake generator for the official-opus build.",
    )
    parser.add_argument(
        "--download-vectors",
        choices=["none", "rfc6716", "rfc8251", "both"],
        default="rfc8251",
        help="Download RFC vector bundles into tests/external/testvectors.",
    )
    parser.add_argument(
        "--report-out",
        default=None,
        help="Optional path where the final Markdown report should also be copied.",
    )
    parser.add_argument(
        "--opuscpp-opt",
        default="-O2",
        help="Optimization flag for opuscpp harnesses and benchmarks; official Opus remains at -O2 -DNDEBUG.",
    )
    args = parser.parse_args()
    if args.preprocessing_results is not None:
        decisions = check_preprocessing_quality(args.preprocessing_results)
        print(json.dumps(decisions, indent=2))
        return int(any(row["status"] != "PASS" for row in decisions))
    global OPUSCPP_OPT_FLAG
    OPUSCPP_OPT_FLAG = args.opuscpp_opt
    prepend_tool_directory_to_path(args.cxx)

    repo_root = pathlib.Path(__file__).resolve().parents[2]
    external_root = repo_root / "tests" / "external"
    official_repo_dir = external_root / f"official_opus_{OFFICIAL_OPUS_COMMIT[:12]}"
    official_build_dir = repo_root / "build" / f"official_opus_{OFFICIAL_OPUS_COMMIT[:12]}_o2_intrinsics_mingw"
    harness_build_dir = repo_root / "build" / "conformance_decode"
    report_dir = repo_root / "build" / "official_compare_report"
    vector_root = external_root / "testvectors"

    if args.download_vectors in ("rfc6716", "both"):
        archive = vector_root / "downloads" / "opus_testvectors.tar.gz"
        out_dir = vector_root / "rfc6716"
        download(RFC6716_VECTORS_URL, archive)
        extract_tarball(archive, out_dir)
        print(f"Prepared RFC 6716 vectors in: {out_dir}")
    if args.download_vectors in ("rfc8251", "both"):
        archive = vector_root / "downloads" / "opus_testvectors-rfc8251.tar.gz"
        out_dir = vector_root / "rfc8251"
        download(RFC8251_VECTORS_URL, archive)
        extract_tarball(archive, out_dir)
        print(f"Prepared RFC 8251 vectors in: {out_dir}")

    ensure_official_clone(official_repo_dir)
    print(f"Prepared official Opus checkout: {official_repo_dir}")
    configure_and_build_official(official_repo_dir, official_build_dir, args.generator)
    print(f"Built official Opus comparison tools in: {official_build_dir}")
    harness_path = build_conformance_harness(repo_root, harness_build_dir, args.cxx)
    print(f"Built opuscpp decoder conformance harness: {harness_path}")
    official_lib = find_official_library(official_build_dir)
    opus_compare = official_build_dir / ("opus_compare.exe" if os.name == "nt" else "opus_compare")
    vector_dir = find_vector_dir(vector_root)

    with ThreadPoolExecutor(max_workers=4) as pool:
        rfc_job = pool.submit(run_rfc_decode_conformance, harness_path, opus_compare, vector_dir, report_dir)
        encode_job = pool.submit(run_encode_validation_conformance, args.cxx, repo_root, official_lib, vector_dir, report_dir)
        api_job = pool.submit(run_api_behavior_validation, args.cxx, repo_root, official_lib, report_dir)
        quality_job = pool.submit(run_perceptual_and_memory, args.cxx, repo_root, official_lib, report_dir)
        detector_job = pool.submit(run_detector_mode_balance, args.cxx, repo_root, report_dir)
        size_job = pool.submit(run_binary_size, args.cxx, repo_root, report_dir)
        toolchain_job = pool.submit(run_toolchain_checks, repo_root, args.cxx, report_dir)
        rfc, encode = rfc_job.result(), encode_job.result()
        api_behavior, perceptual = api_job.result(), quality_job.result()
        detector_rows, binary_size = detector_job.result(), size_job.result()
        toolchains = toolchain_job.result()
    benchmark_rows = run_benchmark_vs_official(args.cxx, repo_root, official_lib, report_dir)
    publish_metrics_csvs(repo_root, perceptual["rows"], perceptual["voip_rows"], perceptual["memory_rows"], benchmark_rows)
    metrics_report = emit_metrics_report(
        report_dir,
        rfc,
        encode,
        api_behavior,
        perceptual["rows"],
        perceptual["voip_rows"],
        benchmark_rows,
        detector_rows,
        perceptual["memory_rows"],
        binary_size,
        toolchains,
    )
    if args.report_out:
        report_out = pathlib.Path(args.report_out)
        report_out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(metrics_report, report_out)
        metrics_report = report_out

    print()
    print("Setup complete.")
    print(f"- Official Opus repo : {official_repo_dir}")
    print(f"- Official build dir : {official_build_dir}")
    print(f"- opuscpp harness    : {harness_path}")
    print(f"- Vector root        : {vector_root}")
    print(f"- Metrics report     : {metrics_report}")
    print()
    print("RFC decode conformance:")
    print(f"  passed={rfc['passed']}/{rfc['total']}")
    print("Encode interoperability validation:")
    print(f"  passed_cases={encode['passed']}")
    print("API behavior validation:")
    for row in api_behavior:
        print(f"  {row}")
    print("AUDIO perceptual and memory harness:")
    for row in perceptual["rows"]:
        print(
            f"  bitrate={row['bitrate']} pesq_delta={row['pesq_delta']} "
            f"visqol_delta={row['visqol_delta']} celt_delta={row['celt_delta']} "
            f"opuscpp_effective_kbps={row['opuscpp_effective_kbps']} "
            f"official_effective_kbps={row['official_effective_kbps']} "
        )
    print("VOIP perceptual harness:")
    for row in perceptual["voip_rows"]:
        print(
            f"  bitrate={row['bitrate']} pesq_delta={row['pesq_delta']} "
            f"visqol_delta={row['visqol_delta']} celt_delta={row['celt_delta']} "
            f"opuscpp_effective_kbps={row['opuscpp_effective_kbps']} "
            f"official_effective_kbps={row['official_effective_kbps']} "
        )
    print("Speed metrics vs official Opus:")
    for row in benchmark_rows:
        print(
            f"  bitrate={row['bitrate']} encode_speedx={row['encode_speedx']} "
            f"decode_speedx={row['decode_speedx']} "
            f"opuscpp_effective_kbps={row.get('opuscpp_effective_kbps', '')} "
            f"official_effective_kbps={row.get('official_effective_kbps', '')}"
        )
    print("Detector mode-balance spot check:")
    for row in detector_rows:
        print(f"  {row}")
    print("Binary size:")
    print(f"  {binary_size.get('output', binary_size.get('status', 'unavailable')).strip()}")
    print("Toolchains checked:")
    for line in toolchains:
        print(f"  {line}")
    print(f"report saved to: {metrics_report}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
