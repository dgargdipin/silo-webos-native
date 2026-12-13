# Silo Native — Revised product and engineering direction

**Recommendation: Adopt a playback-first product strategy. Finish M2, then build a genuinely usable standalone media player before investing heavily in catalog screens or Ether integration.**

The new goal changes the product architecture and milestone order substantially. It does **not** invalidate the native C++ foundation, recovery work, rendering architecture or test infrastructure.

The existing web application becomes a reference implementation and a source of useful product lessons. It ceases to define completion.

---

## 1. Goal model and product acceptance

### Revised vision

> Silo is a premium, remote-first media application for webOS that makes discovering and watching personal media effortless, while playing original-quality files directly with the flexibility and format support expected of a serious media player.

Three product pillars, in priority order:

1. **Playback fidelity and reliability.** Preserve the source wherever the hardware permits.
2. **Effortless viewing.** Simple navigation, immediate playback, predictable controls and beautiful presentation.
3. **Source independence.** Local media, network libraries and Ether share one playback experience.

### 1.1 Apple TV-like experience

Translate the aspiration into observable requirements. Apple's [focus and selection guidance](https://developer.apple.com/design/human-interface-guidelines/focus-and-selection/) is a useful design reference.

| Area | Acceptance requirement |
|---|---|
| Navigation | Every normal workflow is achievable with D-pad, OK and Back. |
| Focus | Exactly one visible focus target, predictable movement, no traps or unsolicited jumps. |
| Restoration | Returning from playback, Detail or a menu restores the originating item and scroll position. |
| Home | Immediately presents useful content, with an appropriate empty state when no sources exist. |
| Playback entry | Continue Watching resumes in one activation. A playable file starts in one activation. |
| Hero | Follows settled focus without flickering during rapid navigation. |
| Library | Posters, landscape cards, collections, folders and watched progress are first-class. |
| Polish | Smooth 60 fps target, legible typography, consistent spacing, graceful artwork loading. |
| Remote | Long-press shortcuts accelerate workflows. Essential actions remain discoverable without them. |
| Recovery | Loading, unavailable, offline and failed states each offer a useful next action. |

Retain the 120 ms focus transition and 150 ms hero dwell as initial design parameters. Tune them against the physical panel.

### 1.2 Kodi-like playback capabilities

Treat Kodi as the capability and reliability benchmark. Avoid inheriting its entire product scope, settings complexity or add-on ecosystem.

| Capability | Product target |
|---|---|
| Containers | MKV, MP4/MOV, MPEG-TS/M2TS and WebM first. AVI and additional formats through qualification. |
| Video | H.264, HEVC Main/Main10, VP9, AV1, VP8 where supported. |
| HDR | SDR, HDR10, HLG and native Dolby Vision by qualified profile and source layout. |
| Dolby Vision | Preserve available metadata and enhancement layers. Distinguish P5, P7 MEL/FEL, P8.1, P8.4 and P10. |
| Audio | AAC, AC3, EAC3, DTS family, TrueHD, Opus, MP3 and FLAC, with explicit routing capabilities. |
| Passthrough | Prefer original audio when supported by the complete TV/output-device chain. |
| Audio fallback | Local conversion to a supported format when permitted, with truthful reporting. |
| Subtitles | Embedded and external SRT, ASS, SSA, WebVTT, PGS and VobSub. Preserve styling and positioning. |
| Controls | Seek, scrub, chapter navigation, resume, playback speed where supported, audio/subtitle selection and delay adjustment. |
| Track switching | No playback restart for supported audio and subtitle switches. |
| Sources | Accessible local files, network URLs, network shares and Ether-resolved originals. |
| Reliability | Recover from network interruption, unavailable media, malformed files and unsupported tracks without crashing. |

**These are qualification targets, not claims about current hardware support.** In particular, successful Starfish submission does not establish receiver passthrough, correct audible output, Dolby Vision mode or FEL reconstruction.

### 1.3 Replace the parity checklist

Create a **Product Acceptance Matrix** with five sections:

- Experience and navigation
- Media sources and library
- Playback and fidelity
- Reliability and performance
- Ether integration

Each row should record priority, milestone, test fixture, expected result, device evidence and disposition.

Use these statuses:

`Unimplemented → Host verified → TV verified → Owner accepted`

Allow explicit `Unsupported` and `Deferred` dispositions with reasons.

**Completion means the agreed product requirements are satisfied.** Matching every historical web-app feature is no longer a release gate.

---

## 2. Direct play — definition and architecture

### 2.1 Define direct play precisely

**Direct play means Silo consumes the original media source and performs playback locally, without requiring a server-side media conversion.**

Separate source delivery from playback processing in diagnostics.

| Playback route | Classification |
|---|---|
| Original file, native video and original audio | Direct Play |
| Original file, native video, local audio conversion | Direct Video + Audio Conversion |
| Server changes container without re-encoding | Server Remux |
| Server re-encodes any elementary stream | Server Transcode |
| Unsupported source or format | Unavailable, with reason |

Client-side demuxing, required bitstream framing, subtitle rendering and hardware decoding are normal direct-play operations.

Never silently discard a video enhancement layer, reduce resolution, convert lossless audio or substitute a different version to manufacture a successful result.

### 2.2 Source priorities

| Source | Priority | Decision |
|---|---|---|
| App-accessible local files | P0 | Implement immediately. |
| HTTP/HTTPS media URLs | P0 | Primary independent network playback path. |
| Ether `original_http` | P0 | Resolve into the same playback path. |
| USB storage | Out of scope (owner confirmed) | - |
| SMB2/SMB3 | Out of scope (owner ruling 2026-12-13) | Not needed: the owner plays from Ether or direct HTTP/HTTPS links. Keep the source interface open but build nothing for SMB. |
| DLNA/UPnP | Out of scope | - |
| NFS/WebDAV | Out of scope | - |
| FTP, optical-disc menus, add-ons | Later | Outside initial release scope. |

**Important webOS constraint:** USB access cannot be assumed. LG's developer forum describes [USB access restrictions](https://forum.webostv.developer.lge.com/t/whether-the-usb-host-function-is-supported/28132), and there is a [Kodi-specific report of USB mounts being inaccessible inside its webOS application environment](https://github.com/webosbrew/apps-repo/issues/143). Neither establishes the exact permissions of this native IPK on the owner's firmware.

Test directory enumeration, open, read and seek from the installed Silo process. If blocked, record the limitation and continue network playback. Do not make rooting, privileged mounts or filesystem modifications prerequisites.

### 2.3 Architecture

Introduce a source abstraction above the existing demuxer.

```text
                    Silo UI
                       │
           Library / Browse / Search
                       │
                MediaItem / Version
                       │
                 SourceResolver
          ┌────────────┼─────────────┐
       Local         Network         Ether
       Files       HTTP / SMB       apiv2
          └────────────┼─────────────┘
                       │
                PlaybackRequest
                       │
                 PlayerSession
                       │
              FFmpeg Demuxer / AVIO
                       │
           Stream selection and routing
                       │
             Starfish + libass overlay
```

Introduce the following responsibilities incrementally:

| Component | Responsibility |
|---|---|
| `MediaSource` | Source identity, type, availability and configuration. |
| `MediaItem` | Stable identity, title, artwork, metadata, versions and progress. |
| `SourceResolver` | Resolve an item into an accessible playback resource. |
| `PlaybackRequest` | Resource, resume position, stream preferences and playback policy. |
| `PlayerSession` | Open, play, pause, seek, switch, stop and publish immutable state. |
| `LibraryStore` | Local metadata, source records, watched state and resume history. |

Keep `Demuxer::open()` and `Demuxer::openUrl()`. Introduce a generalized seekable byte-source interface when SMB requires it. Avoid rewriting the FFmpeg integration prematurely.

Use SQLite for persistent library state once the first playback flow is working. Start with file-derived metadata, embedded tags, local artwork and sidecars. Add richer metadata enrichment later.

**Ether becomes an optional source and service provider.** It can supply discovery, authentication, metadata, versions, original URLs and synchronized progress. A missing Ether account must never prevent independent playback.

### 2.4 Immediate technical blocker

I inspected the current `src/player/range_avio.cpp`.

The existing implementation downloads the entire response into memory when a server ignores Range and returns HTTP 200. It also collects response bytes before validating the result.

That is unacceptable for production-sized movies on this TV. HTTP servers are permitted to ignore Range requests under [RFC 9110](https://www.rfc-editor.org/rfc/rfc9110.html#section-14.2).

Before exposing arbitrary URLs:

- Bound response memory during transfer.
- Validate `206` and `Content-Range` against the requested offset.
- Reject unsupported non-range sources initially, or implement bounded sequential playback.
- Support cancellation, timeouts and interruption.
- Restrict initial and redirected URLs to supported protocols.
- Redact credentials and signed URLs from logs and snapshots.

Keep whole-file fixture hashing confined to qualification runs. Normal playback must never require reading an entire movie before starting.

---

## 3. Revised milestones

**Recommendation: Move the usable player and direct-source experience ahead of full Home and Ether work.**

| Milestone | Scope | Exit criteria |
|---|---|---|
| **M1 — Playback foundation** | Existing recovery baseline, media qualification | Signed-off implementation retained. Outstanding hardware routes individually qualified or explicitly dispositioned. |
| **M2 — Native shell** | Existing layout, focus, rendering, debug API, goldens, OpenWiki | Host gates green, real remote verified, panel rendering accepted, capture and overlay regressions excluded. |
| **M3 — Standalone direct player** | Source abstraction, file/URL opening, minimal Sources screen, player session, basic HUD and resume | Cold-launch without Ether, select media, play, pause, seek, switch tracks, stop, resume and return to the originating item on TV. |
| **M4 — Library and premium experience** | Persistent library, SMB browsing, metadata, artwork, Home, Detail, Series, Search | Complete remote-driven browse → discover → watch → resume workflow across real sources. |
| **M5 — Ether and unified discovery** | Optional Setup/sign-in, catalog, Versions, lists, progress sync, identity handling | Ether and independent sources coexist. Ether failure leaves independent playback usable. |
| **M6 — Playback depth and customization** | Advanced subtitle/audio controls, chapters, playback preferences, additional protocols, expanded qualification | Agreed media matrix and advanced controls verified on hardware. |
| **M7 — Hardening and cutover** | Performance, soak, lifecycle, accessibility, error recovery, final visual polish | Acceptance matrix reconciled, owner accepts daily-driver replacement. |

M1 hardware qualification continues alongside M2–M6. Do not postpone core playback correctness until M6.

### Screen placement

| Screen | New milestone |
|---|---|
| Sources / Open Media | M3 |
| Minimal Home with recent playback | M3 |
| Player HUD and essential menus | M3 |
| Premium Home | M4 |
| Detail / Series | M4 |
| Library / Browse | M4 |
| Search | M4, extended in M5 |
| Versions | M4 for local variants, M5 for Ether integration |
| Setup | M3 for sources, M5 for Ether account |
| Settings / Diagnostics | Essential controls in M3, expanded throughout |

**Tonight:** Complete M2, exercise available hardware gates, then establish M3's first playable vertical slice.

**Explicitly later:** Full catalog replication, elaborate hero artwork, metadata scraping, DLNA, comprehensive settings and the complete Ether mock server.

---

## 4. UI direction

**Adopt a simpler, content-first native design.** Keep Silo's identity and proven interaction rules. Treat the web layout as design research.

### 4.1 Top-level navigation

```text
     Home       Library       Search       Sources       Settings
```

Five destinations maximum initially. No permanent sidebar, nested navigation drawer or mandatory sign-in.

### 4.2 Home structure

```text
┌─────────────────────────────────────────────────────────────┐
│  SILO      Home     Library     Search     Sources      ⚙   │
│                                                             │
│                         HERO ARTWORK                        │
│    Title                                                    │
│    Year · Duration · Rating                                 │
│    Short description                                        │
│    ▶ Resume        Details                                  │
│                                                             │
│  Continue Watching                                          │
│  [─────────] [─────────] [─────────] [─────────]             │
│                                                             │
│  Recently Added                                             │
│  [────] [────] [────] [────] [────] [────]                   │
│                                                             │
│  Movies                                                     │
│  [────] [────] [────] [────] [────] [────]                   │
│                                                             │
│  Series                                                     │
│  [────] [────] [────] [────] [────] [────]                   │
└─────────────────────────────────────────────────────────────┘
```

Recommended behavior:

- Land on the first usable Continue Watching item, otherwise the first useful content row.
- Up reaches hero actions and then navigation.
- Left/right traverse a row. Up/down preserve horizontal context where possible.
- Hero updates after 150 ms of settled focus.
- Continue Watching OK resumes. Long OK opens Detail.
- Ordinary catalog cards open Detail. File-browser items play directly.
- Back dismisses overlays first, then restores the previous screen and position.
- Hide empty rails. Provide a clear **Add Source** action on an empty installation.
- Never interrupt navigation for artwork, metadata or network responses.

### 4.3 Player presentation

Minimal chrome over the video plane:

- Title and current episode information.
- Timeline with elapsed and remaining duration.
- Play/pause, seek and chapter actions.
- Audio, subtitles and playback settings.
- Optional technical information showing the actual playback route.

Keep diagnostic information out of the default viewing experience.

### 4.4 Changes to M2 and M3

**M2:** Keep its scope. The three-button shell and Home layout fixture remain infrastructure tests. Do not redesign them into production Home.

**M3:** Add reusable production primitives:

- Text shaping and scalable typography.
- Image loading and bounded texture caching.
- Focusable cards, lists and buttons.
- Scrollable and virtualized collections.
- Modal menus and focus restoration.
- Route stack and player overlay.
- Remote-first text entry.

Build these as required by the Sources and player workflows. Avoid a large speculative widget framework.

---

## 5. Preserve, rewrite and retire

### Preserve as authoritative

| Existing asset | Decision |
|---|---|
| Signed-off recovery branch | Preserve as playback baseline. |
| `src/player/` | Retain demux, queues, scheduler, routing, pipeline adapter, subtitle decoder and conversion work. |
| `src/ui/` foundations | Retain layout, stable IDs, focus graph, easing and shared paint model. |
| `src/platform/` | Retain Wayland, EGL, debug transport, frame ownership and screenshot architecture. |
| M0 toolchain plan and README | Retain reproducible build and deployment instructions. |
| M2 implementation plan | Continue Tasks 5–9 with updated product references. |
| Media fixtures and regression tests | Preserve, including negative cases and recovery regressions. |
| Debug API and player schema v1 | Preserve compatibility and authentication constraints. |
| Leak, sanitizer and golden gates | Preserve without weakening. |
| `progress.md` and audits | Preserve as historical evidence. |

### Rewrite or supersede

| Document | Required change |
|---|---|
| `docs/superpowers/specs/2026-12-11-native-cpp-port-design.md` | Supersede product goals, Ether dependency, parity requirements and milestone sequence. Retain applicable technical decisions. |
| `docs/team-native-m0/parity-checklist.md` | Supersede with the Product Acceptance Matrix and a mapping of old requirements to new dispositions. |
| M1 media matrix closeout plan | Reconcile with the later native-first fidelity decisions and signed-off recovery baseline. |
| `2026-12-13-morning-handoff.md` | Mark historical. Its recovery verdict is stale relative to `progress.md` Phase 23 FINAL. |
| OpenWiki | Initialize against the revised vision and architecture. |

### Stop immediately

- Treating web-app screenshots as production visual specifications.
- Treating exact web dimensions, nine version slots, search chips or existing setup flows as mandatory.
- Building a mandatory Ether sign-in journey.
- Reproducing web-era playback workarounds.
- Expanding `src/main.cpp` with more independent spike modes as the production player architecture.
- Pursuing speculative codec conversions before demonstrating a concrete hardware incompatibility.
- Spending significant effort on catalog mocks before standalone playback works.

Preserve useful web behavior such as resume correctness, version identity, truthful watched state, focus protection, account isolation and meaningful playback errors.

---

## 6. Ordered implementation plan for the next three sessions

### Session 1 — Close the shell and exploit TV availability

**Objective: Establish a trustworthy rendering and device baseline.**

1. Record the revised product direction and milestone map.
2. Finish M2 Task 5.
   - Shared bitmap labels and button shadows.
   - Apply animation poses to outgoing and incoming focus targets.
   - GLES rectangle batching.
   - Sample once per frame, render, service capture, present and publish.
3. Complete software goldens and deliberate mismatch tests.
4. Attempt Mesa within the existing two-hour cap.
5. Complete OpenWiki and the scripted QA rehearsal.
6. Cross-build, install and exercise the real TV remote.
7. Replay the known-good playback and subtitle controls.
8. Probe USB visibility and read permissions from inside the installed application.
9. Run outstanding M1 TV qualification cases while the device is available.

**Gate**

- Full host, sanitizer, Valgrind and ARM gates green.
- Physical remote navigation matches debug input.
- No stale OK activation after focus loss.
- Correct labels, focus animation, screenshot timing and subtitle overlay.
- USB capability recorded with actual evidence.
- M1 audio, HDR/DV and outstanding media verdicts recorded separately.

**Current-tree observation:** At `ac06a07`, shell paint now exists, but `headless_shell.cpp` still services capture before stepping the runtime, and `shell_paint.cpp` applies the animated pose only to the currently focused button. Address both before freezing goldens.

### Session 2 — Establish the standalone playback architecture

**Objective: Eliminate the dependency on spike configuration files for normal playback.**

1. Harden `RangeAvio` against unbounded downloads and malformed responses.
2. Introduce `MediaSource`, `MediaItem`, `PlaybackRequest` and `SourceResolver`.
3. Extract the existing playback orchestration into `PlayerSession` incrementally.
4. Preserve spike mode as a qualification adapter over the shared player.
5. Add a minimal Sources screen with accessible files and HTTP/HTTPS URLs.
6. Implement open, play, pause, seek, stop, cancellation and clean return.
7. Use `tools/range_server.py` and synthetic fixtures for network integration tests.

**Gate**

- Launch with no Ether configuration.
- Open a real local fixture and a range-backed network movie through the UI.
- Perform forward and backward seeks.
- Abort a pending network open without blocking navigation.
- Reject an oversized non-range response without excessive memory consumption.
- Stop and reopen multiple times with clean teardown.
- Existing recovery and media tests remain green.

### Session 3 — Deliver the first usable Silo experience

**Objective: Watch something through the application from start to finish.**

1. Add minimal persistent source and playback history.
2. Build Home with Continue Watching, Recently Played and Add Source.
3. Add a production player overlay with timeline and remote controls.
4. Add audio and subtitle selection with truthful selected markers.
5. Implement resume, restart, watched completion and cancellation.
6. Restore focus and scroll position after playback.
7. Exercise network loss, source disappearance and unsupported media.
8. Prototype SMB browsing if the preceding gates are green.

**Gate**

Run this entire sequence on the physical TV:

```text
Cold launch
  → Open source
  → Select movie
  → Play original media
  → Seek forward
  → Switch audio
  → Enable subtitles
  → Stop
  → Return to Home
  → Relaunch application
  → Resume from Continue Watching
  → Finish playback
```

Require correct audio/video behavior, subtitle placement, stable memory, accurate persisted progress and no unexpected session restart. Verify the panel independently of GLES screenshots.

---

## Final ruling

**The next meaningful product milestone is a beautiful, reliable standalone player that can play the owner's actual media without Ether.**

Once that works, build the library and discovery experience around it. Integrate Ether into that experience as an additional source of value.

The previous owner checkpoint remains in force. Continue autonomous, reversible implementation and qualification. Reserve irreversible fidelity compromises, acceptance waivers, material product-default changes and final cutover for the owner.

This memo proposes the revised scope and sequence. Hardware-dependent capabilities remain subject to qualification. No repository files were changed.

### 2.9 Chapters (owner request 2026-12-13)

Chapters are a required Kodi-parity feature, not a nice-to-have. The TV must:

- read the container's chapter list (name + start, `player::loadChapters()` already
  parses it) and keep it with the playback attempt's inventory;
- show the current chapter and its name in the playback HUD, and the remaining
  time to the next chapter;
- let the viewer jump to the next/previous chapter with a dedicated remote
  action and pick any chapter from a chapter list overlay with names and
  timestamps;
- seek to the exact chapter start through the ordinary seek path (no separate
  player, no restart), and stay honest about the landing: if the demuxer lands
  on an earlier keyframe, report the observed position, not the requested one;
- handle files with no chapters (feature simply absent, never a fake chapter),
  chapters beyond the duration (clamped), duplicate/zero-length chapters
  (deduplicated), and unknown chapter names (show the timestamp instead).

### 2.10 Customisation, Apple-TV design language and smoothness (owner note 2026-12-13)

The application will change heavily during the initial development cycle, so the
look must be **data, not code**. It must look and feel like the Apple TV
experience (and the owner's "Apple Silo" reference): calm, dark, large
typography, one clearly lifted focus, generous spacing, short and precise
motion.

Rules:

- **Theme tokens in one place.** Colours, type scale, spacing, radii, focus
  scale/lift, animation durations and easing live in a single token set
  (eventually loadable from a theme file), never inline in screens. Changing
  the look must not require touching screen code. A screen may only use tokens.
- **Layout is a 1920x1080 grid with a fixed safe area** (88 px side margins as
  already used). Cards/rails/hero come from the token grid; no magic numbers per
  screen.
- **Motion:** focus lift/scale ~120 ms ease-out (existing), hero settle ~150 ms,
  overlay enter/leave <= 200 ms; motion is transform/opacity only (scale, lift,
  shadow), never a layout recomputation per frame. No bounce, no long
  transitions, nothing that delays input.
- **Smoothness budgets on the 2-core TV:** one frame <= 16.6 ms at 1080p60;
  zero heap allocation in the focus/paint hot path; text is uploaded once per
  string change (glyph atlas), artwork decoded off the frame thread and uploaded
  with a bounded per-frame budget; no synchronous I/O or JSON serialisation on
  the frame thread; command/state publication sampled at a bounded cadence.
- **Perceived smoothness:** input is handled before painting; a focus move never
  waits for data; lists are virtualised (bounded window); additions never move
  the focus.
- **Customisability is observable:** the theme tokens are published in the
  debug state so a QA run can assert a look change took effect without reading
  code.
