#!/usr/bin/env python3
"""Run golden PCM vectors through the espeak-tts CLI and compare digests.

Expected digests live in tests/vectors/golden.json (generated from the voicego
classic-espeak plugin on the same pinned eSpeak 1.48.15 source/data). The CLI is
invoked once per vector with a fresh engine, matching a clean utterance.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


def cli_args(binary: Path, data_parent: Path, vec: dict, raw_path: Path, marks_path: Path) -> list[str]:
    args = [str(binary), "--data-parent", str(data_parent),
            "--raw", str(raw_path), "--marks", str(marks_path), "--quiet"]
    mapping = [
        ("voice", "--voice"), ("language", "--language"), ("voice_type", "--voice-type"),
        ("punctuation", "--punctuation"), ("cap_let_recogn", "--capitals"),
    ]
    for key, flag in mapping:
        v = vec.get(key)
        if v:
            args.extend([flag, v])
    ints = [("rate", "--rate"), ("pitch", "--pitch"), ("volume", "--volume"),
            ("pitch_range", "--pitch-range"), ("word_gap", "--param-word-gap")]
    for key, flag in ints:
        if key in vec and vec[key] is not None:
            args.extend([flag, str(vec[key])])
    if vec.get("ssml"):
        args.append("--ssml")
    if vec.get("spelling"):
        args.append("--spelling")
    kind = vec.get("kind", "TEXT").lower()
    if kind != "text":
        args.extend(["--kind", kind])
    if vec.get("sound_icons_dir"):
        args.extend(["--sound-icons-dir", vec["sound_icons_dir"]])
    if vec.get("config"):
        cfg = vec["config"]
        if "punctuation" in cfg:
            args.extend(["--cfg-punctuation", cfg["punctuation"]])
        if "capitals" in cfg:
            args.extend(["--cfg-capitals", str(cfg["capitals"])])
        if "capital_pitch_rise" in cfg:
            args.extend(["--capital-pitch-rise", str(cfg["capital_pitch_rise"])])
        if "pitch_range_baseline" in cfg:
            args.extend(["--pitch-range-baseline", str(cfg["pitch_range_baseline"])])
        for key in ("rate_min", "rate_normal", "rate_max", "word_gap"):
            if key in cfg:
                args.extend(["--" + key.replace("_", "-"), str(cfg[key])])
    others = vec.get("text_flags", [])
    args.extend(others)
    args.append("--")
    args.append(vec["text"])
    return args


def plan_line(vec: dict) -> str:
    kind = {"TEXT": "0", "CHAR": "1", "KEY": "2", "SOUND_ICON": "3"}.get(vec.get("kind", "TEXT").upper(), "0")
    cols = [
        vec["name"],
        vec["text"].encode("utf-8").hex(),
        vec.get("voice", ""),
        vec.get("language", ""),
        vec.get("voice_type", ""),
        str(vec.get("gender", 0)),
        str(vec.get("variant", 0)),
        str(vec.get("age", 0)),
        str(vec.get("rate", 0)),
        str(vec.get("pitch", 0)),
        str(vec.get("pitch_range", 0)),
        str(vec.get("volume", 0)),
        vec.get("punctuation", ""),
        vec.get("cap_let_recogn", ""),
        str(vec.get("word_gap", -1)),
        "1" if vec.get("ssml") else "0",
        "1" if vec.get("spelling") else "0",
        kind,
    ]
    return "\t".join(cols)


def run_sequential(args, vectors: list[dict], data_parent: Path) -> list[dict]:
    runner = Path(args.runner)
    if not runner.is_file():
        raise SystemExit(f"error: vector runner missing: {runner}")
    results = []
    with tempfile.TemporaryDirectory(prefix="espeak-golden-", dir=str(REPO_ROOT / "tmp")) as td:
        tmp = Path(td)
        plan = tmp / "plan.tsv"
        plan.write_text("\n".join(plan_line(v) for v in vectors) + "\n", encoding="utf-8")
        outdir = tmp / "out"
        outdir.mkdir()
        env = dict(os.environ)
        proc = subprocess.run([str(runner), str(data_parent), str(plan), str(outdir)],
                              capture_output=True, text=True, env=env)
        if proc.returncode != 0:
            raise SystemExit(f"error: vector runner failed rc={proc.returncode}: {proc.stderr.strip()}")
        for vec in vectors:
            raw = outdir / (vec["name"] + ".raw")
            marks_file = outdir / (vec["name"] + ".marks")
            data = raw.read_bytes() if raw.exists() else b""
            mark_names = []
            if marks_file.exists():
                for line in marks_file.read_text(encoding="utf-8").splitlines():
                    parts = line.split(" ", 2)
                    if len(parts) == 3 and parts[0] == "MARK":
                        mark_names.append(parts[1])
            results.append({
                "name": vec["name"],
                "sha256": hashlib.sha256(data).hexdigest(),
                "bytes": len(data),
                "marks": mark_names,
            })
    return results


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bin", default=os.environ.get("ESPEAK_TTS_BIN", str(REPO_ROOT / "dist" / "bin" / "espeak-tts")))
    p.add_argument("--data-parent", default=os.environ.get("ESPEAK_TTS_DATA_PARENT", str(REPO_ROOT / "upstream" / "espeak")))
    p.add_argument("--vectors", default=str(REPO_ROOT / "tests" / "vectors" / "vectors.json"))
    p.add_argument("--golden", default=str(REPO_ROOT / "tests" / "vectors" / "golden.json"))
    p.add_argument("--update", action="store_true", help="write measured results to golden.json")
    p.add_argument("--only", default=None)
    p.add_argument("--runner", default=str(REPO_ROOT / "build" / "vector_runner"),
                   help="sequential C vector runner binary (default build/vector_runner)")
    p.add_argument("--per-invocation", action="store_true",
                   help="invoke the CLI once per vector instead of the sequential runner")
    args = p.parse_args()
    binary = Path(args.bin)
    if not binary.is_file():
        print(f"error: CLI binary missing: {binary}", file=sys.stderr)
        return 2
    vectors = json.loads(Path(args.vectors).read_text(encoding="utf-8"))
    golden_path = Path(args.golden)
    golden = {}
    if golden_path.exists() and not args.update:
        golden = {r["name"]: r for r in json.loads(golden_path.read_text(encoding="utf-8"))}
    results = []
    failures = 0
    if not args.per_invocation:
        selected = [v for v in vectors if not args.only or v["name"] == args.only]
        measured = run_sequential(args, selected, Path(args.data_parent))
        if args.update:
            golden_path.write_text(json.dumps(measured, indent=2, sort_keys=True) + "\n", encoding="utf-8")
            print(f"wrote {len(measured)} golden vectors to {golden_path}")
            return 0
        for result in measured:
            exp = golden.get(result["name"])
            if exp is None:
                print(f"FAIL {result['name']}: no golden entry", file=sys.stderr)
                failures += 1
                continue
            ok = (result["sha256"] == exp["sha256"] and result["bytes"] == exp["bytes"]
                  and (result["marks"] or []) == (exp.get("marks") or []))
            if not ok:
                failures += 1
                print(f"FAIL {result['name']}: got sha={result['sha256']} bytes={result['bytes']} marks={result['marks']} "
                      f"want sha={exp['sha256']} bytes={exp['bytes']} marks={exp.get('marks')}", file=sys.stderr)
            else:
                print(f"ok   {result['name']} sha={result['sha256']} bytes={result['bytes']} marks={len(result['marks'] or [])}")
        if failures:
            print(f"{failures} vector(s) failed", file=sys.stderr)
            return 1
        print("golden OK")
        return 0
    with tempfile.TemporaryDirectory(prefix="espeak-golden-", dir=str(REPO_ROOT / "tmp")) as td:
        tmp = Path(td)
        for vec in vectors:
            if args.only and vec["name"] != args.only:
                continue
            raw = tmp / (vec["name"] + ".raw")
            marks = tmp / (vec["name"] + ".marks")
            cmd = cli_args(binary, Path(args.data_parent), vec, raw, marks)
            proc = subprocess.run(cmd, capture_output=True, text=True)
            if proc.returncode != 0:
                print(f"FAIL {vec['name']}: cli rc={proc.returncode} stderr={proc.stderr.strip()}", file=sys.stderr)
                failures += 1
                continue
            data = raw.read_bytes() if raw.exists() else b""
            mark_names = []
            if marks.exists():
                for line in marks.read_text(encoding="utf-8").splitlines():
                    parts = line.split(" ", 2)
                    if len(parts) == 3 and parts[0] == "MARK":
                        mark_names.append(parts[1])
            result = {
                "name": vec["name"],
                "sha256": hashlib.sha256(data).hexdigest(),
                "bytes": len(data),
                "marks": mark_names,
            }
            results.append(result)
            if args.update:
                continue
            exp = golden.get(vec["name"])
            if exp is None:
                print(f"FAIL {vec['name']}: no golden entry", file=sys.stderr)
                failures += 1
                continue
            ok = (result["sha256"] == exp["sha256"] and result["bytes"] == exp["bytes"]
                  and (result["marks"] or []) == (exp.get("marks") or []))
            if not ok:
                failures += 1
                print(f"FAIL {vec['name']}: got sha={result['sha256']} bytes={result['bytes']} marks={result['marks']} "
                      f"want sha={exp['sha256']} bytes={exp['bytes']} marks={exp.get('marks')}", file=sys.stderr)
            else:
                print(f"ok   {vec['name']} sha={result['sha256']} bytes={result['bytes']} marks={len(result['marks'])}")
    if args.update:
        golden_path.write_text(json.dumps(results, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        print(f"wrote {len(results)} golden vectors to {golden_path}")
    if failures:
        print(f"{failures} vector(s) failed", file=sys.stderr)
        return 1
    if not args.update:
        print("golden OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
