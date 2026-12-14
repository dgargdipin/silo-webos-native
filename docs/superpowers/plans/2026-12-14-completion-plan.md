# Completion plan - 2026-12-14

Owner ruling: **no timed Astra reviews** (they cost money). Reviews are deliberate
events now; Astra does **one final in-depth review at the end**. This plan is the
route from today's device-verified state to a shippable application, built from
Astra's standing rulings:

- `2026-12-14-astra-night-plan.md` (six waves, lane discipline, device batches)
- `2026-12-14-astra-midnight-review.md` (rehearsal, persistence, FIFO ownership)
- `2026-12-14-astra-periodic-review-02.md` (P0.1-P0.8, P1.1-P1.7, P2, architecture,
  performance)
- `2026-12-14-astra-device-ruling-audio-subtitles.md` (reload-based audio switching,
  subtitle fonts, render evidence)
- `2026-12-14-astra-observability-ruling.md` (flight recorder)

Product scope is `docs/superpowers/specs/2026-12-14-product-direction-part2.md`.

## Definition of done

A viewer can, with the remote alone, on the TV:

1. add an Ether or plain HTTP(S) link, browse Home rails, open a Detail screen,
   pick a version, and play it at original quality;
2. search the catalog and their links with the on-screen keyboard and with the
   platform keyboard;
3. pause, seek, resume across app restarts, jump chapters, pick audio and subtitle
   tracks, see styled ASS subtitles, and see all of it drawn in real type;
4. report any problem and have it traced from the recorder without a rebuild;
5. and the app holds 60 fps with no steady-state allocation, measured on the TV.

## Milestones

| # | Milestone | Ends when | Device gate |
|---|---|---|---|
| A | **Observability spine** (in flight) | recorder + `/diagnostics` + `/events` + lifecycle/command events + cost counters; producers never format | read events for a scripted run; diagnostics frame cost within budget |
| B | **Subtitles to pixels** | P1.4 contracts fixed: failed selection keeps the working track, no cue data race, seek/Off withdraw synchronously, bitmap scale applies to extent+pixels, texture identity per attempt, `visible` only after a successful GL draw, font path wired | an ASS cue visible with the expected words on the TV; clears on seek and Off |
| C | **Playback robustness** | P0.5 async teardown (Back never blocks the frame loop), P1.2 long audio tail + lane fairness, P1.3 generation-specific decoder setup, P0.3 switch request identity and async-failure recovery | Back stays responsive under a stalled link; long tail drains to natural end |
| D | **Navigation and chapters** | M2 shell removed from navigation, P1.1 chapter completeness (`chapterName`, next + remaining, remote wording, `requestedChapter` evidence, menu focus/allocation), honest command results (P0.7 items that touch UI) | chapter next/prev/name/remaining on the HUD; Back never traps |
| E | **Browsing** | Home rails (Continue Watching, Recently Added, Top 10 when the catalog ranks), Detail with versions/chapters/probe summary, version picker, search (D-pad + platform keyboard), Ether catalog service with quarantine intact | browse -> detail -> version -> play, and search, on the TV |
| F | **Performance** | `frame_metrics`; no per-frame JSON on the frame thread; reused overlay/focus buffers; incremental glyph upload; subtitle buffer reuse; measured budget | four-mode measurement on the TV (recorder off/on, HUD hidden/visible, menus, subtitles) |
| G | **Honesty, persistence, privacy** | P0.6 capability separation (transport/display/diagnostic/storage), P0.7 remaining state/command honesty, P1.5 resume and source recovery, P2 cleanups | resume across restart, expired link offers recovery, editor snapshot stays clean |
| H | **Qualification** | Astra's batch A-D sequence green; adversarial QA ledger reconciled; one final in-depth Astra review; IPK packaging with notices | full batch A-D on the TV, then Astra's review |

Order is deliberate: A and B first because they make every later bug visible and
subtitle rendering is an owner-visible feature that is nearly done; C and D next
because they are stability and correctness of what already exists; G before F
because a blocking teardown or a frame-thread filesystem call can hide every
paint optimisation; F before E because browsing multiplies frame work; H last.

## Lane discipline (unchanged, and it matters)

- Max two lanes at a time on 2 cores; builds are flock-serialised.
- One writer per file per wave; a lane that needs another's file reports it.
- Every lane: explicit `git add` paths only, host suite green (twice for
  timing-sensitive work), no device access, report commit + file:line + test names.
- After each lane merges: `tools/host-build.sh`, ARM cross build, then a device
  batch when the TV is reachable.

## Device truth rules

- No claim without an observation from this device; unknown stays null.
- `tools/device_probe.py` must be able to FAIL: negative controls are required
  before any positive verdict is accepted (Astra P0.8 - the probe passed a frozen
  player and ineffective input; fixing the probe is part of milestone A).
- Audio audibility, A/V sync, panel DV/HDR mode and receiver passthrough are
  owner-observed, never inferred from accepted packets.

## Out of scope (explicitly)

Transcoding or quality ladders, automatic replacement releases, protocol
fallback, SMB/DLNA/NFS/WebDAV/USB, a second playback engine, a separate Ether
player, software video decode, a second subtitle clock, an SSH/WebSocket server
on the TV, SSE, and automatic failure screenshots (Astra rejected: frame-thread
readback + PNG, and the capture does not contain the video plane).

## Costs and cadence

- No timed Astra reviews. `tools/astra-review-loop.sh` is off by default.
- `tools/astra-consult.sh` is the single entry point (Astra via pi, OpenAI
  provider, `gpt-6.3-astra`, high reasoning, full repo read access).
- Consultation budget: one mid-project ruling request if a firmware fact blocks
  a milestone, then the single final in-depth review at H.
