#!/bin/sh
# Regenerate tests/fixtures/spike-hdr10plus.mp4: spike-hdr10.mp4 with a
# synthetic HDR10+ SEI (type 39, payloadType 4, B5 00 3C 00 01 ...) injected
# before the first slice NAL. libx265 in the imageio ffmpeg emits no HDR10+
# SEI without dynamic-json input, so injection is the fixture route
# (2026-12-12). MP4 mux keeps the SEI; Matroska mux rejects the packet.
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
FFMPEG_BIN=${FFMPEG_BIN:-/tmp/ffpkg/imageio_ffmpeg/binaries/ffmpeg-linux-x86_64-v9.0.2}
"$FFMPEG_BIN" -y -i "$REPO/tests/fixtures/spike-hdr10.mp4" -map 0:v -c copy -f hevc /tmp/hdr10.265 >/dev/null 2>&1
python3 - <<'PY'
d = open('/tmp/hdr10.265', 'rb').read()
nals, i = [], 0
while True:
    j = d.find(b'\x00\x00\x00\x01', i)
    if j < 0: break
    nals.append(j); i = j + 4
hdr10plus = b'\x4e\x01\x04\x07\xb5\x00\x3c\x00\x01\x00\x00\x80'
target = next(j for j in nals if (d[j + 4] >> 1) & 0x3F in (19, 20, 1, 2))
open('/tmp/hdr10plus.265', 'wb').write(d[:target] + b'\x00\x00\x00\x01' + hdr10plus + d[target:])
PY
"$FFMPEG_BIN" -y -f hevc -framerate 15 -i /tmp/hdr10plus.265 \
  -f lavfi -i sine=frequency=440:duration=3:sample_rate=44100 \
  -map 0:v -map 1:a -c:v copy -c:a aac -b:a 64k -ac 1 \
  "$REPO/tests/fixtures/spike-hdr10plus.mp4" >/dev/null 2>&1
echo "wrote spike-hdr10plus.mp4"
