#!/usr/bin/env python3
"""Assert the V1 playback composite goldens (packet V1).

Usage: check_playback_goldens.py --driver EXE --actual DIR [--mesa]

Runs the driver into --actual, then checks every decoded RGBA frame exactly:
  - playback-clear.png: every pixel is fully transparent black (the exported
    video plane below the EGL surface is untouched, never inferred),
  - playback-overlay.png / playback-after-hello.png: only the UI overlay rects
    carry pixels, at their exact rects and colours; nothing from a previous
    hello/shell frame survives,
  - playback-subtitle.png: the subtitle overlay lands exactly on its pixel
    rect, unchanged regions stay transparent.
Exit 0 only when every frame matches. Actuals are left in place for review.
"""
import argparse
import importlib.util
import subprocess
import sys
from pathlib import Path

W, H = 1920, 1080
CLEAR = (0, 0, 0, 0)
# UI overlay rects and colours as drawn by the driver.
RECTS = [
    ((100, 100, 200, 60), (0x20, 0x40, 0x60, 255)),
    ((1500, 900, 300, 80), (0x60, 0x40, 0x20, 255)),
]
# Subtitle overlay label rect (bitmap quad) and its colour.
SUBTITLE = (660, 980, 600, 40)
SUBTITLE_RGBA = (255, 255, 255, 255)
# Full-canvas marker of the hello/shell frame rendered before playback.
HELLO = (0x12, 0x34, 0x56, 255)


def load_decoder():
    tools = Path(__file__).resolve().parents[2] / "tools" / "tv_assert_frame.py"
    spec = importlib.util.spec_from_file_location("tv_assert_frame", tools)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.decode_png_rgba


def fill(buf: bytearray, rect, rgba):
    x, y, w, h = rect
    row = bytes(rgba) * w
    for row_index in range(y, y + h):
        start = (row_index * W + x) * 4
        buf[start:start + len(row)] = row


def expected_rects(rects) -> bytes:
    buf = bytearray(bytes(CLEAR) * W * H)
    for rect, rgba in rects:
        fill(buf, rect, rgba)
    return bytes(buf)


def first_diff(actual: bytes, expected: bytes):
    for i in range(0, min(len(actual), len(expected)), 4):
        if actual[i:i + 4] != expected[i:i + 4]:
            pixel = i // 4
            return pixel % W, pixel // W, tuple(actual[i:i + 4]), tuple(expected[i:i + 4])
    return None


def count_diff(actual: bytes, expected: bytes) -> int:
    return sum(1 for i in range(0, min(len(actual), len(expected)), 4)
               if actual[i:i + 4] != expected[i:i + 4])


def check_exact(name: str, actual: bytes, rects, color=HELLO) -> list[str]:
    expected = expected_rects(rects)
    if actual == expected:
        return []
    failures = []
    diff = first_diff(actual, expected)
    if diff is not None:
        failures.append(
            f"{name}: {count_diff(actual, expected)} pixels differ, first at ({diff[0]},{diff[1]})"
            f" actual {diff[2]} want {diff[3]}")
    marker = bytes(color)
    count = sum(1 for i in range(0, len(actual), 4) if actual[i:i + 4] == marker)
    if count:
        failures.append(f"{name}: {count} pixels still carry the pre-playback frame colour {color}")
    return failures


def check_subtitle(name: str, actual: bytes) -> list[str]:
    expected = expected_rects(RECTS)
    sx, sy, sw, sh = SUBTITLE
    white = bytes(SUBTITLE_RGBA)
    marker = bytes(HELLO)
    for y in range(H):
        row = actual[y * W * 4:(y + 1) * W * 4]
        if marker in row:
            return [f"{name}: row {y} still carries the pre-playback frame colour {HELLO}"]
        if not (sy <= y < sy + sh):
            if row != expected[y * W * 4:(y + 1) * W * 4]:
                return [f"{name}: row {y} changes pixels outside the subtitle rect"]
            continue
        if row[:sx * 4] != bytes(CLEAR) * sx or row[(sx + sw) * 4:] != bytes(CLEAR) * (W - sx - sw):
            return [f"{name}: row {y} has pixels outside the subtitle rect"]
        if sy + 1 <= y < sy + sh - 1 and row[(sx + 1) * 4:(sx + sw - 1) * 4] != white * (sw - 2):
            return [f"{name}: row {y} subtitle pixels are not opaque white"]
        # The two edge columns are liable to triangle-rasterization rounding.
        for x0 in (sx, sx + sw - 1):
            if tuple(row[x0 * 4:x0 * 4 + 4]) not in (CLEAR, SUBTITLE_RGBA):
                return [f"{name}: subtitle edge pixel at ({x0},{y}) is neither clear nor white"]
    return []


def check_frame_size(name: str, actual: bytes) -> list[str]:
    if len(actual) != W * H * 4:
        return [f"{name}: decoded size {len(actual)} != {W * H * 4}"]
    return []


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--driver", required=True)
    ap.add_argument("--actual", required=True)
    ap.add_argument("--mesa", action="store_true", help="require the llvmpipe renderer")
    args = ap.parse_args()
    actual_dir = Path(args.actual)
    actual_dir.mkdir(parents=True, exist_ok=True)
    ran = subprocess.run([args.driver, "--out", str(actual_dir)], capture_output=True, text=True)
    if args.mesa and "llvmpipe" not in (ran.stdout + ran.stderr):
        print(f"driver did not report llvmpipe: {ran.stdout.strip()} {ran.stderr.strip()}",
              file=sys.stderr)
        return 1
    if ran.returncode != 0:
        print(f"driver failed with {ran.returncode}", file=sys.stderr)
        return 1

    decode = load_decoder()
    frames = {}

    def load(name: str):
        path = actual_dir / name
        if not path.exists():
            return None
        return decode(path.read_bytes())[2]

    failures: list[str] = []
    for name in ("playback-clear.png", "playback-overlay.png", "playback-after-hello.png",
                 "playback-subtitle.png"):
        px = load(name)
        if px is None:
            failures.append(f"missing {name}")
        else:
            failures += check_frame_size(name, px)
            frames[name] = px
    if failures:
        for f in failures:
            print("FAIL:", f)
        return 1

    failures += check_exact("playback-clear.png", frames["playback-clear.png"], [])
    overlay = frames["playback-overlay.png"]
    failures += check_exact("playback-overlay.png", overlay, RECTS)
    after = frames["playback-after-hello.png"]
    failures += check_exact("playback-after-hello.png", after, RECTS)
    if after != overlay:
        failures.append("playback-after-hello.png differs from playback-overlay.png")
    failures += check_subtitle("playback-subtitle.png", frames["playback-subtitle.png"])

    for f in failures:
        print("FAIL:", f)
    if failures:
        print(f"playback golden check FAILED ({len(failures)} issue(s)); actuals in {actual_dir}")
        return 1
    print(f"playback golden check PASS ({len(frames)} files); actuals in {actual_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
