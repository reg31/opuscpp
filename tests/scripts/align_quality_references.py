"""Derive the aligned reference set from the immutable replacement benchmark v1."""

import argparse
from array import array
import hashlib
import io
import json
from pathlib import Path
import math
import sys
import tempfile
import wave


V1 = "0731aa1d32324294e7cf2128a0ea7c30273ac876666aa79f8cd656b57166357f"
CLEAN = {
    "contam_dc_clip005": "871154e5d84db930d6c7c8349529d7bb14c70e35fb1e8fa048e771cd42c06b2c",
    "contam_dc_mid": "44678ad4e824ee86afebbae56568209eb5629aa27c8aef432d8df4ae36c7b8b5",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def checked(path, expected):
    data = path.read_bytes()
    if digest(data) != expected:
        raise ValueError(f"Fixture hash mismatch: {path}")
    return data


def hazel_reference(source, samples, contaminated):
    x = array("h", source[:samples * 2])
    if sys.byteorder != "little":
        x.byteswap()
    scale = 10 ** (-21 / 20) / math.sqrt(sum(v * v for v in x) / samples)
    gain = min(1.0, .98 / max(abs(v * scale + .07) for v in (min(x), max(x))))

    def render(offset):
        data = array("h", (round((v * scale + offset) * gain * 32768) for v in x))
        if sys.byteorder != "little":
            data.byteswap()
        return data.tobytes()

    with wave.open(io.BytesIO(contaminated)) as wav:
        if (wav.getnchannels(), wav.getsampwidth(), wav.getframerate(), wav.getnframes()) != (1, 2, 48000, samples):
            raise ValueError("Unexpected input format")
        if wav.readframes(samples) != render(.07):
            raise ValueError("Cannot reproduce contaminated input from its clean source")
    buf = io.BytesIO()
    with wave.open(buf, "wb") as wav:
        wav.setparams((1, 2, 48000, samples, "NONE", "not compressed"))
        wav.writeframes(render(0))
    return buf.getvalue()


def generate(source, target):
    manifest = json.loads(checked(source / "MANIFEST.json", V1))
    recipe = json.loads(checked(source / "QUALITY_RECIPE.json", manifest["previous_quality_recipe_sha256"]))
    plan = json.loads(checked(source / "QUALITY_CASE_PLAN.json", manifest["quality_execution_plan_sha256"]))
    voice = manifest["source_pins"]["hazel_voice"]
    pcm = checked(source / voice["path"], voice["sha256"])
    fixtures = manifest["qualities"]
    references = {}
    changed = {}
    for key in sorted(set(plan["aliases"].values())):
        job = recipe["commands"][key + ".cmd"]
        args, pins = job["argv"], job["input_sha256"]
        path = args[args.index("--input") + 1]
        item = fixtures[pins[path]]
        name = item["recipe"]
        if name not in CLEAN and name != "chal_mixed":
            continue
        pos = args.index("--reference") + 1
        old = args[pos]
        if name in CLEAN:
            ref = CLEAN[name]
            if ref not in references:
                noisy = checked(source / item["path"], item["sha256"])
                data = hazel_reference(pcm, item["samples_per_channel"], noisy)
                if digest(data) != ref:
                    raise ValueError(f"Unexpected reference hash for {name}")
                wav = f"clean_{name}.wav"
                references[ref] = data
                fixtures[ref] = dict(item, original_sha256=ref, sha256=ref, path="audio/" + wav,
                                     aliases=[wav], roles=["--reference"], recipe="hazel_voice_clean")
                fixtures[ref].pop("rms_dbfs", None)
            args[pos] = fixtures[ref]["path"]
        else:
            ref = pins[path]
            args[pos] = path
            item["roles"] = ["--input", "--reference"]
        item["aligned_clean_original_sha256"] = ref
        changed[key] = [pins[old], ref]
        pins[args[pos]] = ref
        if old not in args:
            del pins[old]
    if len(changed) != 18 or set(references) != set(CLEAN.values()):
        raise ValueError("Unexpected reference coverage")

    for pin in manifest["source_pins"].values():
        path = target / pin["path"]
        path.parent.mkdir(exist_ok=True)
        checked(source / pin["path"], pin["sha256"])
        path.hardlink_to(source / pin["path"])
    for name in ("QUALITY_CASE_PLAN.json", "FIXTURE_SHAPES.json", "SOURCE_MANIFEST.json"):
        (target / name).hardlink_to(source / name)
    for item in fixtures.values():
        path = target / item["path"]
        path.parent.mkdir(exist_ok=True)
        if item["sha256"] in references:
            path.write_bytes(references[item["sha256"]])
        else:
            checked(source / item["path"], item["sha256"])
            path.hardlink_to(source / item["path"])
    raw = (json.dumps(recipe, indent=2) + "\n").encode()
    (target / "QUALITY_RECIPE.json").write_bytes(raw)
    manifest.update(id="replacement-benchmark-v2", parent_manifest_sha256=V1,
                    alignment_sha256=digest(Path(__file__).read_bytes()),
                    reference_changes=changed, quality_recipe_sha256=digest(raw))
    raw = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode()
    (target / "MANIFEST.json").write_bytes(raw)
    (target / "MANIFEST.sha256").write_text(digest(raw) + "  MANIFEST.json\n", encoding="ascii", newline="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("target", type=Path, help="New directory on the same volume as the pinned WAVs")
    options = parser.parse_args()
    if options.target.exists():
        parser.error("Choose a new fixture directory")
    with tempfile.TemporaryDirectory(dir=options.target.parent) as stage:
        result = Path(stage) / "fixtures"
        result.mkdir()
        generate(options.source, result)
        result.rename(options.target)
