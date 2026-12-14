#!/bin/sh
# A 4K HEVC 10-bit HDR10 control clip, deliberately WITHOUT Dolby Vision.
#
# Why: the 2160p DV Profile 7 remux measured 5 fps with 4.6 dropped frames/s,
# while this clip - same TV, same player, same pipeline - measured 0.97x wall
# clock with 0 dropped frames. It is the control that separates "the TV cannot
# decode 2160p through this path" from "this Dolby Vision bitstream breaks the
# decode path". Small (20 s, 12 Mbit/s) because it is replayed on every batch.
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
FFMPEG_BIN=${FFMPEG_BIN:-}
if [ -z "$FFMPEG_BIN" ]; then
  for c in /tmp/ffmpeg-*-amd64-static/ffmpeg /tmp/ffpkg/imageio_ffmpeg/binaries/ffmpeg-linux-x86_64-v9.0.2 ffmpeg; do
    if command -v "$c" >/dev/null 2>&1 || [ -x "$c" ]; then FFMPEG_BIN=$c; break; fi
  done
fi
[ -n "$FFMPEG_BIN" ] || { echo "make-4k-control-fixture: no ffmpeg binary found" >&2; exit 2; }
OUT="$REPO/tests/fixtures/u4k10bit.mkv"
"$FFMPEG_BIN" -hide_banner -loglevel error -f lavfi -i "testsrc2=size=3840x2160:rate=24" -t 20 \
  -c:v libx265 -preset ultrafast -x265-params "log-level=error:bframes=0:keyint=48" \
  -pix_fmt yuv420p10le -color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc \
  -b:v 12M -movflags +faststart -y "$OUT"
ls -l "$OUT"
