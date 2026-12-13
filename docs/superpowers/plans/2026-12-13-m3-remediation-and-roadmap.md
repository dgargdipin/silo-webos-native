# M3 remediation + end-to-end roadmap (2026-12-13)

Authority: `docs/superpowers/specs/2026-12-13-revised-product-direction.md`
(Apple-TV-like Silo, direct play, Kodi-grade playback; no quality demotion,
no silent fallback, honest observability). Owner is offline; decisions are
made here, recorded, and reviewed by Astra.

Astra review of `aab8d68..ef22e1a`: **DO NOT MERGE**, 17 findings.
Wave A (shared `player::PlaybackCore`) already landed as `9fe3ee0` and
addresses findings 1, 2, 4 (video), 5, 7, 8 (partly), 9 (partly), 10.

## Remaining findings -> tasks

| # | Finding | Task | Owner lane |
|---|---------|------|-----------|
| 3 | Unsupported audio declared absent then fed; demux selection leaks across opens | T1 (route refusal + demux reset done in Wave A; needs fixtures/regression tests) | player |
| 4 | Bitstream/audio-option preparation shared with M1 | done in Wave A (converter + audioOptJson + Annex-B required) | player |
| 6 | Debug-server callbacks mutate frame-owned UI; `sessionPlaying` data race | T2 command queue + atomic state | platform |
| 8 | Permanent stalls, paused feed, read errors | Wave A timeouts; add regression tests (T3) | player |
| 9 | Resume/seek publish unobserved positions | Wave A request/observe split; add post-seek landing evidence test (T3) | player |
| 10 | DV/HDR routing | Wave A classify + load DolbyHdrInfo; P7 FEL/P5 device verification deferred to M6 | player/device |
| 11 | Device video plane: windowId + transparent present | T4 | platform |
| 12 | `/state`, transport refusal, teardown honesty | T5 session-aware snapshot + stats | platform |
| 13 | Blocking network on the frame thread | T6 background open/read with cancellation + generation checks | player |
| 14 | Persistence can destroy state and lie | T7 atomic writes, error classes, private state dir | storage |
| 15 | Library resume validation/retirement | T7 (schema+range validation, markWatched on natural end) | storage |
| 16 | Sources navigation opens wrong item; no scrolling | T8 single authoritative selection, scroll window, pending-open cancel | ui |
| 17 | URLs leak credentials into logs/UI/state | T9 redaction helper used everywhere | platform |

## Lanes (disjoint file ownership; one writer per lane)

- **player** (`src/player/playback_core.*`, `src/media/player_session.*`)
- **platform** (`src/platform/shell_runtime.*`, `debug_server.*`, `surface.*`, `src/main.cpp`)
- **storage** (`src/media/library_store.*`, `src/media/sources_model.*`)
- **ui** (`src/ui/sources_screen.*`, `src/ui/layout.cpp` if scrolling needs it)

`src/main.cpp` is owned by **platform** only. Other lanes must not edit it;
they expose APIs and platform wires them.

## Milestones after M3 closure

- **M3 standalone player** (critical path): add source by remote (typed
  URL), play/pause/seek, audio + subtitle choice, OSD, stop, resume,
  natural-end retirement. No local library UI required to close M3.
- **M4 Ether + direct links** (owner ruling 2026-12-13): the owner plays
  from Ether or from plain HTTP/HTTPS links (e.g. TorBox), so M4 is the
  Ether catalog over its `apiv2` plus exact `original_http` resolution,
  with direct URLs as a first-class source. SMB, USB, DLNA, NFS, WebDAV are
  explicitly out of scope; do not build them.
- **M5 playback depth**: chapters (owner request: Kodi-style chapter list, jump
  next/previous, HUD chapter name - see spec §2.9), sidecar/embedded subtitles,
  audio switching, DV/HDR qualification matrix.
- **M6 playback depth**: audio track switching, embedded+sidecar subtitles,
  HDR/DV mode verification matrix on the TV, chapters.
- **M7 hardening**: soak tests, error taxonomy UI, OpenWiki + docs refresh,
  packaging/QA script for the full matrix.

Each milestone ends with: host suite + ASan/UBSan/LSan + valgrind + ARM
cross build green, TV batch evidence recorded, then an Astra review.

## Verification gates (every task)

1. `tools/host-build.sh` -> 100% tests passed.
2. `tools/run-leak-gate.sh` -> LEAK GATE PASS.
3. ARM cross build -> rc=0.
4. Device batch (`tools/tv_run.py`, `tools/tv_assert_shell.py`) when the
   change is device-visible.

## Ledger

Progress and rulings are recorded in `progress.md` (repo) with one line per
wave; task detail lives in the commit message.

## Fleet execution policy (host-limited)

The build host is 2 cores / 4 GiB with a single Docker image. A 12-lane
fan-out saturated it and the machine hung, so the fleet runs in batches:

- at most **3 concurrent implementer lanes**, each in its own worktree;
- `tools/host-build.sh` takes an exclusive `flock` and the container is
  capped at 2 CPUs / 2 GiB, so builds serialize instead of thrashing;
- the coordinator merges each finished lane (host + cross gate per merge)
  and only then starts the next lane of the batch;
- disk hygiene after every batch: remove merged worktrees and prune
  Docker build cache; stale images/volumes are pruned when the disk
  passes 75% usage.

Batch order for wave 1: (Q1, H, X1) -> (R, B, T1) -> (I1, N, A) ->
(V1, U, O).
