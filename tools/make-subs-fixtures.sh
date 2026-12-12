#!/bin/sh
# Regenerate tests/fixtures/spike-subs.mkv (H264+AAC+ASS subtitle stream,
# cues from spike3.ass: bottom 0.5-2.5s, {\an8} top 3.0-5.5s).
#
# Bitmap (PGS/DVDSub) fixture: NOT generated. The imageio ffmpeg v9.0.2
# ships a pgssub decoder but no pgssub encoder, and its dvdsub encoder
# accepts only bitmap subtitle input (text->dvdsub is rejected, and the
# CLI will not turn a video stream into a dvdsub stream), so no bitmap
# fixture can be authored with the available binary. The bitmap rect ->
# RGBA path in SubtitleDecoder handles pgssub/dvdsub/xsub/dvbsub rects;
# it stays unexercised until a fixture authored elsewhere (e.g.
# BDSup2Sub/dvdauthor) lands. Documented blocker, see progress.md.
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
FFMPEG_BIN=${FFMPEG_BIN:-}
if [ -z "$FFMPEG_BIN" ]; then
  for c in /tmp/ffpkg/imageio_ffmpeg/binaries/ffmpeg-linux-x86_64-v9.0.2 ffmpeg; do
    if command -v "$c" >/dev/null 2>&1 || [ -x "$c" ]; then FFMPEG_BIN=$c; break; fi
  done
fi
[ -n "$FFMPEG_BIN" ] || { echo "make-subs-fixtures: no ffmpeg binary found" >&2; exit 2; }
mkdir -p "$REPO/tests/fixtures"
"$FFMPEG_BIN" -y -f lavfi -i testsrc2=size=320x180:rate=15:duration=6 \
  -f lavfi -i sine=frequency=440:duration=6:sample_rate=44100 \
  -i "$REPO/tests/fixtures/spike3.ass" \
  -map 0:v -map 1:a -map 2:s \
  -c:v libx264 -preset ultrafast -crf 28 -pix_fmt yuv420p -g 15 \
  -c:a aac -b:a 64k -ac 1 -c:s ass \
  "$REPO/tests/fixtures/spike-subs.mkv" >/dev/null 2>&1
# WebVTT fixture: same cue timings as spike3.ass (bottom 0.5-2.5s,
# top 3.0-5.5s; {\an8} positioning is ASS-only, plain WebVTT text).
printf 'WEBVTT\n\n00:00.500 --> 00:02.500\nBOTTOMCUE first line\n\n00:03.000 --> 00:05.500\nTOPCUE second line\n' > /tmp/spike-subs.vtt
"$FFMPEG_BIN" -y -f lavfi -i testsrc2=size=320x180:rate=15:duration=6 \
  -f lavfi -i sine=frequency=440:duration=6:sample_rate=44100 \
  -i /tmp/spike-subs.vtt \
  -map 0:v -map 1:a -map 2:s \
  -c:v libx264 -preset ultrafast -crf 28 -pix_fmt yuv420p -g 15 \
  -c:a aac -b:a 64k -ac 1 -c:s webvtt \
  "$REPO/tests/fixtures/spike-webvtt.mkv" >/dev/null 2>&1 || echo "make-subs-fixtures: WebVTT mux failed" >&2
"$FFMPEG_BIN" -hide_banner -i "$REPO/tests/fixtures/spike-webvtt.mkv" 2>&1 | grep -E "Stream" || true
echo "make-subs-fixtures: wrote spike-subs.mkv (bitmap fixture: see header comment)"
"$FFMPEG_BIN" -hide_banner -i "$REPO/tests/fixtures/spike-subs.mkv" 2>&1 | grep -E "Stream|Duration" || true
"$FFMPEG_BIN" -y -f lavfi -i testsrc2=size=320x180:rate=15:duration=6 \
  -f lavfi -i sine=frequency=440:duration=6:sample_rate=44100 \
  -i "$REPO/tests/fixtures/spike3.ass" \
  -map 0:v -map 1:a -map 2:s \
  -c:v libx264 -preset ultrafast -crf 28 -pix_fmt yuv420p -g 15 \
  -c:a aac -b:a 64k -ac 1 -c:s ssa \
  "$REPO/tests/fixtures/spike-ssa.mkv" >/dev/null 2>&1 || echo "make-subs-fixtures: SSA mux failed" >&2
"$FFMPEG_BIN" -hide_banner -i "$REPO/tests/fixtures/spike-ssa.mkv" 2>&1 | grep -E "Stream" || true
