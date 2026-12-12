# Lead Review M0 — Native C++ Port (Tasks 1–2)

Date: 2026-12-12. Role: Project Lead (staff, root-cause over workarounds).
Spec: `docs/superpowers/specs/2026-12-11-native-cpp-port-design.md`
Plan: `docs/superpowers/plans/2026-12-11-native-cpp-m0-toolchain.md`
Scope: Tasks 1 (sysroot) + 2 (Kodi pin + pipeline contract) rulings only.
Constraint honoured: no device interaction, no app-code builds; docs-only commit.
Canonical contract: `docs/kodi-reference.md` (this file rules; it does not duplicate).

## 1. Status

- [x] Verified facts (Kodi pin + binary strings) — §2
- [x] Task 2 pipeline contract (7 questions) — §3, canonical in `docs/kodi-reference.md`
- [x] Task 1 sysroot plan — §3/R2
- [x] Codex consultation (binding rulings R1–R11) — §4
- [x] Binding Dev instructions for Tasks 1–2 — §5
- [x] Open unknowns ranked — §6

## 2. Verified facts (cited)

1. **Upstream has no webOS platform.** `xbmc/xbmc` branches `master`/`Piers`/`Omega`:
   `xbmc/platform/webos` → 404 (GitHub API, live-checked 2026-12-12); only legacy
   `RendererStarfish` under `HwDecRender`. The live port is the fork
   **`sundermann/xbmc`**, pinned **`eb2311443987a91a762cb7b5eea17b3bb64fc7d0`** (`master`, 2026-07-07),
   sparse-cloned at `/tmp/kodi-src`.
2. **Correct layout** (plan's `xbmc/platform/webos` is wrong):
   `xbmc/platform/linux/*WebOS*`, `xbmc/cores/VideoPlayer/{MediaPipelineWebOS,VideoPlayerWebOS,
   VideoPlayerVideoWebOS,VideoPlayerAudioWebOS}.*`, `xbmc/windowing/wayland/*WebOS*`,
   `cmake/platform/linux/webos.cmake`, `tools/depends/target/webos-{userland,wayland-extensions}`,
   `tools/webOS/packaging/appinfo.json.in`.
3. **Target is 32-bit ARM, not aarch64.** Binary `/tmp/kodibin/…/kodi-webos` (v22.90.701):
   `ELF 32-bit LSB ARM EABI5, interpreter /lib/ld-linux.so.3`; Jenkins strings show
   `arm-webos-linux-gnueabi_sdk-buildroot`, `-mcpu=cortex-a53 -mfloat-abi=softfp`.
   Source agrees: `tools/depends/README.md:55-56`.
4. **Binary ↔ source corroboration:** mangled symbols for `CMediaPipelineWebOS::{FeedVideoData,
   FeedAudioData,Flush,SetHDR,OpenAudioStream,PlayerCallback}`, `StarfishMediaAPIs::{Feed,
   changeAudioCodec,setHdrInfo,pushEOS,flush}`, `libplayerAPIs.so.1` DT_NEEDED-string all present
   in the binary and in pinned source. Binary is a newer Jenkins build than the pin — provenance
   recorded separately (R1); pin fixed, do not re-pin.
5. **`appinfo.json` type `native`** with `nativeLifeCycleInterfaceVersion:2`, `requiredMemory:500`
   matches `tools/webOS/packaging/appinfo.json.in` verbatim.

## 3. Task 2 contract — rulings summary (full citations in docs/kodi-reference.md)

1. **Feed — proven elementary packets.** `Load` JSON: `mediaTransportType=BUFFERSTREAM`,
   `format=RAW`, `sep­eratedPTS` (`MediaPipelineWebOS.cpp:673-695,731`); packets via
   `Feed({bufferAddr,bufferSize,pts(ns),esData:1=video/2=audio})` (`:1109-1114,:1216-1228`).
   **URL/file feed is rejected.** M1 = FFmpeg demux → packet feed.
2. **Clock — proven pipeline-owned.** `PF_EVENT_TYPE_FRAMEREADY` sets PTS, drives
   `ProcessOverlays` and `m_clock.Discontinuity(pts)` (`:1644-1656`). libass cues key off this PTS.
3. **Seek/flush — proven mechanism.** `Flush()` gates+`flush()`+queue drain (`:423-440`);
   first post-flush packet does `setTimeToDecode` (+`setContentInfo` fallback <webOS11) +
   `sendSegmentEvent()` (`:1178-1210`).
4. **Audio switch — proven no-restart iff webOS ≥ 6** via `changeAudioCodec` (`:297-339`);
   below 6 it unloads (restart). **Kodi logs `changeAudioCodec` failure (`LOGERROR`, `:318-319`) but continues
   as if successful (`:318-320`) — we must not copy that bug** (R6).
5. **Plane — proven exported video plane**, not EGL textures: `webos_foreign` export →
   `windowId` in Load (`WinSystemWaylandWebOS.cpp:91-112`; `MediaPipelineWebOS.cpp:630-633`);
   ACB fallback (`:634-649`). UI/libass = GLES on normal surface above plane (z-order spike, §6).
6. **Audio — proven passthrough-first, transcode fallback.** Codec map `:85-100`; `SetupAudio`
   `:850-954`; FFmpeg→AC3/EAC3 encode loop `:1430-1570`.
7. **HDR/DV — proven, with lossy choices.** `DolbyHdrInfo` at load (`:622-626`); converter strips
   HDR10+ always, converts DV P7→P8 dropping EL (`:956-1011`); `SetHDR` early-returns on empty SEI
   (`:1013-1088`, guard at `:1071-1072`).

## 4. Codex consultation (2026-12-12, read-only)

Command: `codex exec --dangerously-bypass-approvals-and-sandbox -m gpt-6.2-sol
-c model_reasoning_effort='"xhigh"'` with my contract answers + sysroot plan in prompt.
Exit 0, ~86.6k tokens. **Outcome: my answers ratified with corrections; rulings R1–R11 adopted**
(summarised; full text in session transcript `/tmp/codex-out.txt` at consult time):

- R1 Target/pin (as §2; `requiredMemory:500` is reference evidence, not a requirement to copy blindly).
- R2 Sysroot/provenance: pinned buildroot-nc4 maintainer release = primary *build* sysroot; TV firmware
  is runtime authority. **Corrections to my draft:** (a) blanket "LG has no native NDK" is false — an
  LG *Flutter-specific* NDK exists; correct claim = no standalone C++ TV native SDK on LG tools page;
  (b) the SDK may already contain userland stubs incl. `libplayerAPIs`/`libpf-1.0` — record stub status;
  (c) Kodi's packaged `libAcbAPI.so.1` is a CMake dummy (`FindAcbAPI.cmake:34-43`). Provenance record:
  asset URL/tag/commit+defconfig, SHA-256 + its source, compiler/binutils/libc versions, overlay
  revisions/hashes, resolved paths, SONAMEs, `DT_NEEDED`, symbol versions — **before** `relocate-sdk.sh`.
- R3 Feed: preserve decode order, common ns timeline, **retain same packet across BufferFull retries**;
  1.6 s is a heuristic, not a contract. Pointer-lifetime = explicit on-TV spike.
- R4 Clock: seek acceptance requires a *fresh* FRAMEREADY callback after PTS reset (Kodi seeds PTS first).
- R5 Seek: quiesce→flush both layers→reset bitstream→resume at decodable access point; verify on
  repeated fwd/back seeks (old audio/frames/cues gone). Gates = app-side ordering only.
- R6 Audio switch: gate on `tv.nyx.platformCode >= 6` **and** runtime proof; surface `changeAudioCodec`
  failure (do not replicate Kodi's silent-success); prove track audible + continuous video + no unload.
  Video HDR-type change reloads even with same codec — expected, not a bug.
- R7 Plane: wait for assigned `windowId` before Load; verify video/crop/alpha/subs z-order on panel;
  `glReadPixels` validates GLES surface only (plane pixels invisible to it — Task 5 assert must account).
- R8 Audio path: external passthrough depends on active output route — probe DTS/E-AC3 on that route;
  M1 FFmpeg build must include decoders+resampler+encoders for transcode fallback.
- R9 HDR/DV: scope HDR10+ strip to clear HEVC path; DV P7→P8.1 needs RPU-conversion + EL-removal +
  matching `DolbyHdrInfo` verified on-device; DV→HDR10 fallback only with HDR10-compatible base layer.
- R10 **Top M1 risk (Codex, adopted): private LG C++ ABI / media-service drift across firmware** —
  Kodi already branches on a by-value→`const std::string&` signature change at webOS 11
  (`MediaPipelineWebOS.cpp:1611-1628`, independently verified). First smoke test must run under **Silo's
  own app ID in Developer Mode on the target TV**: window export, clear H.264/AAC load+feed, advancing
  FRAMEREADY PTS, visible video, clean unload — before building out the player.
- R11 Probe spec: exit 1 = invalid/wrong-ABI/graphics fail; 2 = graphics OK, media/protocol fail;
  0 = both cross-links pass + ELF ABI check. Demonstrate all three exits. (Adopted verbatim in §5.)

Disagreements with my draft: none on contract substance; R2 wording/provenance and R6 silent-failure
bug are genuine corrections; R6 mechanism recorded in `docs/kodi-reference.md` §4, wording corrected per Task 2 review (logs-but-continues, not silent).

## 5. Binding Dev instructions — Tasks 1–2

**Task 2 (docs):**
1. Re-clone `sundermann/xbmc` detached at `eb2311443987a91a762cb7b5eea17b3bb64fc7d0`; verify `HEAD`;
   if you must move the pin, update every `file:line` in `docs/kodi-reference.md` and say why.
   Never cite `xbmc/xbmc` upstream or `xbmc/platform/webos` (do not exist).
2. Keep `docs/kodi-reference.md` §10 commands green (`grep` spot-checks resolve).

**Task 1 (sysroot + probe):**
3. Target triple is **`arm-webos-linux-gnueabi` (ELF32, softfp, `/lib/ld-linux.so.3`)**. Fix plan/spec
   "aarch64" wording wherever Task 1/4/5 artifacts land; arch asserts must check `arm-webos-linux-gnueabi`
   (`-dumpmachine`, ELF header), not `aarch64`.
4. Acquire sysroot in this order, recording provenance (R2) at each step **before** unpacking/relocating:
   (a) pinned `openlgtv/buildroot-nc4` maintainer release tarball (`arm-webos-linux-gnueabi_sdk-buildroot`,
   via `sundermann/native-toolchain` release assets) — verify SHA-256 against published source, run
   `relocate-sdk.sh`, record tag/commit/defconfig/tool versions;
   (b) `webos-userland` **0.0.16** stubs (SHA512 in its Makefile) link-only, never packaged;
   (c) `webos-wayland-extensions` **v45** for `webos-shell.xml`/`webos-foreign.xml`.
   OSE/commercial SDKs are **not** an accepted primary sysroot (no `libplayerAPIs`); use only to fill a
   named missing header, recorded as such.
5. `tools/probe-sysroot.sh <sysroot>` per R11: FOUND/MISSING per check with path/reason → `probe-report.txt`;
   exit 1 graphics/ABI fail (wayland-client, wayland-egl, EGL/GLES2 headers+symbols, webos-shell XML+scanner;
   reject host resolution; C++20 compile+link with selected compiler; `-dumpmachine` + ELF check);
   exit 2 media fail (`StarfishMediaAPIs.h`, `CustomPlayer/CustomPipeline` headers, real symbol refs to
   `libplayerAPIs`/`libpf-1.0` incl. `sendSegmentEvent`, webos-foreign XML); inventory WebOSHelpers/GObject/
   AcbAPI/Luna, stub-vs-real status, SONAME/`DT_NEEDED`. Demonstrate exits 1, 2, and 0.
6. Record in `docs/kodi-reference.md` header: sysroot choice+version, probe exit codes, TV model/firmware
   (when probed), and R2 provenance table. `file` arch assert in Task 4 script must use ARM EABI5.

## 6. Open unknowns ranked (M1 spikes, exact experiments)

1. **(R10) LG C++ ABI/service drift on shipping firmware** — smoke test under Silo app ID on target TV:
   export window → Load clear H.264/AAC `BUFFERSTREAM` → Feed → advancing FRAMEREADY PTS → visible frame →
   clean Unload. Any ABI mismatch fails here, cheaply, before player work.
2. **Feed pointer lifetime** — feed packet, mutate/free source buffer immediately, compare decoded output
   vs control; determines whether M1 must copy packets at Feed.
3. **Plane z-order/punch-through** — exported video plane + GLES surface with test pattern + libass cue:
   screenshot (panel photo/`/screenshot` + plane-aware capture per R7) asserts subs above video, HUD above.
4. **Audio switch (webOS≥6?)** — probe `tv.nyx.platformCode` on target TV; then switch audio mid-play:
   assert no Unload in log, new codec audible, PTS continuous, `changeAudioCodec` failure surfaced if any.
5. **Seek flush completeness** — repeated fwd/back seeks; assert no stale frames/audio/cues, fresh
   FRAMEREADY after `setTimeToDecode` (R4/R5).
6. **DV P7→P8.1 / HDR10+ strip visuals** — Dune-DV-class fixture: RPU converted, EL removed, `DolbyHdrInfo`
   profile 8; HDR10+ file renders as HDR10 without artifacts (R9).
7. **TV capability probes** — DTS (`SupportsDTS`), E-AC3 (`SupportsEAC3`), HDR (via Luna `tv.nyx.*`,
   `WebOSTVPlatformConfig.cpp:22-124`) on the *active output route* (R8).
8. **TV Simulator verdict** (plan Task 1): does it run native IPKs + automation headlessly on Linux?
   Default assumption remains Mesa surfaceless (M2) until proven otherwise.

## 7. Risks / anti-patterns to avoid

- Do not design M1 around URL-feed or EGL-texture decode — both disproven (§3.1/§3.5).
- Do not copy Kodi's silent `changeAudioCodec` failure (§3.4) or its HDR10+ strip beyond clear HEVC (R9).
- Do not let the probe pass on host headers or wrong-arch stubs (R11): link success ≠ runtime truth (R10).
- Do not chase LG commercial/OSE SDK downloads as critical path (R2): they are not Kodi practice.
- GPL: reference freely; copied code carries GPL-2.0-or-later with attribution at copy site (spec §3).
