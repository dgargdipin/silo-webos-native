# Kodi webOS Reference — Pin + Pipeline Contract (M0 Task 2)

Date: 2026-12-12. Author: Project Lead (ground-truth pass; Codex consult in
`docs/team-native-m0/lead-review-m0.md`).

## SDK provenance (Task 1, 2026-12-12) — sysroot choice, probe exits, Simulator verdict

Sysroot order per lead review R2/§5.4 (Kodi practice first; OSE/commercial fallback only — not used):

| Item | Value |
|---|---|
| Primary sysroot (a) | `openlgtv/buildroot-nc4` release `2026.11-webos`, commit `bd3a26e446065cce2f67ba91951f20391c945839` (`2026.11.x`, 2026-12-05); asset `arm-webos-linux-gnueabi_sdk-buildroot-x86_64.tar.gz` (366,248,009 B, host x86_64; sibling `-aarch64` host asset exists), URL `https://github.com/openlgtv/buildroot-nc4/releases/download/2026.11-webos/arm-webos-linux-gnueabi_sdk-buildroot-x86_64.tar.gz`; SHA-256 `6037927d651a0ee7721337af5ee23f015cde5cfac298cd457db9d5f3df6c56f6` = GitHub API asset digest (verified with `sha256sum` before unpack). Extracted to `~/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot/`, `relocate-sdk.sh` exit 0. Compiler: Buildroot 2026.11 GCC 16.2.0, `-dumpmachine` = `arm-webos-linux-gnueabi`, `-print-sysroot` = `…/arm-webos-linux-gnueabi/sysroot`. CMake entry: SDK's own `share/buildroot/toolchainfile.cmake`, wrapped by `cmake/webos-arm.toolchain.cmake`. |
| (b) webos-userland stubs | `webos-userland-0.0.16.tar.gz` from `https://mirrors.kodi.tv/build-deps/sources/`, SHA-512 `a0f52109507d9081fd69959a920521f9ba555d2103347586f0d1da6d84440e01b014f8e01c7598bb5baa0d8e693095a93206a6fca6c4605edfa7f3cf2b3cf907` = Kodi-pinned value (`tools/depends/target/webos-userland/WEBOS-USERLAND-VERSION` @ pin `eb2311443987a91a762cb7b5eea17b3bb64fc7d0`). Downloaded/verified only — **not built or installed in Task 1**: the SDK already ships link-only EGL/GLES stubs (below). Userland remains link-only, never packaged (Kodi `Install.cmake:19-25`). |
| (c) webos-wayland-extensions | `webos-wayland-extensions-45.tar.gz`, same mirror, SHA-512 `eca01641ddc9d4300e584da511a4d677f9330eea79206011a535e67dfa87fe755f777035407be468106628af830fb330030b930a679f1013057bce2d3f7cf3fc` = Kodi pin. SDK's `usr/share/wayland-webos/webos-shell.xml` is byte-identical to v45 (SHA-256 `1f862d806f806b9bd0470a71551a6bab7a3d1a695799afa7a14c2e8989d7aa2e`); SDK `webos-foreign.xml` differs from v45 (SDK SHA-256 `55a5c884122b2a6b39bce5c918855cfcd035d9b71f68ee1a2fd47f68f45617f2` vs v45 `b0384137ebe9b961de007408a4bd43ad04ded9f2e4bf79645b4c52e67b936508`) — record/revisit if protocol generation disagrees with TV firmware. |
| Stub-vs-real (R2) | `libEGL.so.1` (8,588 B) and `libGLESv2.so.2`: **dummy stubs** — every dynsym at one address (e.g. libEGL @`0xd30`). Link-only; device supplies real lib at runtime (R10: link success ≠ runtime truth). `libplayerAPIs.so.1` (88,980 B, SONAME `libplayerAPIs.so.1`, NEEDED `libc.so.6`) and `libpf-1.0.so.1` (174,628 B) carry real symbols (`sendSegmentEvent` in libpf-1.0) but are maintainer SDK builds — TV firmware is runtime authority. `libwayland-client.so.0` real (NEEDED libffi/librt/libm/libpthread/libc). |
| Probe (`tools/probe-sysroot.sh`, R11) | exit **1** vs empty sysroot (fail1=14); exit **2** vs graphics-only hardlink copy of the sysroot with media headers/libs removed (fail2=6: StarfishMediaAPIs/customplayer/custompipeline/libplayerAPIs/libpf-1.0/sendSegmentEvent); exit **0** vs real SDK (C++20 compile+link → `ELF 32-bit LSB executable, ARM, EABI5 … interpreter /lib/ld-linux.so.3`). |
| TV model/firmware | Not probed — no device interaction in M0 (lead constraint). Pending M1 on-TV smoke under Silo app ID (R10). |
| Chosen `SYSROOT` | `~/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot/arm-webos-linux-gnueabi/sysroot` (env/override: `WEBOS_SDK_ROOT`). |

**webOS TV Simulator verdict (Task 1 Step 3; LG docs checked 2026-12-12): NOT a candidate harness for this port.**
`simulator-introduction` (webostv.developer.lge.com/develop/tools/): "**Native apps are not supported (only web apps are supported)**"; video/audio specs differ from real TVs, no DRM/mediaOption, some Luna/webOSSystem APIs unsupported. `simulator-installation`: runs on Windows 7+ (64-bit), Linux Ubuntu (16.04+ incl. 24 for webOS TV 26 Simulator; 16.04–22.04 for 25; 16.04–20.04 for ≤24/6.0), macOS — so platform is not the blocker, native-IPK support is. `simulator-dev-guide` documents only GUI menu/RCU launching plus `ares-launch` for web apps; no headless automation/screenshot hooks documented. **Do not install on this Linux box or the Windows laptop for Silo purposes.** Mesa surfaceless remains the M2 harness (lead §6.8 default). Resource Monitor (`resource-monitor-introduction`): GUI real-time resource graphs — M5 manual baselines only; programmatic RSS stays primary via debug API. Beanviser deprecated (tools index).

## 0. Pin (verified, corrects plan assumptions)

| Item | Value |
|---|---|
| Source repo | `github.com/sundermann/xbmc` (fork; **not** `xbmc/xbmc` upstream — upstream `master` has no `platform/webos`, only legacy `RendererStarfish`) |
| Pinned commit | `eb2311443987a91a762cb7b5eea17b3bb64fc7d0` (`master`, 2026-07-07, "Merge PR #28519…") |
| Local clone | `/tmp/kodi-src` (sparse: `xbmc/platform xbmc/cores/VideoPlayer xbmc/windowing cmake tools/depends tools/webOS`) |
| Binary corroboration | `/tmp/kodibin/usr/palm/applications/org.xbmc.kodi/kodi-webos` — v22.90.701 (appinfo.json), ELF **32-bit ARM**, Jenkins paths `…/workspace/webos-dockerlinux_webosgles@2/…`, `-mcpu=cortex-a53 -mfloat-abi=softfp`, GCC 16.2 headers embedded. Symbols match pinned source API surface (`CMediaPipelineWebOS::FeedVideoData/FeedAudioData/Flush/SetHDR/…`, `StarfishMediaAPIs::Feed/changeAudioCodec/setHdrInfo/pushEOS`). Binary is newer than pin (Oct-2026 build artifacts); pin stays fixed at `eb2311443987a91a762cb7b5eea17b3bb64fc7d0` regardless (lead-review §5.1) — do not re-pin silently. |
| webOS layout (**not** `xbmc/platform/webos`) | `xbmc/platform/linux/{PlatformWebOS,WebOSTVPlatformConfig,AppParamParserWebOS}.*`, `xbmc/cores/VideoPlayer/{MediaPipelineWebOS,VideoPlayerWebOS,VideoPlayerVideoWebOS,VideoPlayerAudioWebOS}.*`, `xbmc/windowing/wayland/{WinSystemWaylandWebOS,SeatWebOS,ShellSurfaceWebOSShell,OSScreenSaverWebOS}.*`, `cmake/platform/linux/webos.cmake`, `tools/depends/target/webos-{userland,wayland-extensions}`, `tools/webOS/{packaging,verify-symbols.sh}` |
| Target triple (**not aarch64**) | `arm-webos-linux-gnueabi` — `tools/depends/README.md:55-56`, binary strings. 32-bit Cortex-A53, softfp. Spec/plan "aarch64" wording is superseded by this pin (see lead review). |
| License | GPL-2.0-or-later (file headers, e.g. `MediaPipelineWebOS.h:1-7`). Any copied code carries GPL obligations (spec §3). |

All citations below are `file:line` in the pinned tree.

## 1. Feed mode — **proven: demuxed elementary packets, never URL/file**

- `Load()` builds a JSON payload with `mediaTransportType:"BUFFERSTREAM"`, `format:"RAW"`,
  `provider:<package>`, `seekMode:"keep-rate"`, `esInfo{seperatedPTS,ptsToDecode,videoWidth/Height/Fps}`
  (`MediaPipelineWebOS.cpp:673-695`) and calls `m_mediaAPIs->Load(payload, PlayerCallback, this)`
  (`:728-731`). The "Load" argument is that descriptor, **not** a URL.
- Video packets: `FeedVideoData` (`:1130`) → optional bitstream conversion (`:1158-1176`) →
  `m_mediaAPIs->Feed({"bufferAddr":"<hex ptr>","bufferSize":N,"pts":<ns>,"esData":1})` (`:1216-1228`).
  Returns `"Ok"`/`"BufferFull"` strings; `BufferFull` ⇒ caller re-queues (`Process():1376-1382`).
- Audio packets: same shape with `esData:2` (`FeedAudioData:1090-1114`).
- Backpressure: feed-ahead capped at 1.6 s (`MAX_FEED_AHEAD_TIME`, `:77`, checked `:1106-1107`, `:1212-1213`).
- **Spike (M1):** packet lifetime — Kodi passes a raw pointer and never copies in its own code, so
  `StarfishMediaAPIs::Feed` must consume/copy synchronously. Experiment: feed packet, immediately
  overwrite/free its buffer, assert decoded output unchanged vs. control.

## 2. Clock ownership — **proven: pipeline owns presentation clock**

- `PF_EVENT_TYPE_FRAMEREADY` callback sets `m_pts = numValue` (ns), calls `ProcessOverlays(pts)`,
  `AddVideoPicture`, and `m_clock.Discontinuity(pts)` (`:1644-1656`). Kodi's `CDVDClock` is *corrected*
  to the pipeline, never the source. `m_clock.UpdateFramerate(fps)` at load (`:744`).
- Subtitles are clocked by this same pipeline PTS: `ProcessOverlays(pts)` filters overlays by
  `iPTSStartTime/StopTime − subtitleDelay` and hands them to `RenderManager` (`:1247-1289`).
  This is exactly spec §5's "libass overlay clocked by demux PTS" — with pipeline PTS as the realization.
- Load-completed: pipeline `Play()` + spawn audio thread (`:1667-1691`); playing: synthetic
  `PLAYER_STARTED` for both A/V (`:1700-1714`).

## 3. Seek / flush — **proven mechanism**

- `Flush(sync)` (`:423-440`): worker-gate locks both threads, `m_mediaAPIs->flush()`, drains Kodi
  A/V queues, `m_bitstream->ResetStartDecode()`, resets fed-PTS/`m_started`, sets `m_flushed`.
  (The `sync` arg is unused — flush is effectively synchronous under the gates.)
- First video packet after flush (`:1178-1210`): `setTimeToDecode({"position":pts})`; on failure and
  webOS < 11 falls back to `CustomPipeline::loadSpi_getInfo` + `setContentInfo(MEDIA_CUSTOM_SRC_TYPE_ES)`
  with `ptsToDecode`; then `pipeline->sendSegmentEvent()`, `m_pts = pts`, synthetic `PLAYER_STARTED`.
- Demuxer seek itself is Kodi-side (AVIO seek to keyframe); pipeline only needs flush + decode-time reset.
- **Spike (M1):** whether `flush()` fully discards pipeline-internal frames on our webOS version —
  seek-to-timestamp assert via `/state` current-cue/PTS (spec §6 media matrix).

## 4. Audio switch without restart — **proven iff webOS ≥ 6**

- `OpenAudioStream` when already loaded and `m_webOSVersion >= 6`: `changeAudioCodec(codecName, optInfoJSON)`
  + `FlushAudioMessages()` only — **no unload** (`:297-339`, call at `:318`).
- webOS < 6: full `Unload(true)` + recreate `StarfishMediaAPIs` (`:338-342`) = restart.
- Video analog: same codec+HDR ⇒ no unload, just bitstream reconvert (`:358-381`); different codec ⇒ unload (`:383-388`).
- **Action:** probe TV webOS version in M0; if ≥6 (expected), no-restart track switch — the anti-goal killer
  in spec §2 — is architecturally available. Verify on-TV in M1 (switch audio mid-play, assert no
  `Unload` in log + continuous PTS).

## 5. Video plane vs EGL texture — **proven: exported video plane**

- `CWinSystemWaylandWebOS::CreateNewWindow` exports the main Wayland surface as a `video_object`
  via `webos_foreign`, receiving a `window_id` (`WinSystemWaylandWebOS.cpp:91-112`).
- `Load()` passes `option.windowId = GetExportedWindowName()` when supported (`MediaPipelineWebOS.cpp:630-633`);
  `SetExportedWindow` sets crop regions orig/src/dest (`WinSystemWaylandWebOS.cpp:123-145`).
- Fallback (no foreign surface): ACB path `AcbAPI_initialize(PLAYER_TYPE_MSE, getenv("APPID"), …)` (`:634-649`).
- Decoded frames never become EGL textures in this path: `FRAMEREADY` only updates a RECYCLED
  `CStarfishVideoBuffer` picture for Kodi's overlay pipeline (`:1644-1655`); the pipeline composites
  video onto the exported plane itself. UI + libass overlays render via GLES `RenderManager` on the
  normal Wayland surface (`ProcessOverlays:1282-1288`).
- GUI surface is 1080p even on 4K panels; supported video resolution patched to 4K (`WinSystemWaylandWebOS.cpp:211-234`).
- **Spike (M1):** z-order/punch-through of exported plane vs our EGL surface (subs above video,
  HUD above subs) — screenshot assert in spec §6.

## 6. Audio path — **proven: passthrough, else FFmpeg transcode to AC3/EAC3**

- Codec map (`:85-100`): video VP8/VP9/H264/HEVC/AV1 (+AVS/CAVS→H264); audio AC3/EAC3/AC4/Opus/MP3/AAC/AAC_LATM.
  DTS added only if `WebOSTVPlatformConfig::SupportsDTS()` (`:206-207`), as `DTSE`/`DTSX` per profile (`:940-948`).
  H.264 High-10 rejected (`Supports:271-277`). EAC3 Atmos ⇒ `contents["immersive"]="ATMOS"` (`:670-671`).
- `SetupAudio` (`:850-954`): if codec supported **and** passthrough allowed (setting or crypto session),
  elementary packets go straight to pipeline (`esData:2`). Otherwise FFmpeg-decode →
  resample → `CAEEncoderFFmpeg` encode to AC3 (or AC3 PLUS if TV `SupportsEAC3()`), fed as encoded packets
  (`ProcessAudio` transcode loop `:1430-1570`, encode at `:1548`, `FeedAudioData:1551`).
  Encrypted+unsupported ⇒ hard fail, never transcode (`:871-875`).
- DRC: `SetDynamicRangeCompression` only adjusts the transcoder's `CAELimiter` (`:1346-1349`) — passthrough
  audio cannot get DRC. Accepted limitation; note in M1 matrix.

## 7. HDR / Dolby Vision — **proven (with deliberate lossy choices to re-decide)**

- Load: if DV, `contents.DolbyHdrInfo{encryptionType,profileId,trackType:dual|single}` (`:622-626`).
- Bitstream converter (`SetupBitstreamConverter:956-1011`): **HDR10+ SEI always removed** ("webOS doesn't
  support HDR10+", `:976-977`); DV profile 7 → converted to profile 8 with EL dropped when setting on
  (`:985-991`); optional zero-Level5 (`:976`); DV removed entirely ⇒ `hdrType` downgraded to HDR10 (`:1007-1010`).
- `SetHDR` (`:1013-1088`): separate `setHdrInfo(JSON)` — `hdrType` HDR10/HLG from color-transfer
  (`ms_hdrInfoMap:102-105`), `sei{primaries×50000, whitePoint, min/maxMasteringLuminance×10000, MaxCLL/MaxFALL}`
  (key `sei`, or `mediaSei` on webOS <5), `vui{transfer,primaries,matrix,fullRange}`. **Empty SEI ⇒ return
  early and let TV self-detect** (`:1071-1072`) — root-cause guard against TV crashes on SEI-less messages.
- **Spikes (M1):** (a) DV P7 EL-drop conversion visual check (Dune DV8-class fixture, spec §6);
  (b) HDR10+ removal ⇒ HDR10 fallback acceptable?; (c) per-frame RPU/dynamic metadata — **inferred only, not proven** (no per-packet API call seen in Kodi source ⇒ treat as in-band) → M1 spike must confirm on-TV.
- Display: `IsHDRDisplay() ⇒ WebOSTVPlatformConfig::SupportsHDR()` (`WinSystemWaylandWebOS.cpp:245-248`).

## 8. Sysroot (Task 1 input; ruling in lead review §5)

Kodi practice, in order:
1. **Toolchain sysroot** `$TOOLCHAIN/$HOST/sysroot` = `arm-webos-linux-gnueabi_sdk-buildroot`
   (`cmake/platform/linux/webos.cmake:14`, `tools/depends/README.md:55-56`); supplies
   `PlayerAPIs>=1.0.0 PlayerFactory>=1.0.0 WebOSHelpers>=2.0.0 AcbAPI GObject` (`webos.cmake:7`),
   headers `starfish-media-pipeline/StarfishMediaAPIs.h` (`MediaPipelineWebOS.h:18`),
   `player-factory/custom{player,pipeline}.hpp`, `appswitching-control-block/AcbAPI.h`
   (`MediaPipelineWebOS.cpp:47-50`). Public source of this exact tarball: openlgtv/buildroot-nc4
   unofficial NDK (mirrored at `sundermann/native-toolchain`; built toolchain `c10476a…` `main`).
   Install = extract + `relocate-sdk.sh`; CMake via its `…/share/buildroot/toolchainfile.cmake`.
2. **webos-userland 0.0.16** stubs (`tools/depends/target/webos-userland/`, SHA512 pinned in its
   Makefile) for device libs **not in the toolchain** (EGL etc.): link-time search only, never packaged
   (`cmake/scripts/webos/Install.cmake:19-25`).
3. **webos-wayland-extensions v45** for `webos-shell.xml`/`webos-foreign.xml` protocol generation
   (`tools/depends/target/webos-wayland-extensions/Makefile`).
4. Packaging copies `$TOOLCHAIN/$HOST/sysroot/lib/libatomic.so.1`, `libcrypt.so.1`, `libAcbAPI.so.1`,
   gst-plugin-scanner (`Install.cmake:31-48`); `appinfo.json` type `native`, `nativeLifeCycleInterfaceVersion:2`,
   `requiredMemory:500` (`tools/webOS/packaging/appinfo.json.in`) — matches the extracted binary exactly.
5. OSE SDK / LG commercial SDK: **not** Kodi practice and contain no `libplayerAPIs` — rejected as primary
   sysroot (lead review ruling R2). LG's current tools page offers no standalone *C++ TV* native SDK
   (Codex correction: an LG Flutter-specific NDK exists, but it is not a sysroot for this port).
   Note also: the buildroot-nc4 SDK may itself ship userland stubs (`libplayerAPIs`, `libpf-1.0`) — probe
   must record stub-vs-real per library (R2/R11). The `libAcbAPI.so.1` Kodi packages is a CMake-built
   empty dummy lib on webOS 5+ (`cmake/modules/FindAcbAPI.cmake:34-43`), not a device library.

## 9. Subtitle/libass path (for M1)

`CDVDSubtitlesLibass` (`DVDSubtitlesLibass.cpp:56-68,403-407`, `ass_render_frame`) produces overlays consumed
via `DVDOverlayContainer` → `ProcessOverlays` (above). Image subs (PGS/VobSub) go through the same overlay
container as bitmap overlays. Single clock: pipeline PTS (§2).

## 10. M0 final status + M1 follow-ups (Task 8 gate, 2026-12-12)

Status at `9189c04`: all 7 contract answers above stand as `proven` (source-level).
Fresh Task 8 reruns: probe exit 0 vs real SDK (exit 1 vs empty re-run; exit 2 per
Task 1), FFmpeg/libass full `FORCE_REBUILD=1` cross rebuild 163 s with arch asserts
PASS in both archives, leak gate PASS, hello-frame `tv_assert_frame.py` PASS on-TV
with the HEAD IPK. Target TV firmware: **webOS TV 10.3.1** (`/etc/os-release` via
novacom); model + `tv.nyx.platformCode` not yet captured (`luna-send` denied in
novacom shell) — M1 R10 carry. EGL/GLES/Wayland runtime on-TV is now proven for the
hello frame (clears the stub-runtime risk for those entry points only; player libs
under Silo's app ID remain the unproven R10 surface). Freetype/fontconfig shared
runtime still unproven on firmware (M1-before-libass-cue-test carry).

Codex Lead consult (CONDITIONAL-GO; raw in `docs/team-native-m0/codex-m1-consult-raw.md`)
— binding M1 follow-ups folded in here:

- **Feed design locked:** FFmpeg demux → elementary packets → Starfish `BUFFERSTREAM`
  (§1 shape). No pipeline-managed URL/file path without a fresh Lead ruling + owner
  decision. First adapter must include packet ownership rules: final bytes (incl.
  bitstream-converted) immutable + address-stable; on `BufferFull` retain the
  identical packet/PTS/stream at queue head and retry without advancing or spinning;
  bounded queue bytes/feed-ahead propagated to demux; buffer release only at a
  validated consumption boundary (retain through teardown for the first fixture;
  retain-until-unload in production fails the bounded-memory requirement).
- **Spike order (one change from lead-review §6):** route/capability probes move
  ahead of the audio-switch spike they qualify. Order: (1) R10 ABI smoke under Silo
  app ID (windowId → Load clear H.264/AAC → Feed → advancing fresh FRAMEREADY PTS →
  visible → clean unload, asserted via `/state`); (2) packet lifetime + `BufferFull`;
  (3) clock + plane z-order (video < subs < HUD; `/screenshot` sees GLES only);
  (4) route capability (`tv.nyx.platformCode`, DTS/E-AC3/HDR on the active route)
  then no-restart audio switch incl. surfaced `changeAudioCodec` failure;
  (5) seek/flush with fresh post-reset callback (seeded PTS does not count);
  (6) HDR/DV P7→P8.1 + HDR10+ strip (owner acceptance) + dynamic-metadata check.
- **Carries:** TV model/`platformCode` capture at R10 kickoff; player-lib SONAME/
  symbol-version + webOS-11 signature audit (`-static-libstdc++` stays for the app,
  player libs audited independently); freetype/fontconfig on-device exercise before
  the first libass cue (bundle static or package shared libs if firmware lacks them);
  Luna lifecycle (launch/relaunch/suspend/resume/teardown incl. buffer/callback/plane
  release) exercised in M1 playback. Owner panel eyeball of the M0 hello frame is an
  owner gate item, not yet recorded.

## 11. Verification commands (re-runnable by reviewer)

```bash
git clone --filter=blob:none --sparse https://github.com/sundermann/xbmc /tmp/kodi-src && cd /tmp/kodi-src && git checkout eb2311443987a91a762cb7b5eea17b3bb64fc7d0 && git sparse-checkout set xbmc/platform xbmc/cores/VideoPlayer xbmc/windowing cmake tools/depends tools/webOS
grep -rn "CMediaPipelineWebOS" /tmp/kodi-src/xbmc/cores/VideoPlayer/MediaPipelineWebOS.h | head
grep -n "FeedVideoData\|mediaTransportType\|changeAudioCodec\|setHdrInfo" /tmp/kodi-src/xbmc/cores/VideoPlayer/MediaPipelineWebOS.cpp
file /tmp/kodibin/usr/palm/applications/org.xbmc.kodi/kodi-webos   # ELF 32-bit ARM
```

## 12. Kodi unit-test inventory (Phase 5, pin eb2311443987)

Provenance: sparse clone `/tmp/kodi-src` (sundermann/xbmc @ eb23114 per §11).
Adapted code is GPL-2.0-or-later (Kodi file headers); each port carries an
`Adapted from Kodi ... (GPL-2.0-or-later, ... @ eb23114)` attribution in-source.

| Kodi test | Disposition | Silo home |
|---|---|---|
| `xbmc/utils/test/TestStreamUtils.cpp` (GetCodecPriority) | ADAPTED | `audioCodecPriority()` + test_load_payload.cpp |
| `xbmc/cores/VideoPlayer/DVDDemuxers/test/TestDVDDemuxUtils.cpp` (LoadChapters) | ADAPTED | `loadChapters()` + test_demuxer.cpp |
| `xbmc/utils/BitstreamConverter.{cpp,h}` (no dedicated unit test in pin) | logic ADAPTED, test AUTHORED | `stripHevcHdr10PlusSei()` + test_bitstream.cpp (synthetic) |
| `xbmc/cores/VideoPlayer/test/TestVideoPlayer.cpp` | COUPLED — needs full VideoPlayer app/player state; not portable to host unit harness | on-TV spike modes instead |
| `xbmc/utils/test/Test*.cpp` (Variant, RingBuffer, etc.) | COUPLED/irrelevant — Kodi framework types, not this port's surfaces | — |
| DVDSubtitles tests (none present in sparse set at pin) | N/A at pin | subtitle_decoder tested via authored test_subtitle_decoder.cpp |

Sparse-expand note: to re-verify, add `xbmc/cores/VideoPlayer/DVDDemuxers/test xbmc/utils/test` — the two adapted cases above are already materialized in /tmp/kodi-src.
