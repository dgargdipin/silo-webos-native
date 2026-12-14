# Morning handoff - 2026-12-14

Owner slept at ~00:40. Everything below happened unattended, with Astra as
decision authority. Read this first, then Astra's two documents in this folder:
`2026-12-14-astra-night-plan.md` and `2026-12-14-astra-midnight-review.md`, and
the automated `2026-12-14-astra-periodic-review-02.md` (STOP-AND-FIX verdict,
written at 05:18 against `c60a540`).

## What is actually proven

| Claim | Evidence |
|---|---|
| Real playback on the TV through the production async path | device probe at `2ae85df`: attempt 1 played to a terminal 1.933 s, frames + fed packets + verified position; attempt 2 reopened on a distinct attempt id |
| Startup works with this firmware | root cause fixed: feeding starts on accepted Play (`feedReady`), never on an observed PLAYING (the firmware emits PLAYING only after data) |
| Feed replies are understood | the firmware answers `{"returnValue":"Ok"}`; the classifier now PARSES it (unknown/duplicate/nested values are errors) |
| Host suite + ARM cross build green | `tools/host-build.sh` (3/3 ctest targets) and the SDK build at every commit below |
| Resume, chapters, audio switch, subtitles, track menus exist and are host-tested | see the commit list below |

Everything else - HUD navigation on the TV, real audibility, A/V sync, DV/HDR
panel mode, DTS passthrough, subtitle pixels on screen, resume across an app
restart on the device - is **not** proven. The judge desktop (the only host that
can reach the TV) slept at ~01:15 and never came back, so no device batch ran
after the first one.

## What landed tonight (all pushed)

```
2ae85df  firmware Feed reply is JSON; device playback verified
3f7f7e9  product direction part 2 (tracks, subtitles, resume, typography, browsing, performance)
ce82b78  F002 resume baselines the genuine PLAYING callback count
bcb97bc  device-batch fixtures (chapters, dual audio, mixed with ASS cues)
d3e497a  device batch runner + fixture generator
41292b4  F010 repeat seek is a no-op; F014 a cached seek keeps its keyframe
61cf1a6  one command FIFO for physical+debug keys; Application boundary; honest QA runner
ce27d48  F004 a late validator cannot authorize a changed redirect target
b51b772  F006 checked chapter rescale; exactly one current chapter
9b3a243  glyph atlas, textured glyph quads, dirty-update HUD, theme tokens
7ec6c25  F013 a title with parentheses no longer leaks the signed query
1d1747d  fixtures: 6 MB chapter fixture (history cleaned of a 131 MB blob)
34697cb  night log
67ff9ca  resource identity, chapters in the session, AwaitingStartDecision/continueOpen
5c5c810  F009 a music tail after the last picture drains instead of stalling
b2b1ce4  the standalone viewing loop, FreeType in production, resume offer, font packaged
adcd308  styled ASS/SRT/bitmap subtitles composited off the frame thread
19b95df  audio and subtitle choosers built from the tracks the file carries
3dda8ce  audio switching as a transaction
1b8a213  resume persistence works in the production binding (network identity, evidence fields)
c60a540  packet ledger counts an outcome, not a read
57d6154  the Feed reply is parsed, not scanned
cb91be0  a signed locator cannot substitute a different movie mid-stream (P0.1)
8293949  night plan + midnight review in the audit tree, ledger corrections
918a381  known VUI rides every HDR declaration; six HDR observations kept apart
68b8619  an audio switch cannot destroy a playing session (P0.4)
16b6791  the HDR declaration travels with the Load (P0.2a)
```

Fixtures for device work are in `tests/fixtures/`:
`chapter-fixture.mkv` (chapters at 0/60/120 s), `dual-audio.mkv` (440/880 Hz),
`long-mixed.mkv` (two audio tracks + ASS cues + chapters), `spike-subs.mkv`
(ASS, 2 s), `audio-tail.mkv` (2 s video, 4 s audio), plus the older
`spike-clear.mkv`. Regenerate with `tools/make-device-fixtures.sh`
(`FFMPEG_BIN=/tmp/ffmpeg-7.0.2-amd64-static/ffmpeg` on this host).

## The first thing to do in the morning

1. Wake the desktop, then `tools/device-batch.sh` (it waits for the desktop,
   packages the current tree, installs, launches, tunnels and runs
   `tools/tv_assert_player.py`).
2. Then run the node's scenarios one at a time:
   `scp tools/device_probe.py dgarg@100.74.93.2:C:/Users/dgarg/Downloads/` and
   `ssh dgarg@100.74.93.2 'cmd /c "cd /d C:\Users\dgarg\Downloads && py -3 device_probe.py transport"'`
   (also `chapters`, `resume`, `subs`, `perf`). Copy the fixtures to the desktop
   Downloads folder first, or the range server cannot serve them.
3. Astra's order, stop on the first foundational failure: cold `spike-clear.mkv`
   to natural end; `chapter-fixture.mkv` opens with an advancing verified
   position and a transparent HUD; pause, seek while paused, resume (a fresh
   PLAYING callback must exceed `resumeCallbackBase`); chapter next/next/prev
   land on 60 -> 120 -> 60 with matching current indices; Back through the HUD
   and reopen (focus returns, the committed checkpoint is offered); accept
   Resume, reopen, Start over; `spike-subs.mkv` shows the bottom cue then the top
   cue at verified times; `long-mixed.mkv` pause/seek/Off leaves no stale cue;
   `audio-tail.mkv` drains to a proven natural end.

The probe prints one JSON line per observation and a verdict line, and refuses
keys the firmware does not accept (only up/down/left/right/enter/back/longpress
exist; everything else is HUD focus movement).

## What is known broken or unproven (be blunt with the owner)

- **No device proof after `2ae85df`.** Every feature above is host-verified only.
- **HDR/DV**: the declaration now travels with the Load and the six observations
  are separate, but the panel's actual mode has never been observed. DV P7 FEL
  and DV-off-to-AV1 remain unverified claims from M1.
- **Audio switching**: fenced and tested, but audibility and receiver passthrough
  cannot be claimed from accepted packets. The HUD now offers the controls, so
  the first device run must exercise them.
- **Subtitles**: composite and upload paths are tested with synthetic rects and
  the ASS fixture; no device run has shown pixels on the panel. Bitmap formats
  are not qualified.
- **Signed-link privacy (review P0.5)**: the editable link is still exposed in
  the element model and can reach `/state`; the redactor still has delimiter and
  locator-form gaps. A TorBox URL is a capability, so this stays open.
- **State honesty (review P0.6)**: `json_store` can fail after the rename and the
  in-memory source model cannot distinguish that from a failure before it.
- **Identity strength**: an identity backed only by content length can still be
  used as a durable resume identity for the same path; treat it as unverified.
  (The mid-stream substitution case is fixed in `cb91be0`.)
- **17 of 37 adversarial QA cases still fail** (`tools/qa-run.sh`, log at
  `/tmp/silo-qa-run.log`); 20 pass. Two were fixed after the review: a scheme's
  case no longer changes what a link is (`13bef43`) and the diagnostic snapshot
  no longer publishes a signed link's query (`d27d5fc`). These are findings, not
  gate failures - the gate is the unit suite - but several look real and are
  worth promoting:
  audio-choice-open keeps a close count of 0; a second language request takes
  credit for the first switch; a failed Unload is not visible on Sources; bitmap
  subtitle downscaling loses the final word; commentary chosen by title replaces
  the default programme; closing music longer than the queue does not reach
  natural end; Ether stop does not deliver its IDs; a different object key
  inherits a resume point; a shared modification date authorizes a
  different episode on seek; Right does not seek after a landed jump; a second
  Next during a chapter seek rewinds; an unfinished replay with unknown duration
  is not in Continue Watching; Ether does not preserve the accepted resume
  sample on a stopped reply; Resume does not keep the planned French track.
- **Performance**: `frame_metrics` was not built tonight; the 60 fps /
  no-allocation budget has no measurement yet.

## Process notes

- The docker host build mounts the main tree, so lanes ran one at a time in it;
  `third_party/ffmpeg` is gitignored and absent from worktrees, which makes
  worktree builds fail the qualified configuration.
- Two lanes editing one file in a shared tree is what nearly cost the night (the
  audio-switch and HDR lanes both needed `playback_core.cpp`); the resolution was
  exclusive ownership plus a handoff hunk, which is what landed in `16b6791`.
- `progress.md` carries the corrected ledger. Astra's periodic review is the
  authority for what is still wrong.
