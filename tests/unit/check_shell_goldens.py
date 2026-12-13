#!/usr/bin/env python3
"""Compare the M2 shell goldens against a fresh driver run.

Usage: check_shell_goldens.py --driver EXE --expected DIR --actual DIR

Runs the driver into --actual, then compares:
  - home.rects.json structurally (exact JSON equality),
  - each PNG by decoded RGBA pixels (exact for the deterministic software
    backend), reporting the first differing pixel and the mismatch count.
Exit 0 only when every expected file matches. Actuals are left in place for
review; this script never updates the expected baseline.
"""
import argparse
import importlib.util
import json
import subprocess
import sys
from pathlib import Path

FRAMES = ["shell-initial.png", "shell-right-60ms.png", "shell-right-settled.png"]


def load_decoder():
    tools = Path(__file__).resolve().parents[2] / "tools" / "tv_assert_frame.py"
    spec = importlib.util.spec_from_file_location("tv_assert_frame", tools)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.decode_png_rgba


def compare_png(expected: Path, actual: Path, decode) -> list[str]:
    if not expected.exists():
        return [f"missing expected {expected.name}"]
    if not actual.exists():
        return [f"missing actual {actual.name}"]
    aw, ah, a = decode(expected.read_bytes())
    bw, bh, b = decode(actual.read_bytes())
    if (aw, ah) != (bw, bh):
        return [f"{expected.name}: dimensions differ ({aw}x{ah} vs {bw}x{bh})"]
    if len(a) != len(b):
        return [f"{expected.name}: decoded size differs ({len(a)} vs {len(b)})"]
    first = None
    count = 0
    for i in range(0, len(a), 4):
        if a[i:i + 4] != b[i:i + 4]:
            if first is None:
                first = i // 4
            count += 1
    if count == 0:
        return []
    w = aw
    x, y = first % w, first // w
    return [f"{expected.name}: {count} differing pixels, first at ({x},{y})"]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--driver", required=True)
    ap.add_argument("--expected", required=True)
    ap.add_argument("--actual", required=True)
    args = ap.parse_args()
    expected = Path(args.expected)
    actual = Path(args.actual)
    actual.mkdir(parents=True, exist_ok=True)
    rc = subprocess.run([args.driver, "--out", str(actual)]).returncode
    if rc != 0:
        print(f"driver failed with {rc}", file=sys.stderr)
        return 1

    failures: list[str] = []
    exp_rects = expected / "home.rects.json"
    act_rects = actual / "home.rects.json"
    if not exp_rects.exists():
        failures.append("missing expected home.rects.json")
    elif json.loads(exp_rects.read_text()) != json.loads(act_rects.read_text()):
        failures.append("home.rects.json differs structurally")

    decode = load_decoder()
    for name in FRAMES:
        failures += compare_png(expected / name, actual / name, decode)

    for f in failures:
        print("FAIL:", f)
    if failures:
        print(f"golden check FAILED ({len(failures)} issue(s)); actuals in {actual}")
        return 1
    print(f"golden check PASS ({len(FRAMES) + 1} files); actuals in {actual}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
