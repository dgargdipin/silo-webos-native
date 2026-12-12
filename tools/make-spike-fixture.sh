#!/bin/sh
# Regenerate tests/fixtures/spike-clear.mkv (clear H.264/AACx2 + SRT).
# Fixture: 320x180@15 test pattern, 440Hz + 880Hz tones, two subtitle
# cues (second is an uppercase {\an8} top cue in source SRT text).
# Forced keyframes every 15 frames (-g 15 = 1s at 15fps) so demux seeks
# land on a nearby keyframe (spike 5 seek landing).
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
FFMPEG_BIN=${FFMPEG_BIN:-}
if [ -z "$FFMPEG_BIN" ]; then
  for c in /tmp/ffpkg/imageio_ffmpeg/binaries/ffmpeg-linux-x86_64-v9.0.2 ffmpeg; do
    if command -v "$c" >/dev/null 2>&1 || [ -x "$c" ]; then FFMPEG_BIN=$c; break; fi
  done
fi
[ -n "$FFMPEG_BIN" ] || { echo "make-spike-fixture: no ffmpeg binary found" >&2; exit 2; }
mkdir -p "$REPO/tests/fixtures"
cat > "$REPO/tests/fixtures/spike.srt" <<'SRT'
1
00:00:00,200 --> 00:00:00,900
BOTTOMCUE first line

2
00:00:01,100 --> 00:00:01,800
{\an8}TOPCUE second line

SRT
"$FFMPEG_BIN" -y -f lavfi -i testsrc2=size=320x180:rate=15:duration=2 \
  -f lavfi -i sine=frequency=440:duration=2:sample_rate=44100 \
  -f lavfi -i sine=frequency=880:duration=2:sample_rate=44100 \
  -i "$REPO/tests/fixtures/spike.srt" \
  -map 0:v -map 1:a -map 2:a -map 3:s \
  -c:v libx264 -preset ultrafast -crf 28 -pix_fmt yuv420p -g 15 \
  -c:a aac -b:a 64k -ac 1 -c:s srt \
  -metadata:s:v:0 handler_name=spike-video \
  "$REPO/tests/fixtures/spike-clear.mkv" >/dev/null 2>&1
echo "make-spike-fixture: wrote tests/fixtures/spike-clear.mkv"
