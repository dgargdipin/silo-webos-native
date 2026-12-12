# Kodi webOS Reference — Pin + Pipeline Contract (M0 Task 2)

Date: 2026-12-12. Author: Project Lead (ground-truth pass; Codex consult in
`docs/team-native-m0/lead-review-m0.md`).

## 0. Pin (verified, corrects plan assumptions)

| Item | Value |
|---|---|
| Source repo | `github.com/sundermann/xbmc` (fork; **not** `xbmc/xbmc` upstream — upstream `master` has no `platform/webos`, only legacy `RendererStarfish`) |
| Pinned commit | `eb2311443987a91a762cb7b5eea17b3bb64fc7d0` (`master`, 2026-07-07, "Merge PR #28519…") |
| Local clone | `/tmp/kodi-src` (sparse: `xbmc/platform xbmc/cores/VideoPlayer xbmc/windowing cmake tools/depends tools/webOS`) |
| Binary corroboration | `/tmp/kodibin/usr/palm/applications/org.xbmc.kodi/kodi-webos` — v22.90.701 (appinfo.json), ELF **32-bit ARM**, Jenkins paths `…/workspace/webos-dockerlinux_webosgles@2/…`, `-mcpu=cortex-a53 -mfloat-abi=softfp`, GCC 16.2 headers embedded. Symbols match pinned source API surface (`CMediaPipelineWebOS::FeedVideoData/FeedAudioData/Flush/SetHDR/…`, `StarfishMediaAPIs::Feed/changeAudioCodec/setHdrInfo/pushEOS`). Binary is newer than pin (Oct-2026 build artifacts); re-pin at Dev clone time and record the new hash here. |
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
  support HDR10+", `:981-982`); DV profile 7 → converted to profile 8 with EL dropped when setting on
  (`:985-991`); optional zero-Level5 (`:976`); DV removed entirely ⇒ `hdrType` downgraded to HDR10 (`:1007-1010`).
- `SetHDR` (`:1013-1088`): separate `setHdrInfo(JSON)` — `hdrType` HDR10/HLG from color-transfer
  (`ms_hdrInfoMap:102-105`), `sei{primaries×50000, whitePoint, min/maxMasteringLuminance×10000, MaxCLL/MaxFALL}`
  (key `sei`, or `mediaSei` on webOS <5), `vui{transfer,primaries,matrix,fullRange}`. **Empty SEI ⇒ return
  early and let TV self-detect** (`:1079-1083`) — root-cause guard against TV crashes on SEI-less messages.
- **Spikes (M1):** (a) DV P7 EL-drop conversion visual check (Dune DV8-class fixture, spec §6);
  (b) HDR10+ removal ⇒ HDR10 fallback acceptable?; (c) per-frame RPU/dynamic metadata — Kodi relies on
  in-stream SEI/RPU via bitstream converter, no per-packet API call seen ⇒ treat as in-band.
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

## 10. Verification commands (re-runnable by reviewer)

```bash
grep -rn "CMediaPipelineWebOS" /tmp/kodi-src/xbmc/cores/VideoPlayer/MediaPipelineWebOS.h | head
grep -n "FeedVideoData\|mediaTransportType\|changeAudioCodec\|setHdrInfo" /tmp/kodi-src/xbmc/cores/VideoPlayer/MediaPipelineWebOS.cpp
file /tmp/kodibin/usr/palm/applications/org.xbmc.kodi/kodi-webos   # ELF 32-bit ARM
```
