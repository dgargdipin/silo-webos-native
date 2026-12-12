#!/bin/sh
# Regenerate tiny codec-matrix fixtures (2s, 320x180) in tests/fixtures/:
# spike-vp9.mkv, spike-av1.mkv (video families) and spike-{ac3,eac3,opus,
# mp3,dts,truehd}.mkv (h264 video + target audio). HEVC/H264/AAC fixtures
# already exist (spike-hdr10.mkv / spike-clear.mkv).
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
FFMPEG_BIN=${FFMPEG_BIN:-}
if [ -z "$FFMPEG_BIN" ]; then
  for c in /tmp/ffpkg/imageio_ffmpeg/binaries/ffmpeg-linux-x86_64-v9.0.2 ffmpeg; do
    if command -v "$c" >/dev/null 2>&1 || [ -x "$c" ]; then FFMPEG_BIN=$c; break; fi
  done
fi
[ -n "$FFMPEG_BIN" ] || { echo "make-codec-fixtures: no ffmpeg binary found" >&2; exit 2; }
OUT="$REPO/tests/fixtures"
# Video fixtures: target video codec + AAC audio.
"$FFMPEG_BIN" -y -f lavfi -i testsrc2=size=320x180:rate=15:duration=2 \
  -f lavfi -i sine=frequency=440:duration=2:sample_rate=44100 \
  -map 0:v -map 1:a -c:v libvpx-vp9 -b:v 200k -pix_fmt yuv420p \
  -c:a aac -b:a 64k -ac 1 "$OUT/spike-vp9.mkv" >/dev/null 2>&1 || echo "vp9 mux failed" >&2
"$FFMPEG_BIN" -y -f lavfi -i testsrc2=size=320x180:rate=15:duration=2 \
  -f lavfi -i sine=frequency=440:duration=2:sample_rate=44100 \
  -map 0:v -map 1:a -c:v libvpx -b:v 200k -pix_fmt yuv420p \
  -c:a aac -b:a 64k -ac 1 "$OUT/spike-vp8.mkv" >/dev/null 2>&1 || echo "vp8 mux failed" >&2
"$FFMPEG_BIN" -y -f lavfi -i testsrc2=size=320x180:rate=15:duration=2 \
  -f lavfi -i sine=frequency=440:duration=2:sample_rate=44100 \
  -map 0:v -map 1:a -c:v libsvtav1 -preset 10 -pix_fmt yuv420p \
  -c:a aac -b:a 64k -ac 1 "$OUT/spike-av1.mkv" >/dev/null 2>&1 || echo "av1 mux failed" >&2
# Audio fixtures: h264 video + target audio codec (experimental encoders
# dca/truehd need -strict -2).
for spec in "ac3 ac3" "eac3 eac3" "opus libopus" "mp3 libmp3lame" "dts dca" "truehd truehd"; do
  set -- $spec
  name=$1; enc=$2
  extra=""; ach=1; asr=44100; abr="-b:a 64k"
  case $enc in dca) abr="";; esac # dca encoder rejects low explicit bitrates
  case $name in
    dts) extra="-strict -2"; ach=2; asr=48000;; # dca encoder needs stereo 48k
    truehd) extra="-strict -2";;
  esac
  # shellcheck disable=SC2086
  "$FFMPEG_BIN" -y -f lavfi -i testsrc2=size=320x180:rate=15:duration=2 \
    -f lavfi -i sine=frequency=440:duration=2:sample_rate=$asr \
    -map 0:v -map 1:a -c:v libx264 -preset ultrafast -crf 28 -pix_fmt yuv420p -g 15 \
    -c:a $enc $abr -ac $ach $extra "$OUT/spike-$name.mkv" >/dev/null 2>&1 || echo "$name mux failed" >&2
done
for f in vp9 vp8 av1 ac3 eac3 opus mp3 dts truehd; do
  echo "== spike-$f.mkv"
  "$FFMPEG_BIN" -hide_banner -i "$OUT/spike-$f.mkv" 2>&1 | grep -E "Stream" || true
done
