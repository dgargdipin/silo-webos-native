> **Product direction superseded 2026-12-13:** goals, parity requirements, Ether dependency and
> milestone sequence now follow [2026-12-13-revised-product-direction.md](2026-12-13-revised-product-direction.md).
> Technical decisions in this document remain authoritative unless the revision says otherwise.

# Native C++ Port — Design

Date: 2026-12-11. Status: draft for owner approval (Approach A picked 2026-12-11).
Supersedes: nothing. The webOS web app (`silo-webos-tv`, branch `feat/webos-tv`)
remains the daily driver until the parity gate in §9 passes.

## 1. Intent and why

The web app proved the product end-to-end but keeps hitting Chromium-on-webOS
walls that no amount of web code fixes:

- **Subtitles**: `<video>` text rendering drops placement, mangles ASS styling,
  and the Luna `selectTrack` text path never renders. We built an on-TV MKV
  extractor + ASS→WebVTT converter to work around it; fidelity ceiling remains.
- **Track switches restart playback** (server renegotiation), seeks are
  range-read round trips, and startup latency is TorBox-edge dependent.
- **Focus feel** is approximated in CSS; tvOS-class 60fps focus physics is not
  achievable reliably through DOM layout/paint.
- **Debuggability is CDP-by-luck**: excellent when the page is up, blind when
  the renderer dies (which our own subtitle polling once caused).

Kodi on webOS demonstrates the alternative on this exact hardware: a native
C++ application demuxing in-process (FFmpeg), rendering subtitles with libass,
hardware-decoding through LG's media pipeline. This project ports Silo to that
shape with full feature parity, plus a first-class debug API and a test rig
designed so regressions are caught by machines, not by watching TV.

## 2. Goals, non-goals, anti-goals

**Goals**
1. Feature parity with the web app (§8 checklist) in native C++20, one cutover.
2. Native playback superiority: no-restart audio/subtitle switches, instant
   seek, libass subtitle fidelity (placement/colors/italics/animation,
   SRT/ASS/WebVTT/SSA + image subs PGS/VobSub via overlay path).
3. Debug API (§5) covering everything CDP gives us today: element tree with
   rects/properties/focus, screenshot capture, synthetic input, app-state
   queries, log tail — usable headless and on-TV.
4. Test rig (§6) where unit/integration/sanitizer/headless-render suites gate
   every milestone; memory-leak-clean (LSan + valgrind) as a merge gate.
5. OpenWiki maintained from milestone M2 onward; PM/Lead/Dev/QA cycle (§7)
   runs every milestone.

**Non-goals**
- No Ether server changes (same `apiv2` contract; server work only if a
  parity blocker is proven, via normal cycles).
- No DRM/Widevine (TorBox-delivered files need none; same as today).
- No other platforms (no desktop/mobile builds), no app-store submission.
- No porting of web-app code per se — behavior/specs port, implementation is new.

**Anti-goals (failure even if it "works")**
- A native app that merely re-creates web-app limitations (restart-on-switch,
  bottom-only subs) — that's failure, not parity.
- Undebuggable on device: any milestone without debug-API verification paths
  is incomplete.
- Leak/UB debt: shipping with known sanitizer findings "to fix later".

## 3. Constraints

- Target: LG OLED48C46LA (webOS commercial; native triple `arm-webos-linux-gnueabi` 32-bit Cortex-A53 softfp — Lead-corrected 2026-12-12, see `docs/kodi-reference.md`), 1920×1080 UI (panel is
  4K; UI canvas 1080p as today), dev-mode IPK install via laptop ares CLI —
  same distribution path as the web app.
- **No native toolchain exists on the dev box today** (only JS ares CLI).
  M0 must establish: cross-compiler + sysroot (webOS OSE SDK or equivalent),
  bundled FFmpeg/libass cross-builds, and a hello-frame binary installed
  on-TV via dev mode. Kodi's webOS build recipes are the reference prior art.
  Owner-confirmed 2026-12-11: Kodi webOS runs perfectly on this TV, and an
  LG developer account is held (commercial SDK obtainable). Kodi's webOS
  implementation is the reference prior art throughout — consulted
  repeatedly, and reusable modular utility code may be taken from it
  (Kodi is GPL; any copied code carries GPL obligations for this repo).
  Remaining unknowns are still explicit M0/M1 spikes (sysroot contents,
  exact pipeline contract details), but both are de-risked by Kodi's
  proven operation on this hardware.
- LG media pipeline (`libplayerAPIs` family) is the only hardware decode path;
  demux is ours. Pipeline quirks are the top technical risk (§10).
- Development is agent-driven with owner gates: no milestone merges without
  (a) full test rig green, (b) Project Lead (Codex) review, (c) PM parity
  checklist update. Owner runs final on-TV eyeball at milestone gates.
- Solo-owner product; app updates ride dev-mode re-installs (same as today).
  Dev-mode expiry behavior is unchanged from the web app.

## 4. Approaches considered

- **A — Full native, single cutover (chosen).** C++ UI + player + debug API
  in a new repo (`silo-webos-native`). Internally milestone-sequenced
  (§9) for engineering risk, but no hybrid runtime and no dual UI maintenance:
  the web app is frozen as fallback until the parity gate, then replaced.
- **B — Hybrid (native core + web UI).** Rejected: compositing a native video
  plane under Chromium webview is unproven on commercial webOS; our Luna
  experiments showed native text cannot overlay the Chromium video surface.
  Highest uncertainty for partial payoff.
- **C — Phased replacement (screens swapped incrementally).** Rejected by
  owner in favor of A: two UIs to maintain and parity drift between them
  were judged worse than one clean cutover with milestone gates inside A.

**Owner-picked**: A. Remaining architecture choices below are my calls as
builder's brief, correctable at approval.

## 5. Architecture (calls, correctable)

**Stack**: C++20, CMake, cross-built for arm-webos-linux-gnueabi webOS (Lead-corrected 2026-12-12).
- *Windowing/render*: Wayland surface + EGL/GLES2 (Kodi-proven path). Custom
  retained-mode widget tree — deliberately DOM-shaped (elements, styles,
  focus chain) so the debug API (§5.1) and golden-rect tests mirror today's
  CDP workflow 1:1.
- *Text*: FreeType + HarfBuzz for shaping; bundled font stack matched to
  current web fonts (same families/weights as `styles.css`).
- *Media*: bundled FFmpeg (libavformat/libavcodec/libavutil) for demuxing
  and subtitle decode; elementary streams fed to LG media pipeline for
  hardware video/audio decode; libass for subtitle rendering to overlay
  textures (full ASS fidelity, placement included). HTTP range reads via
  libcurl in the demux AVIO layer; TorBox redirect URLs used as today.
  Server negotiation mirrors the web client in full (capabilities, start,
  replan, sequenced progress/stop — §8 parity); the demuxer consumes
  `original_http` directly and honors server remux/transcode decisions
  through the same plan flow. Subtitle scope = all inventory sources
  (embedded, server-side, sidecar) with today's forced/default rules;
  libass overlay is clocked by demux PTS (M1 spike verifies compositing
  against the pipeline video plane). Mandatory media matrix = whatever
  Kodi webOS plays on this TV (containers, video/audio codecs incl.
  passthrough, HDR10/HLG/Dolby Vision profiles, and the full subtitle
  set incl. image subs) — Kodi's webOS code is the reference for every
  capability question. Out-of-matrix streams get the web app's error
  card plus a server-remux request where the server offers one.
- *App services*: Ether `apiv2` client (libcurl + nlohmann/json), artwork
  pipeline (decode via stb_image-class decoder bundled; cache on disk with
  size caps), capability evidence store, progress reporter — same contracts
  as the web app (`playback-api.md`, `subtitles-api.md`, catalog APIs).
- *Text entry*: custom on-screen keyboard widget in the M2/M3 widget set
  (Kodi-proven; no dependency on a webOS IME service). Platform lifecycle
  duties (launch params, suspend/resume, packaging type for a native
  Wayland app) are catalogued in the M0 spike.
- *Persistence*: app-private dir; server record + session + evidence store
  formats mirrored from web localStorage schemas (migration not required —
  users re-pair once at cutover; noted as cutover UX).

### 5.1 Debug API (CDP equivalent) — first-class, not a hack

Deliberately minimal (owner, 2026-12-11): we need to see what elements and
text are on screen and where, plus a screenshot. No CDP parity beyond that.
Local HTTP server, present in all builds but inert unless enabled by a
flag file + per-boot token (loopback default; LAN bind only when the flag
is set — shipped in the production IPK inert-by-flag, owner-approved):

- `GET /state` — element tree JSON: type, id, rect, text, visibility,
  focused element id, route/screen, plus player state snapshot (the
  `__siloSubTrace` equivalent: subtitle inventory, served path, cue
  counts, current cue, track states) and recent log lines.
- `GET /screenshot` — PNG readback of the current frame (headless or on-TV).
- `POST /input` — inject remote keys (up/down/left/right/enter/back/
  long-press) through the same handler the physical remote uses. This is
  what lets the dev/QA cycle reproduce on-TV issues and drive scripted
  passes without a human at the panel; headless integration tests use the
  same handler in-process.

No command-execution endpoint. Transport reachability through the laptop
tunnel is an M0/M2 spike.

### 5.2 Layout/focus engine (the part that must feel native)

- Layout: constraint solver over the widget tree producing golden-testable
  rects (Home rails, hero zone 516px→native equivalent, safe-x 88px,
  260px posters / 360×200 landscape per Silo constants).
- Focus: explicit neighbor graph per screen (learned from web app's hard-won
  rules: first-usable-shelf landing, user-moved protection, scrubber/buttons
  traversal table, menu invoker restore) with eased scale/lift/shadow
  animation driven by a frame clock — 60fps target, transform-only.
- Skyline hero follows focus with 150ms rest + crossfade (Cycle 12 behavior).

## 6. Test strategy (gate for every milestone)

Layers, cheapest first; all run locally in the port repo, CI-ready:

1. **Unit** (doctest/Catch2): API models against recorded Ether fixtures,
   layout rects (golden), focus-graph transitions (table-driven, incl. HUD
   traversal), capability/evidence logic, progress/resume rules, subtitle
   track inventory mapping. Fixture corpus recorded from the live server
   (catalog/watch/detail/subtitles shapes) + synthetic media.
2. **Sanitizer builds**: ASan+UBSan+LSan on unit + integration suites —
   zero findings required. **Valgrind** (`--leak-check=full
   --error-exitcode`) on the headless suite as the leak gate the owner asked
   for; RSS sampling in soak runs via debug API.
3. **Headless render harness**: x86 Mesa surfaceless/llvmpipe EGL rendering
   the real widget tree offscreen → PNG per screen/state; golden-image diff
   with tolerance (pixelmatch-style) catches layout/visual regressions
   without a TV. Golden updates are reviewed diffs, never blind accepts.
4. **Integration**: mock Ether server (recorded responses, scripted failures:
   422/503, changed-identity, transport-refused) driving full screen flows
   through the debug API (`/input` + `/state` assertions) headlessly.
5. **On-TV QA**: scripted passes over the tunnel via debug-API `/input`
   (keys) with `/state` + `/screenshot` assertions — replicating today's
   CDP-driven Customer routines exactly (cold boot, CW play, subtitle
   select at t≈3:17 top-cue check, deep-resume switch, HUD traversal,
   episode-rail traversal, Versions pick flow). This is the parent/QA
   reproduction path; removing it was considered and rejected at design
   review (owner, 2026-12-11) because on-device issues must be
   reproducible without a human at the panel.
6. **Media matrix**: generated fixtures (SRT/ASS/WebVTT/SSA/PGS, uppercase
   tags, top placement, colors, italics) + real-file spot checks (Mentalist
   E11 top cue, LOTR HEVC, Dune DV8) asserting cue placement/readback via
   debug state, replacing today's blob-forensics.

Performance: numeric budgets deferred (owner, 2026-12-11) — measured and
reported at M5, thresholds set from that baseline. The hard requirement
until then is smoothness: animations (focus motion, hero crossfade,
scroll) must hold frame pace on the panel with no visible jank; anything
that feels slow is a defect regardless of numbers. Leak gate scope: host
build behind a pipeline shim (ASan/UBSan/LSan + valgrind `--leak-check=full`,
zero findings, documented suppressions) plus on-TV leak checks where the
toolchain permits excluding LG/EGL vendor libs.

## 7. Process (carried over, adapted)

- **PM (Codex)**: owns the parity checklist (§8); triages per milestone;
  no milestone closes with checklist items silently dropped.
- **Project Lead (Codex, staff-level)**: consulted before each milestone's
  MUST design and after diffs; rulings recorded. Root-cause over workarounds.
- **Dev + QA (subagent children)**: implement per milestone; QA gate =
  full §6 rig green + on-TV debug-API routines + Lead post-diff review.
- **Docs**: `progress.md` + bug ledger in the native repo from M0;
  **OpenWiki init at M2** (architecture, debug API, test rig, focus rules)
  and updated every milestone — the onboarding surface the owner asked for.
- Web app repo stays frozen except critical fixes; its specs (team-cycle
  reports, `docs/*-api.md`, design tokens) are the porting source of truth.

## 8. Parity checklist (PM-owned, enumerated from the web app)

Setup/sign-in + destination verification; Home Skyline (hero-follows-focus,
CW short-press play / long-press detail, rails, peek); Browse/Library;
Search (chips, recents, clear, scope); Detail (full-bleed hero, badges,
facts/readout, My Lists toggles truthful, Resume); Series + episode rail
(current anchored, watched/progress, prev-episode traversal); Versions
(9 slots, est-vs-probed facts, Compatible/unknown admission, pick feedback,
slot binding); Player (HUD traversal table, hidden-HUD seek, scrubber
semantics, Audio/Subtitles menus with selected markers, failure cards,
progress reporting, resume floor, stop settlement); subtitles (native
libass full matrix incl. top placement); Diagnostics (capability evidence,
HDR probe mode + human confirm promotion, recent-calls log); Settings.
Plus: artwork sizing/caching behavior, server identity change handling,
account restore rules.

## 9. Milestones (engineering sequence inside Approach A)

- **M0 — Toolchain spike**: cross-build hello-frame EGL app (+FFmpeg/libass
  static) installed on-TV via dev mode; screenshot via debug stub. Exit:
  frame on panel + build reproducibility documented.
- **M1 — Player core**: demux, pipeline decode, libass overlay, seek,
  no-restart track switch, HDR/DV passthrough behavior; media matrix green.
- **M2 — Shell + debug API + OpenWiki**: widget tree, layout/focus engine,
  `/state` `/screenshot` `/input` endpoints, headless harness + goldens.
- **M3 — Screens**: parity order Home → Detail/Series → Versions → Search →
  Lists/Settings/Diagnostics/Setup; §8 items checked off per screen.
- **M4 — Player chrome**: HUD/menus/failure states to web-app semantics;
  subtitle matrix on-TV via debug routines.
- **M5 — Hardening & parity gate**: leak gates clean, soak run, perf budgets
  asserted, PM checklist 100% (or owner-waived items), cutover decision.

## 10. Risks & mitigations

- **Pipeline API quirks**: substantially de-risked — Kodi webOS operates
  the same pipeline successfully on this exact TV (owner-confirmed), and
  its source is the reference implementation. M0/M1 spikes verify our
  build reproduces that path; fallback noted: software-decode ceiling
  (4K HEVC software decode is not viable — pipeline path is mandatory).
- **Toolchain/sysroot availability**: M0 spike exists precisely to fail
  early; fallback sources: webOS OSE SDK download, Kodi's published build
  recipes, buildroot-based sysroot.
- **Focus/layout feel gap**: golden rects + panel eyeball at M2 gate;
  tokens ported from web app so delta is engine, not design.
- **Scope creep**: §8 checklist is the contract; new ideas queue as
  post-cutover items, not milestone riders.
- **Dev-mode friction**: unchanged from web app (10-min tunnel cycles,
  install via laptop) — debug API rides the same tunnel.

## 11. What's left to the builder

Exact widget-toolkit API shape, FFmpeg build flags, golden-diff tolerances,
mock-server implementation language (C++ in-repo preferred), and per-milestone
task decomposition — all settled in the implementation plan / Lead consults.
Anything above marked "my call" is correctable by owner at approval or by
Lead ruling with code evidence.
