#!/usr/bin/env python3
"""Assert the hello frame on TV: center pixel == known clear color.

Fetches PNG from the app's debug server via the laptop tunnel
(ssh -L 1997:<tv>:9999 ... -> http://127.0.0.1:1997/screenshot) and
asserts PNG dims == (1920, 1080) and pixel (960, 540). Clear color duplicated from
src/platform/surface.hpp (kClearR/G/B) — keep in sync.
Also prints GET /state JSON when available.
Task 6: the debug API is token-gated — pass --token (or env
SILO_DEBUG_TOKEN) to send `Authorization: Bearer <token>`.
Exit 0 = PASS, 1 = FAIL.
"""
import argparse
import json
import os
import struct
import sys
import urllib.request
import zlib

CLEAR = (0x12, 0x34, 0x56)  # surface.hpp kClear{R,G,B}
W, H = 1920, 1080


def decode_png_rgba(data: bytes):
    assert data[:8] == b"\x89PNG\r\n\x1a\n", "not a PNG"
    pos, idat, w, h, bitdepth, colortype = 8, b"", 0, 0, 0, 0
    while pos < len(data):
        (length,) = struct.unpack(">I", data[pos:pos + 4])
        ctype = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        if ctype == b"IHDR":
            w, h, bitdepth, colortype = struct.unpack(">IIBB", chunk[:10])
        elif ctype == b"IDAT":
            idat += chunk
        pos += 12 + length
    assert bitdepth == 8 and colortype == 6, f"expected RGBA8 PNG, got depth={bitdepth} type={colortype}"
    raw = zlib.decompress(idat)
    stride = w * 4
    out = bytearray(w * h * 4)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        f = raw[p]; p += 1
        line = bytearray(raw[p:p + stride]); p += stride
        if f == 1:
            for i in range(4, stride):
                line[i] = (line[i] + line[i - 4]) & 0xFF
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif f == 3:
            for i in range(stride):
                a = line[i - 4] if i >= 4 else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif f == 4:
            for i in range(stride):
                a = line[i - 4] if i >= 4 else 0
                b = prev[i]
                c = prev[i - 4] if i >= 4 else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return w, h, out


def get(url, timeout=10, token=""):
    req = urllib.request.Request(url)
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", default="http://127.0.0.1:1997")
    ap.add_argument("--token", default=os.environ.get("SILO_DEBUG_TOKEN", ""))
    args = ap.parse_args()
    try:
        state = get(args.base + "/state", token=args.token).decode(errors="replace")
        print(f"state: {state.strip()}")
        json.loads(state)
    except Exception as e:
        print(f"state: unavailable ({e})")
    try:
        png = get(args.base + "/screenshot", timeout=30, token=args.token)
    except Exception as e:
        print(f"FAIL: cannot fetch /screenshot from {args.base}: {e}")
        return 1
    try:
        w, h, px = decode_png_rgba(png)
    except Exception as e:
        print(f"FAIL: PNG decode: {e}")
        return 1
    print(f"screenshot: {w}x{h}, {len(png)} bytes")
    def pix(x, y):
        i = (y * w + x) * 4
        return tuple(px[i:i + 3])
    if (w, h) != (W, H):
        print(f"FAIL: PNG dims {(w, h)} != {(W, H)}")
        return 1
    center = pix(960, 540)
    print(f"center pixel (960,540): RGB{center} expected {CLEAR}")
    print(f"corner pixels: (0,0)={pix(0, 0)} ({w-1},{h-1})={pix(w-1, h-1)}")
    if center == CLEAR:
        print("PASS")
        return 0
    print("FAIL: center pixel != clear color")
    return 1


if __name__ == "__main__":
    sys.exit(main())
