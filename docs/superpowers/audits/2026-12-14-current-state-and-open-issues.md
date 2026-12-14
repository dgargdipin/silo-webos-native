# Current state and open issues - for Astra's review

Written 2026-12-14 evening. This is the handover document for an independent
review: what is proven, what is measured, what is broken, and what I would not
trust. Everything below was checked against this tree, not against memory.

- Branch: `feat/native-m1-player-core`, HEAD `7c3189f` plus the lane running now.
- Host gate: `tools/host-build.sh` - 3/3 ctest targets green (unit, M2 shell QA,
  M2 goldens); ARM cross build green.
- Device: LG OLED48C46LA, webOS 10.3.1, firmware 33.31.68; debug API on :9999
  over the owner's desktop; every device claim below came from that API or a
  screenshot captured from it.

## 1. Proven on the device (not host-only)

| Area | Evidence |
|---|---|
| Playback through the production path | attempt plays, first frame, advancing verified position, natural end, retained terminal record, cleanup `succeeded` |
| Chapters | `chapter-fixture.mkv`: HUD shows `0:01:00 - Second chapter` and `Next: 0:02:00 - Credits (0:00:59 left)`; "Next ch" gives `requested 60.000 s`, `landing 60.000 s` (== target), segment advanced, verified |
| Resume (verified identity) | checkpoint 11.933 s -> Back (`userStop`) -> reopen -> offer 11.933 s `pending` -> Enter -> landed 10.0 s keyframe, observed 10.333 s |
| Resume (no validator) | identical flow with a validator-less link: `identityStrength: "uncertain"`, prompt reads "Resume from 1:02 - this link could not be verified" |
| Subtitles | SRT + ASS: cue visible with interval and `rect`, `backend: "ass"`, correct bottom-centre placement, `\an8` top cue in the authored yellow, cue clears between cues |
| Typography | `font.backend: "freetype"` on device; packaged DejaVu face; subtitles use the same face via `SessionConfig::subtitleFontPath` |
| Audio switching | choosing the second AAC track: `requested 2, active 2, state "applied"`, playback continues (pipeline reload, per Astra's ruling) |
| Audio chooser at open | a 2160p remux with a FLAC default now lists all five tracks, marks FLAC refused with its reason, and the DTS 5.1 choice starts playback |
| Display title | allowlisted `filename=` shown ("Rocky.1976...CiNEPHiLES.mkv"); the token stays hidden |
| Back / teardown | recorder: `command.completed routeAfter=sources` < 1 ms, `session.stop.completed` 99 ms later |
| Observability | `GET /events` returns typed records (no strings at all), `GET /diagnostics?seconds=180` returns events + 1 Hz samples with honest coverage; recorder `capacity 4096`, `producerDrops 0` |
| Device gate fails closed | `tools/device_probe.py --self-test` runs all scenarios against a frozen target: 4/4 fail, 0 wrongly pass. Against the TV: transport 11/11, chapters 14/14, subtitles 12/12, resume 13/13 |

## 2. Measurements (the ones that matter)

**A 2160p remux stuttered.** Rocky (1976), 81.6 GB, 7181.95 s (90.9 Mbit/s
average), DV/HDR HEVC with 5 audio tracks:

| Measurement | Value |
|---|---|
| media advanced | 1.71 s in 24.6 s -> **speed ratio 0.069** |
| frames | 1.6/s (expected 23.976) |
| throughput | **6.8 Mbit/s** |
| max callback gap | 2003 ms |
| pipeline errors / buffer-full | 0 / 0 |
| desktop, one connection, 100 MB | **68.9 Mbit/s** |
| desktop, eight connections | **~256 Mbit/s** |

Diagnosis: decoder starved, not overloaded. `RangeAvio` builds and destroys a
curl easy handle per 256 KiB window, so every window pays a new TCP+TLS
handshake; at 6.8 Mbit/s that is ~3.2 windows/s, which is handshake-limited.
Even fixed, this release needs more than one connection (90.9 vs 68.9 Mbit/s).
A lane is in flight on handle reuse, 2 MiB windows, read-ahead and published
throughput evidence.

## 3. Open defects (ordered by damage)

| # | Issue | Where | Status |
|---|---|---|---|
| 1 | Transport loses ~10x to per-window connection churn | `src/player/range_avio.cpp` | lane in flight |
| 2 | This class of release needs >1 connection | design | not started; needs a decision (parallel range streams with per-stream continuity) |
| 3 | Search (on-screen + platform keyboard) missing | `src/ui/search_screen.*` (does not exist) | milestone E2, not started |
| 4 | Performance budget unmeasured; per-frame JSON and snapshot copies still on the frame thread | `src/main.cpp`, `src/platform/application.cpp`, `src/platform/rolling_timing.hpp` | milestone F, not started |
| 5 | Ether catalog/transport not in production; exact-release binding still quarantined | `src/ether/*` | deliberately unavailable until the server proves exact releases |
| 6 | Bitmap subtitles (PGS/VobSub) untested on device | `src/player/subtitle_compositor.cpp` | host tests only |
| 7 | `qa_tests` target does not link (missing project objects) | `CMakeLists.txt:210-244` | not started (Astra M7) |
| 8 | Source durability results need the same treatment on the progress path (sources are done) | `src/media/state_worker.cpp` | partially done |
| 9 | Checkpoint scheduling after a backward seek can starve periodic saves (M1); near-repeat seek can time out (M11); delayed PAUSED after resume (M15); double pending open (M16); rapid-seek semantics (M14) | see the reconciliation doc | not started |
| 10 | Audibility, A/V sync, panel DV/HDR mode, receiver passthrough | owner-only observation | never claimed |

Adversarial ledger: `tests/qa/FINDINGS.md` holds 37 findings; at the last full
run 20 of 37 cases passed. The most consequential still-failing ones:
F026 switching languages with queued audio fails playback, F027 Back hides a
failed unload, F029 title-only commentary displaces the default soundtrack,
F030 Play closes a TrueHD remux before the viewer can choose audio, F031 a
refused switch back to English appears applied, F034 Back can start the movie it
cancelled, F036 Next offers a chapter beyond a trimmed movie's end.

## 4. What I would not trust without checking

- Any claim of "plays everything": one device, one firmware, one TV.
- Any performance claim: there is no frame-budget measurement yet.
- Anything about DV P7 FEL, DV mode on the panel, or DTS:X passthrough.
- `codex`/Astra cost accounting: 29 Astra calls over 35 h cost ~119 M input
  tokens (96% cache reads); timed 4-hourly reviews were the waste and are off.
- The old `tools/device_probe.py` verdicts (before today): it passed a frozen
  player.

## 5. What to review, specifically

1. The transport redesign now in flight (`range_avio`): is one reused handle
   with 2 MiB windows and read-ahead the right call, and what is the correct
   invariant for >1-connection streaming without weakening continuity?
2. The audio-chooser-at-open flow (`fc507c9`): is "refuse only when no supported
   track exists" implemented honestly, including the resume-offer interaction?
3. The uncertain-identity resume (`8a66461`): is `identityStrength` published and
   used consistently, and can an uncertain record ever be mistaken for verified?
4. The identity/timeline work (`b9da04a`): one elapsed timeline for position,
   chapters, resume and cues - is the normalisation complete, especially for
   negative origins and discontinuities?
5. The device gate (`tools/device_probe.py`): is the fail-closed design
   sufficient, and what negative control is still missing?
6. Priorities for the remaining milestones (E2 search, F performance, G honesty,
   H qualification) given the measurements above.

## 9. Transport after the handle-reuse + read-ahead lane (device measurement, 2026-12-14)

Same Rocky remux link, same TV, `windowBytes 2097152`:

| Measurement | Before | After |
|---|---|---|
| media advance vs wall clock | 0.069 | **0.98-1.00** |
| video frames delivered | 1.6/s | **21-24/s** (film is 23.976) |
| transport | 6.8 Mbit/s | **84 Mbit/s sustained** (rolling 52-155) |
| windows that were already prefetched | n/a | **every window** (prefetchedWindows tracks windows) |
| pipeline errors / buffer-full | 0 / 0 | 0 / 0 |

The film needs 90.9 Mbit/s average (81.6 GB / 7181.95 s). A linear chapter
seek still stutters: the read-ahead has to be rebuilt at the new position
while the sustained single-connection rate (84) sits *below* the film's
average (90.9), so it never catches up. Owner also observed on device: the
2160p remux's default FLAC 2.0 is refused with its reason and the audio
chooser offers the DTS tracks, which played.

**Correction (owner challenged the bandwidth explanation, and was right).** A
bandwidth ceiling cannot explain "smooth, then permanently rough": feeding
stayed at frame rate the whole time. Re-measured at 500 ms resolution on the
same attempt after a chapter seek:

| Measurement | Value |
|---|---|
| video packets fed | 24/s (5310 packets fed for 221 s of film) |
| firmware FRAMEREADY | 4.7/s |
| firmware DROPPED_FRAME | **4.6/s** (`clock.droppedFrames` 2407 and climbing) |
| `maxCallbackGapMs` | **1202** |
| transport | 84 Mbit/s steady, every window prefetched, 0 pipeline errors |

So the demuxer feeds every frame and the *decoder output* collapses: the
pipeline is dropping frames continuously, and transport is no longer the
limiter.

Control (new `tools/make-4k-control-fixture.sh`, 3840x2160 HEVC 10-bit HDR10,
no Dolby Vision, 20 s, 12 Mbit/s): same TV, same player, same attempt mechanics
-> **ratio 0.97, 0 dropped frames**. A plain 4K HDR10 stream on this pipeline is
fine, so 2160p feeding, 10-bit colour and HDR signaling are not the fault.

The stream that fails is Dolby Vision **Profile 7 with an enhancement layer**
(`dvProfile 7, elPresent true, rpuPresent true, dvCompatibilityId 6`), declared
to the TV as `hdrType HDR10` *and* `DolbyHdrInfo{profileId 7, trackType single}`.
Kodi's documented webOS behaviour (docs/kodi-reference.md §7) is to never feed
P7 raw: it converts profile 7 to profile 8, dropping the EL, and downgrades
`hdrType` to HDR10 when DV is removed. We feed it raw.

**Second correction, after a 6-minute instrumented run of the same film
(owner: "it is fast at first and gets slow later - debug that").** The control
was 12 Mbit/s, so it never tested the thing that actually differs: bitrate. The
long run shows two regimes and one fatal fault:

| t (s) | video fed | dropped/s | transport | feed lead |
|---|---|---|---|---|
| 1 | 123/s burst | 15.0 | 612 Mbit/s burst | 0.25 s |
| 6-17 | 14-19/s | 7.6-10.9 | 56-75 Mbit/s | 0.29-0.42 s |
| 23-55 | 17-20/s | 9.5-10.6 | 66-80 Mbit/s | 0.04-0.42 s |
| 61-77 | 13-21/s | 7.2-11.9 | 50-77 Mbit/s | 0.0-0.25 s |
| 83 | 7/s | 3.9 | 25 Mbit/s | - |
| after | 0 | 0 | 0 | attempt **failed** |

1. **Starvation, not DV decode.** The film needs 90.9 Mbit/s average; delivery
   sits at 50-80 Mbit/s and the feed rate falls to 14-20 packets/s against
   23.976 fps. The feed lead never exceeds ~0.4 s: there is no cushion at all, so
   every high-bitrate passage starves the decoder and drops frames. That is also
   why it is smooth "at first" (whatever the bitrate is early in the film or in
   the first seconds after a fill) and then never recovers: with no buffer there
   is nothing to catch up on.
2. **A delayed range request is fatal.** The attempt ended with
   `media I/O failed: read failed: av_read_frame failed: HTTP 400 for range
   11149925558-11152022709` after 359 windows / 11.1 GB. One refused range kills
   the whole attempt; there is no bounded retry and no distinction between a
   transient refusal (408/425/429/5xx, truncated body) and a terminal one
   (400/403/404 on the first window).

So the earlier "it is DV profile 7" reading was not isolated: the control had no
comparable bitrate. DV P7 may still be a problem, but nothing measured so far
proves it, and the owner's objection was correct.

**Third measurement, and the decisive one (local origin, no CDN).** The old
fixture server re-read and re-hashed the whole file per range request, so it
itself capped delivery at 24 Mbit/s. `tools/range_server.py` now streams the
requested interval from a file handle, hashes each file once, keeps the
connection alive and serves on threads; `/stats` counts requests, bytes and
connections. Local check: 20 x 2 MiB windows in 0.28 s = **1182 Mbit/s**.

Re-ran the 4K HDR10 control with the fixed server, and a new 16 s
3840x2160 10-bit HDR10 clip encoded at ~95 Mbit/s
(`tests/fixtures/u4k95m.mkv`, generated the same way as the 12 Mbit/s one):

| Measurement | Value |
|---|---|
| fixture served | 99 range requests, 204 MB, **2 connections** (handle reuse works) |
| transport | 127 Mbit/s sustained |
| video fed | 26.4 packets/s (film is 24 fps) |
| dropped frames | **0** |
| feed lead | up to 1.58 s |
| playback | ran to the end of the clip, no stutter |

So this TV decodes, feeds and presents 4K 10-bit HDR10 at remux-class bitrate
with zero drops **when delivery exceeds the stream's rate**. The stutter is a
delivery-vs-demand problem with no cushion, which is exactly why it looks smooth
while delivery is ahead and permanently rough once it is behind.

Still open: DV Profile 7 at remux bitrate is *not* isolated by these runs (the
HDR10 control now matches bitrate, but not the DV payload), and the owner's CDN
single-connection rate (50-90 Mbit/s) is below this release's 90.9 Mbit/s
average, so a second validated connection is the next thing to measure.

**Fourth measurement: network ruled out, DV ruled innocent, and the real
constraint measured.** The owner's own release, first 120 s extracted with
`-c copy` (video bytes untouched, chapters dropped) and served over LAN:

| Measurement | Value |
|---|---|
| video fed | 21-26 packets/s (23.976 fps) |
| dropped frames | **0** over 75 s |
| feed lead | 1.58-1.75 s (a real cushion) |
| transport | 89-150 Mbit/s over LAN |
| hold | none; position advanced ~1.0x |

Dolby Vision Profile 7 with its enhancement layer decodes and presents at frame
rate with zero drops when delivery keeps up. The earlier "DV breaks decode"
reading is dead. The stutter is delivery.

Then, from the owner's own desktop (the TV's network path), the same CDN link
downloaded in parallel:

| Connections | Throughput |
|---|---|
| 1 | **70 Mbit/s** |
| 2 | **194 Mbit/s** |
| 4 | 162 Mbit/s |

The release needs 90.9 Mbit/s average. One connection cannot sustain it; **two
can, with margin**, and four adds nothing. That is the whole defect, and it is
now a measured number rather than an inference.

Consequence: implement two validated range streams on the same pinned
representation (Astra #04C), keep the cushion/buffering hold as the honest
fallback when even that is not enough, and keep the retry policy for transient
refusals. Single-reader for sources whose continuity cannot be validated.

DV P7 policy (Astra ruled (c): refuse with a named reason by default, convert
only on explicit opt-in, never silently) is now lower priority than delivery,
because DV P7 itself plays correctly when the bytes arrive:
(a) convert P7 -> 8.1 on the fed stream (EL dropped, RPU rewritten), with a
    visible notice and diagnostics evidence; or
(b) refuse the P7 release with a named reason and offer another version.
Until that ruling, the transport work stays justified on its own numbers
(6.8 -> 84 Mbit/s) but is *not* the answer to this stutter.
