# Native C++ Port — M0 Toolchain Spike Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Prove the native build path end-to-end — cross-compiled aarch64 webOS binary with FFmpeg/libass linked, rendering a hello frame on the TV, reachable via the minimal debug API — and pin down the LG pipeline contract from Kodi's webOS implementation, so M1 planning starts from facts.

**Architecture:** New repo `silo-webos-native`. CMake with host + aarch64-webOS toolchain files; Wayland/EGL hello surface; FFmpeg/libass as bundled static cross-builds; a flag-gated HTTP debug server (`/state`, `/screenshot`, `/input`) whose capture path (glReadPixels → PNG) doubles as the on-TV verification oracle. Kodi webOS source is consulted as reference (GPL noted where code is copied).

**Tech Stack:** C++20, CMake, webOS OSE/commercial SDK sysroot (LG dev account held), Wayland + EGL/GLES2, FFmpeg (libavformat/libavcodec/libavutil), libass, libcurl, doctest, ASan/UBSan/LSan, valgrind, stb_image_write (single-header, PNG encode). Target triple `arm-webos-linux-gnueabi` (Lead-corrected; see docs/kodi-reference.md). LG tooling evaluated in Task 1: webOS CLI (ares — already in use; its templates are web/service-only, native packaging follows Kodi's `appinfo.json` type `native` route), webOS Studio VS Code extension (owner-side optional), webOS TV Simulator (candidate M2 test target if it runs native IPKs and exposes automation; replaces deprecated Emulator, for webOS TV 22+), Resource Monitor (M5 on-TV CPU/memory baselines; supersedes deprecated Beanviser per LG SDK introduction page, fetched 2026-12-11).

**Spec:** `docs/superpowers/specs/2026-12-11-native-cpp-port-design.md` (read together; § references below are to it)

## Global Constraints

- C++20 + CMake; host build (x86_64 Linux) and arm-webos-linux-gnueabi build (32-bit Cortex-A53 softfp — Lead-corrected 2026-12-12 from Kodi binary+source evidence, spec §3 amended) from the same tree.
- UI canvas 1920×1080, safe-x 88px (spec §5.2); no other resolutions in M0.
- Debug API inert by default: flag file + per-boot token required; loopback bind unless LAN flag set (spec §5.1 as amended).
- Same Ether `apiv2` contract; **no server changes** (spec §2 non-goals).
- Host test suite must pass under ASan+UBSan+LSan and valgrind `--leak-check=full` with zero findings (suppressions documented, never silent) (spec §6).
- Kodi-derived code, if any, is GPL — attribution + license noted at the copy site (spec §3).
- Web app (`silo-webos-tv`) is frozen fallback; this repo must not break its install (different app id: `dev.ether.silowebos.native` for M0 experiments).
- Every milestone: PM parity checklist updated, Project Lead (Codex) consulted pre-design and post-diff, rulings recorded in `progress.md` (spec §7).
- Smoothness is a hard requirement; numeric perf budgets are deferred to M5 baseline (spec §6 as amended).

## Review Focus

1. **Pipeline feed mode unknown**: if `libplayerAPIs` only accepts URLs (not demuxed elementary packets), M1's architecture inverts. Expected: a written, evidence-cited contract (Task 2) before any M1 planning assumes either way.
2. **Sysroot missing proprietary libraries**: host build green while TV build impossible. Expected: probe script (Task 1) asserts presence of Wayland/EGL/libplayerAPIs headers+libs and fails loudly.
3. **Native app packaging/launch rejected by dev mode**: hello frame never appears. Expected: screenshot pixel assertion (Task 5) proves pixels on panel, not just process survival.
4. **Debug server accidentally LAN-bound or unauthenticated**: a debug hole in a shipped binary. Expected: loopback-only default + flag/token gate proven by negative tests (Task 6) — connection without token gets 401; LAN bind only with explicit second flag.
5. **Wrong-arch or wrong-libc linkage**: binary loads on host, dies on TV loader. Expected: `file` arch assertion in the build script (Task 4) plus on-TV version-print run (Task 5).

---

## File Structure

```
CMakeLists.txt                          top-level; options SILO_HOST_BUILD, SILO_ENABLE_DEBUG_API
cmake/host.toolchain.cmake              x86_64 host (default when no toolchain file given)
cmake/webos-aarch64.toolchain.cmake     cross sysroot, compiler, find roots (Task 1 fills from probe)
third_party/ffmpeg                      bundled FFmpeg cross-build output (Task 4; gitignored build artifacts, build script committed)
third_party/libass                      bundled libass cross-build output (Task 4)
src/main.cpp                            entry: surface, frame loop stub, debug server start (Task 5-6)
src/platform/surface.{hpp,cpp}          Wayland/EGL surface + frame pump (Task 5)
src/debugapi/server.{hpp,cpp}           HTTP debug server: /state /screenshot /input (Task 6)
src/debugapi/state.hpp                  state snapshot struct the UI fills (M2 grows it; M0 minimal)
tests/unit/test_main.cpp                doctest harness (Task 3)
tests/unit/test_debugapi_gating.cpp     flag/token/bind negative tests (Task 6)
tools/probe-sysroot.sh                  SDK inventory + assertions (Task 1)
tools/build-ffmpeg.sh                   reproducible cross-build of FFmpeg+libass (Task 4)
tools/tv_assert_frame.py                pull screenshot via tunnel, assert expected pixel (Task 5)
docs/kodi-reference.md                  pinned Kodi revision + pipeline contract notes (Task 2)
progress.md                             milestone log + Lead rulings (Task 8)
```

---

### Task 1: Repo skeleton + sysroot probe

**Files:**
- Create: `CMakeLists.txt`, `cmake/webos-aarch64.toolchain.cmake` (stub with TODO values probe fills), `tools/probe-sysroot.sh`
- Test: `tools/probe-sysroot.sh` run output assertions

**Interfaces:**
- Produces: `SYSROOT` env var convention (path to webOS sysroot); `probe-report.txt` listing found/not-found for: `wayland-client.h`, `EGL/egl.h`, `GLES2/gl2.h`, `libplayerAPIs` (any `player*` headers/libs under `usr/include`/`usr/lib`), Luna headers if present.

- [ ] **Step 1: Write the failing probe**

`tools/probe-sysroot.sh` takes `$1` = sysroot path, prints one line per artifact `FOUND|MISSING <name>`, exits 1 if any of wayland-client/EGL/GLES2 missing, exits 2 if libplayerAPIs missing (distinct code: M0 can proceed to Task 5 frame, cannot proceed to M1).

- [ ] **Step 2: Run it**

Run: `bash tools/probe-sysroot.sh "$SYSROOT"` (SYSROOT from OSE SDK download or commercial SDK extraction under `~/webos-sdk/`).
Expected: FAIL (exit 1/2) against `$HOME` or empty sysroot — proves assertions bite.

- [ ] **Step 3: Acquire sysroot and probe it**

Download webOS OSE SDK (public) into `~/webos-sdk/ose/`; if pipeline libs absent, extract commercial SDK via LG developer account into `~/webos-sdk/commercial/` (account held, spec §3). Record chosen sysroot + version in `docs/kodi-reference.md` header (Task 2 owns the file; create with SDK section now). Also evaluate LG tooling (owner-provided 2026-12-11): webOS TV Simulator — does it run native IPKs (not just web apps), on which OSes (dev box is Linux; owner's laptop is Windows), and does it expose automation/screenshot hooks usable headlessly? Record verdict in `docs/kodi-reference.md`; a yes makes it a candidate M2 harness alongside Mesa surfaceless. Resource Monitor (Beanviser deprecated) noted for M5 baselines (GUI/manual — programmatic RSS stays primary via debug API). Note: LG's current tools page lists no standalone native SDK download (old SDK removed; CLI/Studio/Simulator are the supported tools) — sysroot sourcing follows Kodi practice (webOS OSE SDK + device-derived proprietary libs as needed), pinned in this step.

- [ ] **Step 4: Run probe against real sysroot**

Run: `bash tools/probe-sysroot.sh ~/webos-sdk/<chosen>`
Expected: exit 0 for wayland/EGL/GLES2; libplayerAPIs FOUND or MISSING recorded as explicit M1 blocker note in `progress.md`. Fill `cmake/webos-aarch64.toolchain.cmake` with `CMAKE_SYSROOT`, compiler paths from probe findings.

- [ ] **Step 5: Commit**

```bash
git add CMakeLists.txt cmake/webos-aarch64.toolchain.cmake tools/probe-sysroot.sh docs/kodi-reference.md progress.md
git commit -m "feat: repo skeleton and webOS sysroot probe (M0)"
```

### Task 2: Pin Kodi reference + pipeline contract

**Files:**
- Create: `docs/kodi-reference.md` (extend Task 1's stub)
- Test: checklist assertions in the doc (each item cites Kodi file:line or header)

**Interfaces:**
- Produces: contract answers M1 consumes: (1) feed mode (elementary packets vs URL/file), (2) clock ownership + sync callbacks, (3) seek/flush semantics, (4) audio switch without restart, (5) video plane vs EGL texture, (6) audio render/passthrough path, (7) HDR/DV metadata passing. Each answered `proven` (Kodi code path + file:line), `header-only`, or `unknown → M1 spike`.

- [ ] **Step 1: Clone/pin Kodi webOS sources**

Clone Kodi (xbmc/xbmc) at the latest revision containing `tools/depends/target/webos` + `xbmc/platform/webos` (record exact commit hash + date in doc). Optical/media path files of interest: `CMediaPipelineWebOS.*`, player pipeline code, libass integration (`CDVDSubtitlesLibass`).

- [ ] **Step 2: Answer the 7 contract questions from source**

For each: cite file:line, state mechanism in ≤5 lines. Anything not answerable from source gets `unknown → M1 spike` plus the exact on-TV experiment that would answer it.

- [ ] **Step 3: Verify citations**

Run: `grep -rn "libplayerAPIs\|CMediaPipelineWebOS" <kodi-clone>/xbmc/platform/webos | head`
Expected: hits matching doc citations (spot-check resolves reviewer doubt for free).

- [ ] **Step 4: Commit**

```bash
git add docs/kodi-reference.md
git commit -m "docs: pinned Kodi webOS revision and pipeline contract (M0)"
```

### Task 3: Host build + unit test harness

**Files:**
- Create: `CMakeLists.txt` (extend), `src/main.cpp` (host stub: prints version, exits 0), `tests/unit/test_main.cpp`, `tests/unit/test_smoke.cpp`
- Test: `tests/unit/test_smoke.cpp` — `TEST_CASE("smoke: version string present")` asserting `silo::version()` returns non-empty.

**Interfaces:**
- Produces: `silo::version()` declared in `src/version.hpp` (single source; CMake stamps from git describe). `ctest` target `unit`.

- [ ] **Step 1: Write failing test**

`test_smoke.cpp` includes `version.hpp`, asserts non-empty version.

- [ ] **Step 2: Run**

Run: `cmake -S . -B build-host && cmake --build build-host && ctest --test-dir build-host`
Expected: FAIL (header missing / compile error).

- [ ] **Step 3: Implement minimal harness**

doctest (vendored single header under `third_party/doctest/doctest.h`), `version.hpp` + CMake git-describe stamp, `silo` executable stub.

- [ ] **Step 4: Run**

Run: `ctest --test-dir build-host --output-on-failure`
Expected: PASS, 1 test.

- [ ] **Step 5: Commit**

```bash
git add CMakeLists.txt src tests
 git commit -m "feat: host build and doctest harness (M0)"
```

### Task 4: FFmpeg + libass cross-build

**Files:**
- Create: `tools/build-ffmpeg.sh`, `cmake/FindFFmpeg.cmake`, `cmake/FindLibass.cmake`
- Test: arch assertion step in script; host build links same libs for x86_64

**Interfaces:**
- Consumes: sysroot from Task 1.
- Produces: static `third_party/ffmpeg/lib/libavformat.a` (+avcodec/avutil), `third_party/libass/lib/libass.a` for arm-webos-linux-gnueabi; CMake imported targets `FFmpeg::avformat` etc. Script is reproducible from clean checkout (pinned FFmpeg/libass versions recorded in script header).

- [ ] **Step 1: Write build script skeleton with failing assert**

Script builds FFmpeg (demux+subtitle decode only: `--disable-avdevice --disable-encoders --enable-decoder=srt,ass,subrip,...` minimal set decided in script, `--enable-gpl` only if a needed component requires it — decide and comment why) + libass (freetype/fontconfig from sysroot or bundled minimal), static, aarch64.

- [ ] **Step 2: Run script**

Run: `bash tools/build-ffmpeg.sh`
Expected: FAIL initially on missing deps — fix dep/config errors iteratively (each fix lands in script, not by hand).

- [ ] **Step 3: Arch assertion**

Add to script end: `file third_party/ffmpeg/lib/libavformat.a | grep -q "ARM"` (32-bit arm-webos-linux-gnueabi per Lead correction) else exit 3. Run again.
Expected: PASS (exit 0), libs present.

- [ ] **Step 4: Host variant + link test**

Script `--host` builds x86_64 copies; `src/main.cpp` demo links `FFmpeg::avformat` and prints `av_version_info()`. Host run prints FFmpeg banner; sanitizer build (Task 7) links host variant.

- [ ] **Step 5: Commit**

```bash
git add tools/build-ffmpeg.sh cmake/FindFFmpeg.cmake cmake/FindLibass.cmake .gitignore
git commit -m "feat: reproducible FFmpeg/libass cross-build (M0)"
```

### Task 5: Hello frame on TV

**Files:**
- Create: `src/platform/surface.{hpp,cpp}`, `src/main.cpp` (extend), `tools/tv_assert_frame.py`, IPK packaging (`appinfo.json`, `package.json` minimal for ares-package)
- Test: `tools/tv_assert_frame.py` — GET `/screenshot` (after Task 6) or, pre-Task-6, readback PNG written to app dir and pulled via tunnel; assert pixel at (960,540) == known clear color.

**Interfaces:**
- Consumes: sysroot (Task 1), FFmpeg version print (Task 4).
- Produces: `platform::Surface` (Wayland surface + EGL context, `bool init()`, `void drawFrame()` clears to known color + draws version text texture), app id `dev.ether.silowebos.native`, `main` runs frame loop until killed.

- [ ] **Step 1: Write failing frame assert**

`tools/tv_assert_frame.py`: connects via existing laptop tunnel pattern (`ssh -L 1996:…` reused), fetches screenshot PNG (via Task 6 endpoint if present, else `novacom`/`scp` of app-dir file — implement against Task 6 since Task 6 lands immediately after; order Tasks 5↔6 so endpoint exists: do Task 6's server skeleton first inside this task if needed), asserts center pixel RGB == clear color (exact values from `surface.cpp` constant, shared via generated header or duplicated with comment).

- [ ] **Step 2: Run**

Run: `python3 tools/tv_assert_frame.py`
Expected: FAIL (connection refused — no app yet).

- [ ] **Step 3: Implement surface + frame loop**

Wayland connect via `WAYLAND_DISPLAY` from app runtime env (probe output from Task 1 tells which socket name commercial webOS uses; Kodi platform code is the reference). EGL surfaceless-or-window binding per Kodi. Clear color + version text via stb_image_write PNG readback path (shared with Task 6 `/screenshot`: `platform::captureFramePNG()`).

- [ ] **Step 4: Package, install, assert**

Build aarch64 via toolchain file; `ares-package` → IPK; install via laptop `ares-install -d tv`; launch; tunnel; run assert script.
Expected: PASS (center pixel matches), FFmpeg version lines in app log (`ares-log`).

- [ ] **Step 5: Commit**

```bash
git add src/platform src/main.cpp tools/tv_assert_frame.py appinfo.json package.json
git commit -m "feat: hello frame rendering on TV via Wayland/EGL (M0)"
```

### Task 6: Minimal debug API server

**Files:**
- Create: `src/debugapi/server.{hpp,cpp}`, `src/debugapi/state.hpp`, `src/main.cpp` (extend: start when flag present)
- Test: `tests/unit/test_debugapi_gating.cpp` (host): no flag → server not started; flag+token → `/state` 200 JSON with `focusedElement` field; wrong token → 401; LAN bind requires second flag.

**Interfaces:**
- Produces: `debugapi::Server` with `bool start(const Config&)` where `Config{bool enabled; std::string token; bool lan; uint16_t port=1997;}`; handlers: `GET /state` (keys: `route`, `focusedElement`, `elements[]` {type,id,text,rect{x,y,w,h},visible}, `player` snapshot object, `log[]` last 50 lines), `GET /screenshot` (PNG via `platform::captureFramePNG()`), `POST /input` (JSON `{"key":"up|down|left|right|enter|back|longpress"}` → routes to app key handler; M0 handler logs + echoes). State filled from `debugapi::State` struct the (future) UI updates; M0 fills static hello state.

- [ ] **Step 1: Write failing gating tests**

Host tests above against `Server` with loopback port 0 (ephemeral).

- [ ] **Step 2: Run**

Run: `ctest --test-dir build-host -R debugapi`
Expected: FAIL (no Server).

- [ ] **Step 3: Implement server**

Single-threaded poll loop on a thread; HTTP/1.1 minimal parser (GET/POST, fixed routes); flag file path + token file path from swappable config (defaults: app-private dir; tests inject temp paths). Token compare constant-time-ish (memcmp + length check acceptable, comment why). Bind `127.0.0.1` unless `lan && tokenSet`.

- [ ] **Step 4: Run host tests + on-TV check**

Host: PASS all gating tests. TV: write flag+token into app dir (via dev-mode shell access pattern already used for web app), curl `/state`, `/screenshot`, POST `/input {"key":"enter"}`.
Expected: 200s with expected shapes; `/input` echo + log line visible in `/state.log`.

- [ ] **Step 5: Commit**

```bash
git add src/debugapi tests/unit/test_debugapi_gating.cpp src/main.cpp
git commit -m "feat: minimal debug API (/state /screenshot /input), flag+token gated (M0)"
```

### Task 7: Sanitizer + valgrind host gate

**Files:**
- Create: `cmake/sanitizers.cmake` (option `SILO_SANITIZE=address,undefined`), `tools/run-leak-gate.sh`
- Test: the gate itself on Tasks 3+6 suites

**Interfaces:**
- Produces: `run-leak-gate.sh` exits non-zero on any ASan/UBSan/LSan/valgrind finding; documented suppressions file `tools/valgrind.supp` (initially empty — suppressions require Lead-note comment per entry).

- [ ] **Step 1: Write gate script (failing on a planted leak)**

Temporarily add a leaking test (malloc without free in a test case behind `#ifdef PLANTED_LEAK`), run gate.
Expected: gate FAILS (proves it bites).

- [ ] **Step 2: Wire sanitizers**

CMake option adds `-fsanitize=address,undefined -fno-sanitize-recover=all` to host build (not cross build). Gate script: sanitizer build → ctest; valgrind `--leak-check=full --error-exitcode=99` over unit binary.

- [ ] **Step 3: Remove planted leak, run gate**

Expected: PASS (exit 0), `ERROR SUMMARY: 0 errors`.

- [ ] **Step 4: Commit**

```bash
git add cmake/sanitizers.cmake tools/run-leak-gate.sh tools/valgrind.supp tests
git commit -m "feat: ASan/UBSan/LSan + valgrind leak gate for host suite (M0)"
```

### Task 8: M0 gate — docs, Lead consult, exit checklist

**Files:**
- Modify: `progress.md`, `docs/kodi-reference.md` (final M0 status)
- Test: exit checklist below, each line evidenced by a prior task's output

**Interfaces:**
- Produces: M0 exit record; Codex Lead consult (pre-M1 design) recorded — M1 plan expansion becomes possible.

- [ ] **Step 1: Write exit checklist into progress.md**

Lines: sysroot chosen + version; probe exit codes; pipeline contract 7 answers status; FFmpeg/libass aarch64 builds reproducible (clean rebuild timed); hello frame screenshot path; debug gating tests green; leak gate green; TV webOS version recorded.

- [ ] **Step 2: Lead consult**

Run Codex (read-only, per spec §7) on: contract answers + proposed M1 architecture (demux-feed vs pipeline-managed). Record ruling verbatim-ish in `progress.md`; fold disagreements into `docs/kodi-reference.md` follow-ups.

- [ ] **Step 3: Verify checklist every line true**

Re-run: probe, gate script, frame assert.
Expected: all PASS; any FAIL keeps M0 open (no silent carry-over).

- [ ] **Step 4: Commit**

```bash
git add progress.md docs/kodi-reference.md
git commit -m "docs: M0 exit record and Lead consult (M0 gate)"
```

---

## Roadmap: M1–M5 (expanded into own plan files at each gate)

Per writing-plans scope check, each milestone below becomes `docs/superpowers/plans/<date>-native-cpp-<milestone>.md` at its gate, after the prior milestone's Lead consult. Outlines here are commitments of scope, not task decompositions.

- **M1 Player core**: demux (AVIO over libcurl range reads), pipeline feed per Task 2 contract, libass overlay clocked by PTS, seek/flush, no-restart track switch, HDR/DV passthrough. Exit: media matrix (Kodi capability set) green on-TV via `/state` cue/track assertions; subtitle fixtures (SRT/ASS/WebVTT/SSA/PGS, uppercase tags, top placement) pass.
- **M2 Shell + OpenWiki**: widget tree + layout engine (golden rects), focus engine (neighbor graph, eased motion), headless EGL render harness + golden diffs (Mesa surfaceless vs LG TV Simulator per Task 1 verdict), OpenWiki init. Exit: Home-shaped static screen renders headless + on-TV, goldens green.
- **M3 Screens**: parity order per spec §8 (Home → Detail/Series+rail → Versions → Search → Lists/Settings/Diagnostics/Setup), each screen: unit (layout/focus tables) + headless golden + integration flow vs mock Ether. Exit: PM checklist items for screens all checked.
- **M4 Player chrome**: HUD traversal table, menus w/ selected markers, failure cards, hidden-HUD seek semantics (web-app Cycle 10/11 behavior), progress/resume. Exit: on-TV scripted `/input` passes asserting state at each step.
- **M5 Hardening & parity gate**: leak gates (host + on-TV where possible), soak run, perf baselines measured → budgets set with owner, PM checklist 100% or owner-waived, cutover decision.

## Self-review notes

- Spec coverage: §3 constraints → Tasks 1–2; §5.1 debug API → Task 6 (+owner amendment: minimal endpoints, `/input` restored); §6 layers 1–3,5(companion) → Tasks 3,7,5–6; layer 4 mock-Ether and layer 6 media matrix land in M1/M3 plans (noted, not silently dropped); §7 process → Task 8 + each milestone gate; §9 M0 exit → Task 8 checklist.
- Every M0 task ends with a run-and-see verification and a commit; no task depends on unverified predecessor output (probe precedes toolchain values; contract precedes M1).
