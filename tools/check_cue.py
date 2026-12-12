#!/usr/bin/env python3
"""Fetch /screenshot and count bright pixels in top/bottom bands.
Usage: SILO_DEBUG_TOKEN=... python3 tools/check_cue.py [base-url]
Our PNG encoder emits filter-0 rows with stored zlib blocks; stdlib
zlib handles the IDAT stream regardless."""
import os, sys, urllib.request, zlib, struct

base = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:1997"
token = os.environ.get("SILO_DEBUG_TOKEN", "")
req = urllib.request.Request(base + "/screenshot", headers={"Authorization": f"Bearer {token}"})
png = urllib.request.urlopen(req, timeout=10).read()

pos = 8
idat = b""
w = h = None
while pos < len(png):
    ln, typ = struct.unpack(">I4s", png[pos:pos+8])
    chunk = png[pos+8:pos+8+ln]
    if typ == b"IHDR":
        w, h = struct.unpack(">II", chunk[:8])
    elif typ == b"IDAT":
        idat += chunk
    pos += 12 + ln
raw = zlib.decompress(idat)
stride = 1 + w * 4
assert len(raw) >= stride * h, f"short frame {len(raw)} vs {stride*h}"
def bright(y0, y1):
    n = 0
    for y in range(y0, min(y1, h)):
        row = raw[y*stride+1:(y+1)*stride]
        for x in range(0, len(row), 4):
            r, g, b = row[x], row[x+1], row[x+2]
            if r > 180 and g > 180 and b > 180:
                n += 1
    return n
top = bright(0, int(h*0.25))
mid = bright(int(h*0.4), int(h*0.6))
bot = bright(int(h*0.75), h)
print(f"frame {w}x{h} bright-top25={top} bright-mid={mid} bright-bot25={bot}")
