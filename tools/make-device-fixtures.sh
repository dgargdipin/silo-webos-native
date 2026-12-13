#!/bin/sh
# Device-batch fixtures (Astra night plan, "prepare once before batch A").
#
#   chapter-fixture.mkv  3 min H.264/AAC, chapters at 0/60/120 s + indent
#   dual-audio.mkv       60 s, two distinguishable AAC tracks (440 / 880 Hz)
#   long-mixed.mkv       120 s, two audio tracks, ASS subtitles, chapters
#
# Small on purpose (320x180, ~200 kbit/s): the TV must stream these from the
# desktop range server, and the batch repeats them on every run.
set -eu
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
FFMPEG_BIN=${FFMPEG_BIN:-}
if [ -z "$FFMPEG_BIN" ]; then
  for c in /tmp/ffmpeg-*-amd64-static/ffmpeg /tmp/ffpkg/imageio_ffmpeg/binaries/ffmpeg-linux-x86_64-v9.0.2 ffmpeg; do
    if command -v "$c" >/dev/null 2>&1 || [ -x "$c" ]; then FFMPEG_BIN=$c; break; fi
  done
fi
[ -n "$FFMPEG_BIN" ] || { echo "make-device-fixtures: no ffmpeg binary found" >&2; exit 2; }
OUT="$REPO/tests/fixtures"
V="-f lavfi -i testsrc2=size=320x180:rate=15"

cat > /tmp/chapters.txt <<'CH'
;FFMETADATA1
[CHAPTER]
TIMEBASE=1/1000
START=0
END=60000
title=Opening
[CHAPTER]
TIMEBASE=1/1000
START=60000
END=120000
title=Second chapter
[CHAPTER]
TIMEBASE=1/1000
START=120000
END=180000
title=Credits
CH

printf '1\n00:00:02,000 --> 00:00:06,000\n{\\an8}TOP CUE scene two\n\n2\n00:00:30,000 --> 00:00:34,000\nBOTTOM CUE thirty\n\n3\n00:01:05,000 --> 00:01:09,000\n{\\an8}TOP CUE at sixty five\n\n4\n00:01:40,000 --> 00:01:44,000\nBOTTOM CUE one forty\n' > /tmp/long.srt

# 1. Chapters, plain AAC.
"$FFMPEG_BIN" -y -t 180 $V -f lavfi -i sine=frequency=440:duration=180:sample_rate=48000 \
  -f ffmetadata -i /tmp/chapters.txt \
  -map 0:v -map 1:a -map_metadata 2 -map_chapters 2 \
  -c:v libx264 -preset veryfast -b:v 200k -g 30 -pix_fmt yuv420p \
  -c:a aac -b:a 64k -ac 2 "$OUT/chapter-fixture.mkv" >/dev/null 2>&1

# 2. Two distinguishable audio tracks.
"$FFMPEG_BIN" -y -t 60 $V -f lavfi -i sine=frequency=440:duration=60:sample_rate=48000 \
  -f lavfi -i sine=frequency=880:duration=60:sample_rate=48000 \
  -map 0:v -map 1:a -map 2:a \
  -c:v libx264 -preset veryfast -b:v 200k -g 30 -pix_fmt yuv420p \
  -c:a aac -b:a 64k -ac 2 -metadata:s:a:0 language=eng -metadata:s:a:1 language=fra \
  "$OUT/dual-audio.mkv" >/dev/null 2>&1

# 3. The combined pressure fixture: two audio tracks, ASS cues, chapters.
"$FFMPEG_BIN" -y -t 120 $V -f lavfi -i sine=frequency=440:duration=120:sample_rate=48000 \
  -f lavfi -i sine=frequency=880:duration=120:sample_rate=48000 -i /tmp/long.srt \
  -f ffmetadata -i /tmp/chapters.txt \
  -map 0:v -map 1:a -map 2:a -map 3:s -map_metadata 4 -map_chapters 4 \
  -c:v libx264 -preset veryfast -b:v 200k -g 30 -pix_fmt yuv420p \
  -c:a aac -b:a 64k -ac 2 -c:s srt \
  -metadata:s:a:0 language=eng -metadata:s:a:1 language=fra \
  "$OUT/long-mixed.mkv" >/dev/null 2>&1

# 4. A two second audio tail after the last picture (F009 evidence): 2 s of
#    video, 4 s of audio, so the tail must drain rather than look like a stall.
"$FFMPEG_BIN" -y -t 2 $V -f lavfi -i sine=frequency=440:duration=4:sample_rate=48000 \
  -map 0:v -map 1:a \
  -c:v libx264 -preset veryfast -b:v 200k -g 30 -pix_fmt yuv420p \
  -c:a aac -b:a 64k -ac 2 "$OUT/audio-tail.mkv" >/dev/null 2>&1

ls -l "$OUT"/chapter-fixture.mkv "$OUT"/dual-audio.mkv "$OUT"/long-mixed.mkv "$OUT"/audio-tail.mkv
