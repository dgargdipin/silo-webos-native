# Progress — silo-webos-native

## M0 — Toolchain spike

### 2026-12-12 — Lead review Tasks 1–2 (Project Lead consult)
- Ground truth verified by Lead (not delegated): Kodi webOS source is fork
  `sundermann/xbmc@eb2311443987a91a762cb7b5eea17b3bb64fc7d0` (sparse clone `/tmp/kodi-src`);
  upstream `xbmc/xbmc` has no `platform/webos`. Layout: `platform/linux/*WebOS*`,
  `cores/VideoPlayer/*WebOS*`, `windowing/wayland/*WebOS*`.
- **Corrections to plan/spec assumptions:** target triple is `arm-webos-linux-gnueabi`
  (32-bit Cortex-A53 softfp), **not aarch64**; sysroot primary is the buildroot-nc4
  unofficial NDK tarball (Kodi practice), not OSE/commercial SDK.
- Task 2 contract answered with file:line citations in `docs/kodi-reference.md`:
  elementary-packet feed (proven), pipeline-owned clock (proven), flush+setTimeToDecode
  seek (proven), no-restart audio switch iff webOS≥6 (proven, Kodi silent-fail bug noted),
  exported video plane (proven), passthrough/transcode audio (proven), HDR/DV handling
  with HDR10+ strip + DV P7→P8 (proven mechanism, visual spike in M1).
- Codex Lead consult run read-only (`codex exec -m gpt-6.2-sol`, xhigh): rulings R1–R11
  adopted, incl. top risk = LG private C++ ABI drift across firmware (smoke-test first
  under Silo app ID on target TV) and exact Task 1 probe exit-code spec (1/2/0).
  Full rulings: `docs/team-native-m0/lead-review-m0.md` §4.
- Binding Dev instructions (Tasks 1–2): lead-review §5. Docs-only commit; no device
  interaction, no app builds.

### 2026-12-12 — Task 1: repo skeleton + sysroot probe
- `tools/probe-sysroot.sh` (R11 exits 1/2/0) demonstrated: exit 1 vs empty sysroot,
  exit 2 vs graphics-only sysroot copy (media missing), exit 0 vs real SDK
  (C++20 compile+link → ELF32 ARM EABI5, interpreter `/lib/ld-linux.so.3`).
- Sysroot: `openlgtv/buildroot-nc4` `2026.11-webos` (`bd3a26e…`) x86_64 tarball,
  SHA-256 verified vs GitHub API digest, extracted to `~/webos-sdk/…`,
  `relocate-sdk.sh` OK. GCC 16.2.0, `-dumpmachine arm-webos-linux-gnueabi`.
  Full R2 provenance + stub-vs-real table: `docs/kodi-reference.md` SDK section.
  SDK EGL/GLESv2 are dummy stubs (link-only); libplayerAPIs/libpf-1.0 FOUND with
  `sendSegmentEvent` — no M1 sysroot blocker. TV firmware remains runtime authority (R10).
- `cmake/webos-arm.toolchain.cmake` (aarch64 name superseded per Lead §5.3) wraps the
  SDK Buildroot toolchainfile; cross-configure with SDK cmake+ninja passes.
- Simulator verdict: native apps NOT supported (web apps only) → not an M2 harness;
  Mesa surfaceless stands. Resource Monitor noted for M5 manual baselines only.
- webos-userland 0.0.16 + webos-wayland-extensions v45 tarballs SHA-512-verified vs
  Kodi pin, recorded link-only/not-installed (SDK already ships equivalents).

### 2026-12-12 — M0 exit record (Task 8 gate, base 9189c04)

Fresh re-runs this session (no silent carry-over; every line below re-evidenced):

- **Sysroot chosen + version** — `openlgtv/buildroot-nc4` `2026.11-webos`
  (`bd3a26e446065cce2f67ba91951f20391c945839`), x86_64 asset, SHA-256
  `6037927d…f6` = GitHub API digest, GCC 16.2.0, triple `arm-webos-linux-gnueabi`
  (ELF32 ARM EABI5, not aarch64). Full provenance: `docs/kodi-reference.md` SDK section.
- **Probe exit codes** — fresh: exit **0** vs real SDK (`RESULT exit=0 fail1=0 fail2=0`,
  C++20 compile+link → ELF32 ARM `/lib/ld-linux.so.3`); exit **1** vs empty dir
  (`fail1=14`) re-run fresh. Exit **2** (graphics-only copy, `fail2=6`) is cited to
  the Task 1 artifact, **not re-demonstrated at Task 8** (chosen disposition):
  hardlink copy `/tmp/t1-gfxonly/sysroot` with media libs removed probed
  `RESULT exit=2 fail1=0 fail2=6` (task-1-report.md Step 4).
- **Pipeline contract — 7 answers** — all recorded `proven` with file:line in
  `docs/kodi-reference.md` §§1–7 (feed, clock, seek/flush, audio switch iff webOS≥6,
  exported plane, passthrough/transcode, HDR/DV). Runtime residue is named M1 spikes
  (packet lifetime, z-order, flush completeness, DV visuals), not M0 unknowns.
- **FFmpeg/libass reproducible** — fresh: stamp-skip hit in **<1 s** (0 s elapsed);
  then `FORCE_REBUILD=1` **full clean cross rebuild in 163 s** (ccache warm; all four
  pinned tarballs SHA-512-verified, arch assertion PASS on `libavformat.a` +
  `libass.a` members = ELF32 ARM EABI5, stamp rewritten). Cross `silo` rebuild green
  from the rebuilt libs (ELF32 ARM, no libstdc++ NEEDED).
- **Hello frame screenshot path** — fresh on-TV with current HEAD (`9189c04`) IPK
  (507,164 B, SHA-256 `66a76a65…63`): scp → laptop `ares-install -d tv` Success →
  flag+token+lan files via novacom → `ares-launch` → tunnel 1997→TV:9999 → plain
  `SILO_DEBUG_TOKEN=t6token python3 tools/tv_assert_frame.py` **PASS**
  (`/state` frames advancing, 1920×1080, center (960,540) RGB(18,52,86), 8,296,178 B
  PNG). App closed, flag files removed after.
  PNG path: `tools/tv_assert_frame.py` retains the PNG in memory only (fetches
  `GET /screenshot`, decodes in-process, writes no file); a retained capture of the
  same size/dimensions exists at `/tmp/tv-screenshot.png` (1920×1080, 8,296,178 B,
  2026-12-12).
  `ares-log` sub-condition **dispositioned, not waived**: Codex's hello-frame
  CONDITIONAL-GO also required retained `ares-log` FFmpeg output; `ares-log` is
  unsupported under the laptop `tv` profile (T5), so the same on-device stdout was
  captured via novacom running the installed binary — `silo <ver>` +
  `8.1.2-silo-m0` FFmpeg line retained in task-5-report.md (Step 4).
- **Debug gating tests green** — host suite: doctest **10 cases / 64 assertions**
  (incl. env-negative, LAN-socket, screenshot-generation, stop-drain), ctest 1/1 PASS;
  binary prints `silo 9189c04` + `8.1.2-silo-m0`.
- **Codex QA closeout sub-list (`codex-m1-consult-raw.md:20`) — dispositioned vs T6**
  (task-6-report.md incl. parent on-TV verification addendum + fix-round-1 host tests):
  flag-without-token → host `flag without token -> not started (fail closed)`
  (`test_debugapi_gating.cpp:130`); on-TV no-flag → not listening (T6 Step 4.1,
  parent addendum). Missing/wrong auth → host 401s + on-TV `Bearer wrong` →
  `401 {"error":"bad token"}` and no-token → 401 (T6 Step 4.3; parent addendum wrong → 401).
  Per-boot token → token is never baked into the IPK: `debugapi.token` file written
  fresh for the launch session (`t6token`, listed via novacom, removed after) and
  read at server start; no TV-reboot rotation run is recorded in the T6 reports.
  Loopback default → on-TV `/proc/net/tcp` `127.0.0.1:9999` listen and tunnel
  refused without the LAN flag (T6 Step 4.2). LAN opt-in → `debugapi.lan` touched →
  LAN bind, tunnel 200s (T6 Step 4.3); host non-loopback socket test (fix round 1).
  `/input`→`/state.log` → `POST /input {"key":"enter"}` 200, then `/state` log
  contains `input: enter` (T6 Step 4.3; parent addendum `/input` 200).
- **Leak gate green** — fresh `tools/run-leak-gate.sh` exit **0**: ASan/UBSan/LSan
  ctest PASS + Valgrind `All heap blocks were freed`, `ERROR SUMMARY: 0 errors` →
  `LEAK GATE PASS` (planted-leak negative proven at Task 7, exits 8/99).
- **TV webOS version** — **webOS TV 10.3.1** (`/etc/os-release` via novacom on the
  target at 192.168.1.13; kernel `LGwebOSTV 5.4.268-329.ptl4tv.5`). Model and
  `tv.nyx.platformCode` NOT obtained (`luna-send` permission-denied in novacom shell)
  — carried to M1 R10 kickoff, needs explicit owner waiver to close M0 without them
  (Codex carry item).
- **OpenWiki** — M2 deliverable (spec §9), carried by design, not an M0 miss.
- **Parity checklist** — all §8 product items remain unchecked (M0 proves infra only);
  M0-infra items evidenced above but left unchecked pending owner gate decision
  (PM framing §2). Zero §8 items earned at M0.

- **Lead consult (Codex, prompt-constrained, 2026-12-12)** —
  `codex exec --dangerously-bypass-approvals-and-sandbox -m gpt-6.2-sol -c model_reasoning_effort='"xhigh"'`
  (prescribed form carries the bypass flag; the read-only constraint was the
  prompt — self-contained read-only ask, `-o` output file only; Codex edited
  nothing and ran no tests/builds, per task-8-report.md):
  **CONDITIONAL-GO — M0 stays open pending gate evidence or an explicit owner waiver**
  (fresh Task 8 reruns above supply most of the named evidence; owner panel eyeball of
  the hello frame and the model/platformCode capture remain owner-side items).
  Raw: `docs/team-native-m0/codex-m1-consult-raw.md`. Binding M1 rulings: FFmpeg
  demux → elementary-packet Feed into Starfish `BUFFERSTREAM` (no URL path without a
  fresh Lead ruling + owner decision); packet ownership/backpressure required in the
  first adapter (immutable address-stable bytes, identical-packet retry on
  `BufferFull`, bounded queues); spike order R10 ABI smoke → packet lifetime →
  clock/z-order → route-capability-then-audio-switch → seek/flush → HDR/DV, each gated
  via `/state` cue/track/PTS asserts. Folded into `docs/kodi-reference.md` §10.

**M0 waiver table (OWNER SIGNED 2026-12-12 — M0 CLOSED with waivers (i)–(iii) carried to M1 per table below):** every executable Task 8
rerun PASSes. Any waiver must name criterion, impact, follow-up owner, and
milestone (`codex-m1-consult-raw.md:21`):

| # | Criterion (unmet) | Impact | Owner + action | Milestone / acceptance |
|---|---|---|---|---|
| (i) | Owner panel confirmation of hello frame — expected color + version text seen on the panel (Codex hello-frame CONDITIONAL-GO, raw:11) | Readback pixel is proven programmatically (RGB(18,52,86) @ (960,540)); panel-visible color/text is unconfirmed, so a compositor/display-side discrepancy would go undetected | **Owner**: launch on the TV, eyeball the panel, record the verdict (date + observed color/text) in this record | M0 owner gate: accepted when the owner verdict is recorded here at sign-off; if deferred, no later than the M1 R10 panel check |
| (ii) | TV model + `tv.nyx.platformCode` capture tied to the frame run (Codex closeout, raw:20 + carry table); webOS 10.3.1 exact version/firmware IS recorded above | firmware-dependent branches (e.g. webOS≥6 no-restart audio switch) cannot be asserted against this TV; firmware behavior is unattributed to a model | **Dev (Platform)**: at M1 R10 kickoff capture model (Settings/novacom) + `tv.nyx.platformCode` via a permitted Luna path (novacom `luna-send` was permission-denied at T8); record both here | M1 R10 kickoff: accepted when model + `platformCode` are recorded before any firmware-dependent branch is applied |
| (iii) | Native lifecycle inventory — packaging type, launch/relaunch parameters, suspend/resume expectations (Codex closeout, raw:21) | Suspend/resume/relaunch under Silo's app ID is unexercised: exported-plane/feed-buffer/callback release on suspend and resume behavior are unknown | **Platform Dev + QA**: write the inventory and exercise launch/relaunch/suspend/resume/teardown in M1 playback, incl. buffer/callback/plane release | M1 playback lifecycle spike: accepted when the inventory is recorded and the cycle passes `/state` counter assertions with no leaked plane |

**Pending sign-offs (listed, not omitted):** owner verdict on the waiver table
above — RECORDED: owner waived 2026-12-12 (chat instruction "yeah waive it"), items (i)–(iii) carry to M1 as tabled; Lead post-diff review of this record — satisfied by M0 final whole-branch review (bede5b7f) + fix-wave re-review (5c86a3b2 APPROVED). **Bug-ledger disposition:** none
open — no separate bug-ledger file exists in the repo; M0 defects found en route
were fixed in-task (T5 exec-bit/`GLIBCXX_3.4.32`, T6 env-enablement) and none are
carried open. No silent carry-over: if the owner does not sign the waiver, M0
remains open per Codex/pm-framing.

### 2026-12-12 — Final-review fix wave (addendum to M0 exit record)

Whole-branch final review (base `3906b03`) raised two Important findings;
both fixed in this wave (commit `fix: consume libass/avformat in link +
vendoring manifest/README (final review)`):

- **Important-1 — libass/avformat now consumed in the final link.**
  `src/main.cpp` calls `avformat_version()` (libavformat) alongside
  `av_version_info()` and `ass_library_version()` (libass) — on the host
  demo path and in the webOS hello-frame text — guarded by
  `SILO_HAVE_FFMPEG` / new `SILO_HAVE_LIBASS` (set by CMake when the
  Find modules locate the static archives). Note on naming: the brief
  said `ass_version()`; libass 0.17.3's actual API symbol is
  `ass_library_version()` (`third_party/libass/include/ass/ass.h:205`,
  `T ass_library_version` in `libass.a`) — there is no `ass_version`
  symbol, so the real API is called. Cross builds now **FATAL_ERROR**
  when FFmpeg or libass is not found (`CMakeLists.txt`, cross =
  `CMAKE_CROSSCOMPILING OR CMAKE_SYSROOT`); host builds stay
  warning-only (Task 3/4 behavior). Evidence (fresh cross rebuild,
  SDK CMake/Ninja, Release, exit 0 — FATAL path not triggered):
  `arm-webos-linux-gnueabi-nm build/silo` →
  `00058ad8 T ass_library_version`, `00057a28 T avformat_version`
  (plus `av_version_info`); `readelf -W -s` .symtab shows both as
  `FUNC GLOBAL DEFAULT` (static archives, so absent from .dynsym as
  expected); `readelf -r` on `main.cpp.o` shows `R_ARM_CALL`
  relocations to both symbols from both call sites. FATAL path proven
  in a scratch copy without `third_party/{ffmpeg,libass}`: cross
  configure exits 1 with `CMake Error at CMakeLists.txt:68 (message):
  FFmpeg not found for cross build — run tools/build-ffmpeg.sh`.
  Host demo path proven by running `build-host/silo`:
  `silo 3906b03-dirty` / `8.1.2-silo-m0` / `avformat 4066406` /
  `libass 24129536`.
- **Important-2 — pins + clean-checkout recipe committed.**
  New `README.md` (repo root): SDK install (openlgtv/buildroot-nc4
  `2026.11-webos` asset + SHA-256, `relocate-sdk.sh`) → `tools/probe-sysroot.sh`
  → `tools/build-ffmpeg.sh` (cross) → cross CMake configure/build →
  `/tmp/silo-pkg` staging (per `tools/package-ipk.sh` header:
  `silo`+x, `appinfo.json`, `package.json`, icons, `lib/libatomic.so.1`
  from the SDK) → `tools/package-ipk.sh`; host path:
  `tools/host-build.sh` + `tools/run-leak-gate.sh` (+ optional
  `build-ffmpeg.sh --host`). Recipe executed end-to-end this wave:
  staging + `package-ipk.sh` wrote a valid IPK (id
  `dev.ether.silowebos.native`, version `0.1.0`, `silo` mode 0755 in
  data.tar). New `third_party/MANIFEST.md`: doctest 2.4.11, cpp-httplib
  0.14.3, nlohmann/json 3.11.3 — source URL, version macro, license,
  and SHA-256 computed this wave over the vendored files
  (`44faa038…fb`, `2b857880…9a`, `9bea4c80…ea`); FFmpeg/libass noted
  as not vendored, pointing at the pinned SHA-512s in
  `tools/build-ffmpeg.sh`'s header.
- **Host tests** — fresh `tools/host-build.sh` exit 0: build green,
  ctest 1/1 PASS (`unit`, 2.53 s).

## M1 spike progress (2026-12-12, autonomous continuation)
- Spike 1 (R10 ABI/service smoke) PASS on-TV: exported window `_Window_Id_17`, Load (args-wrapped BUFFERSTREAM payload) -> loadCompleted, all 206 fixture packets accepted (30V+176A), Annex-B conversion via FFmpeg h264_mp4toannexb bsf required for FRAMEREADY (AVCC direct feed produced 0 frames), frameReady=12 advancing PTS to 1.933s, EOS + clean unloadCompleted, 0 errors. Physical panel picture is owner-eyeball territory (same carried item class as M0 waiver (i)).
- Crash lesson: bare Load payload (no {"args":[...]}) -> TV lib throws std::out_of_range "No such node (args)" -> SIGABRT. Adapter now wraps payload + try/catch-guards every Starfish call (never let ABI exceptions escape).
- Codec names corrected per Kodi map: HEVC->"H265", EAC3->"AC3 PLUS".
- Host suite: 20 cases / 561 assertions (queue, payload, demuxer+annexb, debugapi gating).
- Spike 2 (packet lifetime/BufferFull) PASS 2026-12-12: three on-TV variants (retain/overwrite/pressure) all complete clean (frameReady 11-12, PTS 1.933s, 0 errors). Overwrite-after-Ok (206 packets memset 0xFF immediately post-accept) identical outcome to retained -> pipeline consumes/copies synchronously on Feed for this path; pop-on-Ok ownership is safe. Pressure (no feed-ahead gate, drain-fast) never triggered BufferFull on the 2s fixture (0 retries) -> head-retention semantics rest on queue unit tests + Kodi parity; longer fixture needed to force refusal. Found+fixed on the way: adapter deadlock (ABI calls under stats mutex wedged unload; locking discipline now: mutex guards stats only, no ABI call under lock) and jailer processes surviving pkill (use ares-launch --close).
- Spike 2 (packet lifetime/BufferFull) PASS: retain/overwrite/pressure variants all clean (frames 11-12, PTS complete, 0 errors, BufferFull never triggered on 2s fixture). Overwrite-after-Ok identical to retained -> synchronous consumption on Feed; pop-on-Ok ownership safe. Also fixed: adapter deadlock (ABI calls under lock wedged Unload; mutex now guards stats only) and jailer-process kill procedure (kill by PID via novacom; ares-launch --close unreliable without Luna lifecycle handling -> M1 lifecycle task).
- Spike 3 (clock + libass overlay) PASS: bundled DejaVu font required (firmware/fontconfig alone produced zero glyphs on host+TV). Bottom cue rect y=1016 bands (top0/mid0/bot18377); top cue ({\an8}) rect y=24 bands (7049/0/11664 incl hello text). Cue timing driven by pipeline presentation PTS via /state; overlay composited from all libass layers (shadow+face) into one full-frame GLES quad over exported plane. Video-plane pixel visibility remains owner-eyeball (GLES readback cannot see exported plane).
- Spike 4 (route capability + audio switch) — FIX ROUND 2026-12-12: regression run on current build: audioSwitched=true audioSwitchOk=true activeAudioStream=2 loads=1 fedAudioPackets=121 (plateau) frameReady=10 presentationPtsNs=1933000000 errors=2 (INT_ERROR/STR_ERROR, same non-fatal pair as prior reruns) unloadCompleted=1. Luna capture NOW captures platformCode=10 (async LSCall on own GMainLoop; config value arrives as string "10" on webOS 10.3.1 — parser accepts number or numeric string), so the webOS>=6 no-restart branch is proven on this TV, not inferred. supportHDR=true, edidType=TrueHD+dts.
- Spike 5 (seek/flush) — FIX ROUND 2026-12-12: fixture regenerated with forced keyframes every 15 frames (-g 15); sendSegmentEvent now logs distinct failure reasons and defers (retried on next video feed after LOADCOMPLETED) when getPipeline() is null. Evidence run: log "seek->1200000000 flush=ok demuxseek=ok" + "post-seek first video pkt ptsNs=1000000000 targetNs=1200000000"; frameReady PTS landed 1000000000 ([1.0,1.6]s window); then "seek2 from drain stage" + "seek->300000000" with first pkt ptsNs=0 and frameReady PTS 333000000 ([0,0.6]s window); final seeksApplied=2 seekOkCount=2 seek2Done=true frameReady=15 presentationPtsNs=1933000000 errors=1 (non-fatal INT_ERROR audio) clean unload. Note: all packets are feed-ahead accepted before seek 1, so post-seek frames trickle in during drain — seek 2 is fired from the drain stage once the seek-1 landing PTS is observed (documented in code).
- Spike 6 (HDR10) — FIX ROUND 2026-12-12: setHdrInfo implemented in the Starfish adapter (was base-class false stub): stores pending payload when not loaded, fires on LOADCOMPLETED or immediately when loaded; stats hdrInfoSent/hdrInfoOk + lastEvent hdrInfo-ok; main hdrApplied reads hdrInfoOk. Evidence run (mp4 fixture — the .mkv loses PQ trc/SEI): hdrApplied=true hdrInfoSent=1 hdrInfoOk=1 hdrType=HDR10 supportHDR=true frameReady=13 errors=0 presentationPtsNs=2466666667 clean unload; log "spike: setHdrInfo=ok hdrInfoSent=1 hdrInfoOk=1". This run took the already-loaded path; the deferred path is implemented but was not the one exercised. Earlier conflicting FAILED result superseded.
- Rerun builds: `tools/host-build.sh` green (unit PASS); SDK cmake cross build green (ninja: no work — built tree current). Ops note: a stale jailer pid survived novacom-shell `kill -9` (uid 5101 vs prisoner shell); heredoc-form `ares-launch --close` cleared it; the direct novacom-run binary (prisoner uid) did respond to `kill -9`.
- Fix-round ops (2026-12-12): host tests + cross build green before TV runs. Cleanup between variants: kill-by-PID via novacom (`ps aux | grep silo`) matched no app pids (jailer cmdline not exposed that way); `ares-launch --close` + verifying the tunnel port free before relaunch worked every run. Writing app-dir files from the prisoner novacom shell: ipk-baked files are uid1000/mode664 so in-place overwrite silently fails — `rm -f` first, then create; avoid `>` in device command strings (mangled by the Windows ssh layer). Luna lesson: LSUnregister-after-detach crashed every launch (core dumps, pinpointed by stderr markers); the one-shot capture handle/loop are deliberately leaked (process-lifetime bounded).
- Spike 12 (range-backed AVIO demux input) PASS 2026-12-12: `RangeAvio` (libcurl, 256KB window, Range+206/Content-Range, redirect-following, seek resets window; non-range 200 servers use documented full-download memory fallback) + `Demuxer::openUrl`. Host: 26 cases/691 assertions green incl. new test_range_avio (in-test loopback range server: 307 redirect demux matches file inventory h264 320x180 + >=2 AAC, monotonic video PTS, seekToNs(1.2s) lands <1.5s; 200-only fallback works; 404 surfaces in error). On-TV: laptop (192.168.1.16, same LAN as TV 192.168.1.13; Windows firewall rule for 8765 added then removed) served spike-clear.mkv via tools/range_server.py; app in spike.mode=range read spike.url (307 /redir endpoint) and openUrl'd it — /state: loads=1 frameReady=12 presentationPtsNs=1933000000 (complete) fedVideoPackets=30 fedAudioPackets=174 unloadCompleted=1 platformCode=10; errors=1 (the known non-fatal INT_ERROR audio line seen in every prior spike, not 0). TV firmware provides system libcurl.so.4 (no staged lib needed); cross build links sysroot libcurl.so.4 directly.
- DV/HDR10+ disposition (remaining, not in M1 spike scope): HDR10 proven (spike 6, setHdrInfo HDR10/HLG). Dolby Vision and HDR10+ dynamic metadata are NOT implemented/proven — adapter sends static HDR10/HLG info only; needs DV/HDR10+ fixtures + panel support evidence in a later milestone (carried, not silently dropped).
- Subtitle packet pipeline (decode -> libass) PASS 2026-12-12: `SubtitleDecoder` (FFmpeg subtitle decoder per demuxed stream; extradata via codecpar) normalizes every text rect to ass_process_chunk (Matroska block) format — ass/ssa rects already are; Dialogue-format rects from text decoders are converted with synthesized ReadOrder; rect->text fallback synthesizes a minimal chunk. Bitmap codecs (pgssub/dvdsub/xsub/dvbsub) convert paletted rects to straight RGBA for Surface::setOverlay, taking precedence over the libass overlay while active. main.cpp `spike.mode=subs` selects the first subtitle stream, feeds text chunks via ass_process_chunk (+codec_private) and bitmap rects to the overlay; spike.ass file-track is fallback only when no subtitle stream opens. KEY FINDING (probe): raw rect.ass = Matroska chunk format is CORRECT for ass_process_chunk (identical bytes to the raw MKV block Kodi feeds in DVDSubtitlesLibass::DecodeDemuxPkt); the earlier 0-events probe was caused by calling ass_flush_events(), which DISCARDS all buffered events (Kodi uses it only on seek, SubtitlesAdapter::FlushSubtitles). Host: 31 cases/746 assertions green incl. ASS/SRT/WebVTT/SSA decode->chunk (BOTTOMCUE+TOPCUE each) and libass render (track n_events=2, images at t=1300/4000). On-TV (/tmp/run_spike_subs.sh, spike-subs.mkv staged WITHOUT spike.ass): /state subtitlePackets=2 subDecoded=2; cue transition bottom visible y=1016 (pts 1.0s) -> hidden (2.8s) -> top visible y=24 (3.6s); screenshot at top cue bright-top25=7049 bright-mid=0 bright-bot25=11760 (check_cue.py). PER-FORMAT: ASS PASS host+TV; SRT PASS host (spike.srt, chunks normalized from Dialogue format); WebVTT PASS host (spike-webvtt.mkv, webvtt decoder); SSA PASS host at demux level (MKV SSA maps to ass codec_id in FFmpeg — same decoder path as ASS; S_TEXT/SSA codec-private identical); PGS decoder-only, NO fixture (imageio ffmpeg v9.0.2 has pgssub decoder but no pgssub encoder; dvdsub encoder takes bitmap input only, text->dvdsub rejected) — bitmap rect->RGBA path unit-test-gated on a future spike-pgs.mkv, on-TV bitmap run BLOCKED on fixture authoring (exact blocker: no encoder capable of authoring PGS/DVDSub bitmap subs from text/video in-box).
- Codec matrix (Phase 2, capability parity vs Kodi ms_codecMap MediaPipelineWebOS.cpp:91-104,207) PASS/FAIL 2026-12-12: tiny fixtures via tools/make-codec-fixtures.sh (2s 320x180); host demux inventory test (video+audio codec names + pipelineCodecName mapping + packet drain) green; on-TV feed smoke per fixture (load->feed->EOS, /state counters; video frameReady is the decode proof, audio accept counters only — no audible proof):
  | codec | container | on-TV result | notes vs Kodi |
  | H264 | MKV/MP4 | PASS frameReady>0 (spikes 1-12) | "H264" map |
  | HEVC | MKV/MP4 | PASS frameReady>0 (spike 6 HDR10) | "H265" map |
  | VP9 | MKV | FAIL frameReady=0, drain timeout (fedVideo=30 fedAudio=88 accepted, errors=0) | "VP9" in Kodi map; Kodi feeds raw packets like us (BitstreamConverter is H264/HEVC-only) — fps esInfo plumbed (StreamInfo fpsRate/fpsScale -> videoFpsValue/Scale) did NOT fix; remaining divergence candidates: Starfish VP9 RAW framing/profile handling or load esInfo fields beyond fps. BLOCKER, needs Kodi-parity load capture. |
  | AV1 | MKV | FAIL frameReady=0, drain timeout (same shape as VP9) | "AV1" in Kodi map; same blocker class as VP9. |
  | AAC | MKV | PASS (all spikes) | "AAC" map |
  | AC3 | MKV | PASS frameReady=11 fedAudio=57 done clean | "AC3" map |
  | EAC3 | MKV | PASS frameReady=10 fedAudio=57 | "AC3 PLUS" map |
  | OPUS | MKV | PASS frameReady=11 fedAudio=100 | "OPUS" map |
  | MP3 | MKV | PASS frameReady=11 fedAudio=77 | "MP3" map |
  | DTS | MKV | PASS frameReady=11 fedAudio=188 | Kodi adds "DTS" to map ONLY when SupportsDTS() (edidType contains dts); this TV edidType=TrueHD+dts so passthrough legit here. Silo maps unconditionally — route-gating is Phase 3 transcode work. |
  | TrueHD | MKV | VIDEO PASS frameReady=27; audio NOT direct (no pipelineCodecName mapping, needAudio=false; fedAudio counter increments but pipeline has no TrueHD decoder selected) | No TRUEHD entry in Kodi ms_codecMap either — Phase 3 transcode (decode->EAC3/AC3) candidate. |
  | AC4, VP8 | — | NOT TESTED (no encoder in imageio ffmpeg: no ac4 encoder; vp8 encoder libvpx-vp8 present but untested this round) | In Kodi map. |
- Phases 2b-5 (resume session 2026-12-12, commits a6556b3/72a0d48/a8408a8/8c351a1):
  - VP9/AV1 (2b): fps fallback avg->r_frame_rate added; post-fix VP9 rerun
    (/tmp/codec-vp9c.log) STILL frameReady=0 (loads=1 errors=0 fedVideo=30
    fedAudio=88 presentationPts=-1). OPEN item: pipeline-side VP9/AV1 RAW
    handling/profile esInfo or firmware support; needs Kodi-parity load capture.
  - Transcode (3): PASS on-TV — spike.mode=transcode on spike-dts.mkv forced
    AC3 in same Load, fed 62 transcoded AC3 packets, frameReady=10 errors=0
    clean unload (/tmp/codec-transcode.log). Host chain test green.
    build-ffmpeg.sh enables swresample + ac3/eac3 encoders + dca/truehd decoders.
  - HDR10+/DV (4): stripHevcHdr10PlusSei + DV tag/DolbyHdrInfo host-tested
    (synthetic); fixtures BLOCKED (libx265 hdr10plus=1 emits no SEI without
    dynamic json; dovi_tool absent) — on-TV HELD.
  - Kodi tests (5): TestStreamUtils/TestDVDDemuxUtils adapted; inventory +
    GPL provenance in docs/kodi-reference.md §12.
- Phase 6 (resume session 01a26a0b, 2026-12-12): Kodi Load parity completed —
  `bufferingCtrInfo` + `streamQualityInfo*` blocks (Kodi :78-85,683-716
  constants) and per-codec `adaptiveStreaming` caps from firmware
  `smp::util::getMaxVideoResolution` (adapter-guarded, recorded in /state
  maxResOk/Width/Height/Fps). Firmware advertises VP9/AV1 4096x2304@60 and
  VP8 1920x1088@60. On-TV reruns with full parity (/tmp/codec-vp9d.log,
  /tmp/codec-vp8.log, /tmp/codec-av1b.log): VP9, VP8 (new fixture
  spike-vp8.mkv, libvpx encoder), AV1 all still frameReady=0, loads=1,
  errors=0, fedVideo=30 accepted, drain timeout. Fixtures decode 30/30
  frames host-side (imageio ffmpeg). Falsified hypotheses: fps esInfo
  (phase 2b), Load blocks (this phase). Kodi feed for VP8/VP9/AV1 is raw
  pass-through with no converter (SetupBitstreamConverter is
  H264/HEVC/AVS-only) — identical to ours. DISPOSITION: OPEN, firmware
  BUFFERSTREAM VP8/VP9/AV1 decode appears non-functional on webOS 10.3.1
  despite caps query; no upstream Kodi issue found (sundermann/xbmc
  search, 0 hits). Host suite green incl. new payload-block test; cross
  build green. AC4 remains NOT TESTED (no AC4 encoder exists in ffmpeg;
  verified 0 encoder hits). PGS/DVDSub on-TV remains BLOCKED: re-attempted
  video->dvdsub authoring (drawtext frames, -c:s and -c:1 dvdsub,
  filter_complex pal8) — ffmpeg refuses non-subtitle input for the dvdsub
  encoder; bitmap rect->RGBA stays unit-test-gated on a future fixture.
- Waiver (ii) disposition (2026-12-12, resume session): TV model captured
  via `ares-device -d tv -i` on the desktop jump host: modelName
  OLED48C46LA.DTRQLJL, boardType O22N2_DVB_AJ, firmwareVersion 33.31.68,
  sdkVersion/webOS 10.3.1, otaId HE_DTV_W24G_AFABATAA. platformCode=10
  already captured in-app via async LSCall (/state, spike 4 fix round).
  Waiver (ii) CLOSED. Waivers (i) owner panel eyeball and (iii) lifecycle
  inventory remain owner/carry items.
- Lifecycle inventory (waiver iii, partial close): packaging is devmode
  IPK `dev.ether.silowebos.native` 0.1.0 (tools/package-ipk.sh). Verified
  this session on the installed build: launch (loads=1, loaded=true,
  frames advancing) -> `ares-launch --close` (debugapi down = process
  exited, plane/feed released) -> relaunch (fresh process, loads=1
  again, new window id) -> close clean. Same cycle implicitly passed in
  every spike run this milestone. Suspend/resume NOT exercised: no
  devmode CLI path (luna-send from novacom is permission-denied, as
  recorded at M0); remains carried. Waiver (iii) PARTIAL.
- HDR10+ on-TV (2026-12-12, resume): fixture blocker lifted by SEI
  injection — synthetic HDR10+ SEI NAL (type 39, payloadType 4,
  B5 00 3C 00 01...) injected before the first slice of spike-hdr10
  (tools/make-hdr10plus-fixture.sh; MP4 mux preserves it, Matroska mux
  rejects the packet). On-TV retain run (/tmp/hdr10plus.log):
  frameReady=16, errors=0, clean EOS/done, hdrType=HDR10 detected.
  stripHevcHdr10PlusSei in the device convert path is strip-safe in
  situ. Panel HDR10+ rendering remains deliberately unsent (Kodi
  parity: SetRemoveHdr10Plus). Dolby Vision on-TV still HELD (no RPU
  tooling in-box).
- Phase 7 (resume session, Codex as Project Lead): first-feed sequence added
  (setTimeToDecode + sendSegmentEvent after LOADCOMPLETED before the first
  video packet, Kodi MediaPipelineWebOS :1171-1208) with /state
  startSegmentOk. VP9 on-TV still frameReady=0 (startSegmentOk=1). Codex
  (gpt-6.2-sol xhigh) produced the M1 media-matrix closeout plan
  (docs/superpowers/plans/2026-12-12-m1-media-matrix-closeout.md).
- Phase 8 (resume session, Codex-as-Lead plan + real samples): AV1 and VP9
  REAL-WORLD samples PASS on-TV - av1-jellyfin.mp4 (1080p60 10-bit,
  frameReady=28 pts 5.35s, 0 errors) and vp9-real.webm (Profile 2 10-bit,
  frameReady=35 pts 6.9s, 0 errors). MP4->MKV remux of the AV1 sample also
  PASS (container ruled out). 320x180 synthetic fixtures still 0 frames.
  ROOT CAUSE ISOLATED: declaring an audio codec in Load is sufficient to
  break VPx/AV1 video decode on this firmware - `declonly` (audio declared,
  zero audio packets fed) => frameReady=0; `noaudio` (audio undeclared, no
  packets) => frameReady=10 on the same AV1 fixture; `vfirst` (audio
  declared, fed after all video) => frameReady=0. H264/HEVC+AAC are
  unaffected. No resolution/bit-depth/container effect (all ruled out).
  WORKAROUND PROVEN: `lateaudio` mode - Load video-only, then
  changeAudioCodec("AAC", aacInfo) after frames appear and feed audio:
  frameReady=10, fedAudioPackets=88, errors=0, clean done. This avoids
  demoting content; the remaining question is attach timing in real
  continuous playback (spike feeds ahead, so audio landed during drain).
- Phase 9 (resume session): Dolby Vision detection + signaling wired.
  Demuxer reads AV_PKT_DATA_DOVI_CONF (AVDOVIDecoderConfigurationRecord
  via libavutil/dovi_meta.h) into StreamInfo.dovi (profile, level, BL/EL/
  RPU flags, bl_signal_compatibility_id) with a unit-tested
  parseDoviConfig(); LoadSpec carries DolbyHdrInfo{profileId,trackType=
  dual iff EL,encryptionType=clear} when a DV record is present (Kodi
  MediaPipelineWebOS :622-626). On-TV via fast loop: P8.1 sample
  (/tmp/samples/dv-p81.mp4, hvc1) 28 frames 0 errors; P5 sample
  (dv-p5.mp4, dvh1, DV-only) 28 frames 0 errors; RPU NALs pass through
  untouched (native, no strip). TV picture-mode confirmation remains an
  owner eyeball item (same class as M0 waiver i). P7 (EL/dual) needs a
  sample; P8.4/P10 not yet run.
- Fast TV loop (no IPK per fixture): desktop HTTP server (192.168.1.16:
  8765, firewall rule silo-fastmedia-8765) -> TV curl into app dir ->
  relaunch -> /state poll (/tmp/fastrun.sh). TV app dir cleaned of stale
  core dumps (326MB -> 39.8MB) and the loop deletes the pushed media and
  core.* after every run; desktop copy also removed.
- Codex Lead review of phase 8-9 diff (provisional: its sandbox could not run
  git; findings applied selectively): fixed stale startup/seek state across
  Load generations (load() now clears pendingSeek_/pendingSeg_ before arming
  pendingStart_); renamed startSegmentOk -> startSegmentAccepted (it counts a
  dispatched segment event, not proven decode success); DV record is only
  trusted for HEVC/AV1 video with an RPU present, and trackType reflects the
  layers actually fed; added payload tests for P7 dual / P10 AV1 single / no
  DV node. Remaining Lead items (not done): promote late-audio from spike to
  product rule only after A/V-sync + audible gates; panel DV-mode capture;
  P7/P8.4/P10 samples; real VP8 sample.
- Phase 10 (autonomous Codex loop): Codex Lead reviewed the overall M1 diff
  (session resumed in yolo mode inside a throwaway worktree) and produced
  file:line findings. Fixed this batch: (1) changeAudioCodec dlsym member
  pointer read 8 bytes from a 4-byte ARM address - now builds the two-word
  ARM EABI member pointer explicitly and handles a missing symbol;
  (2) Feed is gated until LOADCOMPLETED+Play (no ABI calls before the
  pipeline is playing); (3) PacketQueue::push takes an rvalue ref so a
  rejected packet (Full/TooFarAhead) is retained and retried, never
  dropped, with a unit test; (4) DV records are only signalled for
  HEVC/AV1, known profiles, RPU+BL present, and dual only when the EL is in
  the single fed track (separate-EL-track case logs and stays single),
  plus a dvhe/dvh1-without-record warning; (5) late-audio attach now uses
  the actual codec name/options (AAC/AC3/EAC3) instead of hardcoded AAC,
  and drain keeps feeding audio after attach; (6) EOS/unload results are
  checked and reported (eos ok=, unloadOk=); (7) frame HDR side data is
  size-checked and videoFullRangeFlag compares AVCOL_RANGE_JPEG (2);
  (8) RangeAvio frees its caller-owned AVIO buffer before the context;
  (9) HDR10+ SEI stripper now RBSP-unescapes before parsing and re-escapes
  kept payloads, with a mixed-SEI unit test; (10) a startup-deferred
  segment no longer increments the seek counter. Host suite + cross build
  green; on-TV controls after the batch: AV1 video-only 10 frames,
  lateaudio 11 frames + 88 audio packets + clean unload.
- Phase 11 (owner-supplied media, fast loop): DV8_TEST.mp4 (P8.1,
  dv_profile=8 el=0 ccid=1, no audio) 550 frames / 110s presentation /
  0 errors / unloadOk=1. awaken-girl.4K.HDR.DV.mkv (P7, el=1, ccid=6,
  DTS audio) 64 frames / 264 video + 1033 audio packets / 0 errors /
  bufferFullRetries=24 / unloadOk=1 - native P7 dual-layer (EL in the fed
  track) decodes on this TV. HDR10Plus_PA_DTSX.mkv (HDR10+ Profile A +
  DTS:X) 327 frames / 1197 video + 4680 audio packets / 0 errors /
  unloadOk=1; the owner reports ~1s of audible audio - DTS:X reaches the
  audio path, but sustained playback/sync is not yet qualified (spike
  feeds ahead then closes).
- Phase 12 (Codex Lead review batch 2 fixes): Feed is gated inside the
  adapter until a successful Play (LOADCOMPLETED no longer sets playing;
  Play success does); muted modes (noaudio/declonly) skip audio before
  enqueue so unsendable audio can never stall video demux, lateaudio keeps
  a bounded newest-audio preroll by discarding the oldest on pressure,
  and a packet larger than the queue byte cap fails explicitly; the
  failed-HTTP-probe path no longer detaches the AVIO context (RangeAvio
  frees the current buffer + context); SEI 0x80 is treated as trailing
  bits only at the end of the RBSP (payload type 128 no longer truncates).
  Host suite green, cross green, on-TV controls: H264+AAC 11 frames clean
  unload; AV1 video-only 10 frames; lateaudio 11 frames + 88 audio.
- Phase 13 (Codex review batch 3): Play readiness is latched per Load
  (reset before Load so an inline LOADCOMPLETED cannot be erased; a
  PLAYING callback cannot open the Feed gate before Play returns; a
  rejected Play makes Feed fail rather than hang forever). Packets larger
  than the queue byte cap fail before enqueue (including transcoded
  output), lateaudio preroll keeps existing audio on TooFarAhead and
  evicts only on capacity pressure. flush() invalidates deferred startup/
  seek dispatch. Only the selected video track is fed (separate DV EL
  track is never mixed in). EOS waits for both queues to drain and the
  done state requires ENDOFSTREAM (new /state counter) plus unloadOk.
  A truncated SEI after HDR10+ keeps the original NAL (no partial
  rewrite). Host suite green; cross green; on-TV control H264+AAC
  12 frames, endOfStream=1, unloadOk=1.
- Phase 14 (Codex review batch 4): startup failure is surfaced (/state
  startupFailed) and main fails instead of hanging when Play is rejected;
  the wait for LOADCOMPLETED is bounded (15s). EOS is only marked sent on
  a successful pushEos (3 attempts max), done requires a fresh
  ENDOFSTREAM callback after that push and a successful unload (unload
  failure now fails the run, no false done). The selected-video-track
  filter runs before the Annex-B converter. SEI completion requires
  explicitly consumed RBSP trailing bits (a truncated type/size field is
  truncation, never a partial rewrite). Host green, cross green, on-TV
  control H264+AAC 12 frames endOfStream=1 unloadOk=1.
- Phase 15: DV route classifier (host-tested) replaces ad-hoc checks:
  codec/profile pairs are validated (P5/7/8 HEVC only, P10 AV1 only),
  RPU+BL required, EL only for P7 and only when the fed track carries it
  (separate EL track => ambiguous, no DV signal), P8 requires ccid 1 or 4,
  P10 ccid 0 = DV-only else 1/4, P5 requires ccid 0. On-TV P7 awaken-girl
  after the change: dvOnly=0, el=1, 63 frames, 1033 audio packets, 0
  errors, unloadOk=1.
- Phase 16 (Codex review batch 5): EOS completion is tied to the accepted
  request (adapter counts eosRequested on a successful pushEos and settles
  it only on a later ENDOFSTREAM; /state eosSettled), so a callback racing
  between snapshot and push no longer counts; "done" is printed only after
  a successful unload. SEI trailing bits are recognized only at a message
  boundary (payload overrun can no longer leave the cursor on a final 0x80
  and trigger a rewrite). P7 classification requires EL and ccid 6;
  ambiguous/rejected DV records now fail before Load instead of playing
  unverified RPU (P5/tag-only included). Audio switch only clears a pending
  AUDIO packet; a rejected transcode batch retains its whole suffix in
  order. Host green, cross green, on-TV control H264+AAC 11 frames
  unloadOk=1. Large downloaded samples are no longer tracked in git
  (gitignored; local copies remain).
- Phase 17 (host-only; owner desktop offline => TV runs blocked): explicit
  DV-off base-layer route wired behind a spike.dvoff file. For a compatible
  Native route it omits DolbyHdrInfo and strips HEVC RPU (62) + EL (63) in
  the converter (HDR10/HLG base kept); DvOnly profiles (P5, P10.0) and
  unusable records fail explicitly; AV1 DV-off fails as not implemented
  (no Dolby OBU strip yet). Unit-tested strip (keeps base NALs, idempotent
  on plain HEVC). TV gate pending until the desktop jump host is back.
- Phase 18 (Codex review batch 6 fixes, host-only): a rejected DV route now
  never reaches Load (explicit dvBlocked, fail reason kept); DV-off requires
  the Annex-B converter to be active and a successful converter reset on
  seek (a failed reset fails the run instead of feeding unstripped data);
  P7 classification requires EL present, ccid 6 and one fed video track,
  and P7 DV-off additionally requires a PQ (HDR10) base. Host green,
  cross green. TV gate pending (desktop offline).
- Phase 19 (Codex review batch 7): a failed DV-off converter reset now aborts
  the run and the drain-stage seek cannot revive it (doSeek returns bool;
  stage only resumes on success). P7 DV-off is refused outright until the
  stripped HDR10 base can be verified (native DV is the supported route).
  Host green, cross green. TV gate pending (desktop offline).
- M2 started (2026-12-12, desktop/TV offline so M1 gates deferred): Codex
  Lead wrote the M2 plan (docs/superpowers/plans/2026-12-12-native-cpp-m2-
  shell.md, writing-plans format, 9 tasks). Task 1 done: retained
  ui::Element tree + styles + preorder traversal with parent links and
  unique nonempty IDs (commit 14aafa0). Task 2 done: deterministic
  integer layout solver - Home fixture rects (88px safe-x, 516 hero,
  260px posters, 360x200 landscapes, 24 gaps), remainder distribution to
  earlier flexible children, overflow kept logically with clip-based
  effective visibility, excessive padding split evenly (commit 32a3139).
  Next: Task 3 (focus graph + frame clock + shell route), then debug API,
  renderer, headless goldens, OpenWiki init. Host + cross green.
- M2 Task 3 complete (e2a7c74): focus controller (declared-order landing,
  protection after any arrow, ordered fallback, menu invoker restore,
  explicit-edge clamping), 120ms cubic-out focus animator continuous on
  reversal, shell route with the specified tree/graph/key semantics.
- M2 Task 4 (partial, host-tested): typed key routing replaces the string
  handler (RemoteKey enum shared by HTTP /input and evdev), /input returns
  400 malformed, 503 when no handler or the bounded queue is full, 200
  {"ok":true,"key":...} when queued; debugapi::Element.parentId projects a
  reconstructible preorder tree; Server::publishState is the mutex-
  protected frame-owned value publication (provider retained for the
  legacy spike); ShellRuntime owns the 64-slot FIFO, drains it per frame,
  and builds the full player snapshot (subtitle inventory, servedPath,
  cueCounts, cue rect/pts, trackStates + pipeline stats); RemoteInput
  normalizes evdev (OK classified on release: <500ms Enter, >=500ms
  LongPress, duplicate downs ignored, reset swallows a held release);
  parseRemoteKey covers the wire spellings. Tests: complete shell-tree
  projection, idle + nonempty player fields, hidden nodes, 50-line log
  truncation, HTTP and physical keys producing identical focus/status,
  OK timing boundaries, unknown codes, and queue-bound 503 + FIFO order.
  Remaining Task 4 work: Wayland wl_seat/wl_keyboard listener, --headless
  host entry point, moving the spike JSON onto the frame thread, and the
  concurrent-publication test. Host + cross green.
- Phase 20 (TV back, owner media): DVprofile10.mkv (AV1, DV profile 10,
  ccid=1 HDR10-compatible base, EAC3 audio) PASS - 511 frames, 2450 video
  + 3194 audio packets, hdrInfo ok, 0 errors, unloadOk=1. This is the
  first AV1+audio success, so the earlier audio-declaration failure is
  now scoped to the AAC path (the noaudio/declonly/vfirst evidence used
  AAC), not to all audio: an AV1 stream with E-AC3 decodes fine.
  dv-p84.mp4 (DV P8.4, HLG base, no audio) PASS - 151 frames, 29.9s
  presentation, 0 errors, unloadOk=1.
- Phase 21 (audio root cause): the callback trail showed repeated
  BUFFERLOW (event 46) during playback. The spike fed at most one video +
  one audio packet per 16ms loop iteration, which cannot sustain 90Mbps 4K
  video or 1.5Mbps DTS audio: the pipeline starved, audio underran and
  video stuttered near the end. The default feed branch now feeds in PTS
  order in bursts (up to 32) until the pipeline refuses (BufferFull = its
  own backpressure), mirroring Kodi's dedicated feed threads. Owner
  confirms audio now works on-TV (HDR10+/DTS:X). Earlier codec-specific
  theories (EOS timing, DTS options, AAC) were not the cause.
- Phase 22 (gpt-6.3-astra recovery audit received; see
  docs/superpowers/audits/2026-12-12-recovery-audit.md). It rates M1 red:
  the player is a transport harness whose success rate overstates quality.
  Headline findings: audio fed >2.5s behind presentation near the end (the
  BUFFERLOW starvation we then fixed with burst feeding), AAC timestamp
  discrepancy, broken AAC transcode path, initial audio-track selection
  defect, and a heap use-after-free in the host suite. The UAF was in a
  test we wrote (a JSON reference held across reassignment in
  test_load_payload.cpp) - fixed; ASan+UBSan suite now passes. The audit's
  prioritized recovery plan (P0.1-P2) is the working backlog.
- Overnight decisions (Astra memo, docs/superpowers/audits/2026-12-12-
  overnight-decisions.md): merge gates -> audio -> scheduler on an
  integration branch with a per-lane re-verification gate; continue M2 in
  parallel (snapshot ownership first, then Task 4+); DV native-first with
  every layer preserved and libdovi deferred until a reproducible native
  incompatibility; freeze player.schemaVersion=1 with typed run/session/
  clock/video/audio/pipeline/timing groups; do not promote host simulations
  to TV passes; stop only at an irreversible fidelity/product/acceptance
  decision for the owner.
- Phase 23 (integration wave 1): three lane commits integrated in Astra's
  order on integration/recovery-wave1 (gates a726951 -> audio 34a414b ->
  scheduler 89ad2b4; branch 5d7d7fe). Gates on the integrated tree: host
  PASS, ASan+UBSan+LSan PASS, Valgrind 0 errors/0 leaks, ARM links.
  Astra's re-review says MERGE: no - 6 blockers + 11 importants
  (docs/superpowers/audits/2026-12-12-integration-review-wave1.md),
  incl. audio-route invariant bypass in the scheduler pump, unknown
  packets entering audioQ, zero-frame stream hang, tv_run.py lead-sign
  inversion and false-ok cases. Wave 2 fixes those.
- Phase 23 FINAL (2026-12-13 morning): Astra's last pass returned
  "VERDICT: ready to merge" with no new High/Medium issues - the
  callback-identity/teardown series (waves 17-19) is closed and the
  integration branch is signed off as the recovery baseline. Full gate
  set on the integrated tree stayed green throughout: host suite,
  ASan+UBSan+LSan, Valgrind (0 errors / 0 leaks; the 208 still-reachable
  bytes are the documented process-lifetime registration store), and the
  ARM cross build. TV-only qualification (P5/P7/P8.1/P8.4/P10 panel mode,
  audible/synced audio, FEL contribution, forced-HDR10) remains deferred
  to the device batch.
- M2 Task 4 remainder (2026-13): Wayland wl_seat/wl_keyboard listener (keymap fd
  closed, OK hold tracker reset on enter/leave, keyboard released on
  capability loss, process-lifetime globals for callbacks), pending events
  dispatched after reads; one shared remote-key handler for the debug API and
  the physical remote. Host `silo --headless` entry point added: same
  ShellRuntime + debug API, gate files from SILO_DEBUG_DIR (default cwd),
  SILO_DEBUG_PORT default 1997 (0 = ephemeral). Verified end to end on host:
  route=shell, focus shell-one, POST /input right -> shell-two. Host and
  cross builds green. TV gate for the physical remote remains deferred.
- Product direction revised 2026-12-13 (Astra memo, docs/superpowers/
  specs/2026-12-13-revised-product-direction.md; the 2026-12-11 spec keeps
  technical decisions but its product goals/milestones are superseded):
  Apple-TV-like remote-first shell, direct play (local files, HTTP(S),
  Ether original_http as an OPTIONAL source), Kodi-like playback depth;
  web-app parity is no longer the definition of done. Revised milestones:
  M1 playback foundation, M2 native shell, M3 standalone direct player,
  M4 library/premium experience, M5 Ether/unified discovery, M6 playback
  depth, M7 hardening/cutover. Immediate Session-1 items recorded.
- M2 Task 5 fixes from that memo: headless loop now samples the frame,
  steps the runtime, services capture for THAT frame, then publishes
  state; shell paint applies the eased pose (and shadow) to every
  focusable element, so outgoing focus animates back instead of only the
  focused button moving.
- M2 Task 5 continued: the 5x7 glyph set moved to a shared ui/bitmap_font
  (surface text quad and shell paint use one table; added the letters the
  shell strings need), and shell paint now emits bitmap text as ordinary
  horizontal-run rectangles - both backends consume the identical list.
  Tests assert text runs exist, stay inside their element, and grow when
  the status line is filled. Host + cross green.
- M2 Task 6 complete: host-only `silo_shell_golden` driver writes the Home
  rects JSON (exact spec dimensions) plus three shell frames on an explicit
  clock (initial, Right+60ms, Right+120ms settled), and
  check_shell_goldens.py compares rects structurally and decoded RGBA
  exactly (first differing pixel + count reported). Baselines are stored
  zlib-compressed (44KB total, reviewed before staging). Negative check
  verified: one displaced rectangle and one changed pixel both fail with
  exit 1. Leak gate PASS (ASan/UBSan/LSan + Valgrind, 2 ctest targets
  including the golden driver).
- Astra overnight consult #3 applied: device integration is Task-5 priority 1.
  The normal (non-spike) device launch now runs ShellRuntime: shared typed
  key handler enqueues into the runtime, the frame loop steps it at one UI
  sample, paints via the GLES shell painter, captures before present, and
  publishes the shell snapshot; an explicit spike launch keeps the legacy
  hello/spike route, exported plane and subtitle overlay untouched. Headless
  capture now uses the stepped frame's own sample time. Host, cross green.
  TV smoke (remote equivalence, panel appearance) remains the deferred gate.
- M2 Task 7 PASS (Mesa/llvmpipe): surfaceless EGL + GLES2 pbuffer works in the
  Docker host image (renderer "llvmpipe (LLVM 15.0.6, 256 bits)"); the SAME
  gles_shell.cpp used on device is compiled into the experiment
  (SILO_M2_MESA=ON), with m2_shell_mesa comparing against the reviewed
  goldens: alpha exact, RGB delta <=2 except at most 0.1% of pixels, exact
  focus probes at (310,136) on the 60ms/settled frames, renderer must contain
  llvmpipe. Three consecutive runs pass. Default build stays Mesa-free and
  green (unit + m2_shell_goldens). Real bug found and fixed by the
  experiment: the painter's color-attribute offset advanced two vertices
  instead of two floats. Mesa wiring is opt-in only.
- M2 Task 8 complete: OpenWiki initialized (7 canonical pages + generated
  indexes: quickstart, architecture/native-shell, architecture/direct-play,
  concepts/focus-rules, interfaces/debug-api, testing/test-rig,
  status/known-limitations) with Claims and successful finish; search works.
  Known blemish: quickstart's Claims were first submitted against the
  completed known-limitations job by mistake (page prose unaffected);
  reconcile on the next OpenWiki update.
- M2 Task 9 host rehearsal: tools/tv_assert_shell.py drives a real
  `silo --headless` process (temporary gate files, ephemeral port, bounded
  startup, guaranteed child cleanup) through the documented remote walk:
  cold launch -> Right -> clamped Right -> Enter -> LongPress -> Left ->
  Down -> Up -> Back, asserting focus AND status text at each step,
  parent IDs, stable logical rects, advancing frames, zero presentErrors,
  settled screenshot focus probes at (96,136)/(310,136), 401 on every
  endpoint without/with a wrong token, and 400 for an invalid key. It
  records initial/settled JSON+PNG and a transcript, and is registered as
  ctest m2_shell_qa. The TV-tunnel run and physical-remote equivalence are
  deferred to the device batch (same assertions, --base-url).
- M3.1 network boundary (host-tested): RangeAvio is bounded and strict.
  The whole-body memory fallback is gone; a Range-ignoring server (HTTP
  200) aborts the transfer as soon as the status line is seen and reports
  "server ignored the Range request (HTTP 200): refusing an unbounded
  download". Transfers are capped to the requested window, 206
  Content-Range start/length are validated against the request (mismatch
  is an error), only HTTP/HTTPS is allowed including redirects, and the
  URL is never echoed in open errors (credentials/signatures). Tests:
  non-range refusal without URL leakage, mismatched Content-Range
  rejection, existing redirect/seek/404 cases. Host green.
- Physical remote FIXED (2026-13): webOS advertises FIVE wl_seats; our code
  kept one seat/keyboard and the LG remote delivers on a later seat
  (observed seat global id 23). Per Astra's consult, the surface now binds
  every advertised seat with an independent keyboard listener, tracks
  per-seat state, releases on seat removal, and exposes seat/keyboard
  counts, last key seat and enter/leave diagnostics in /state. Raw remote
  events now arrive and focus moves; HTTP and physical input share the
  same semantic handler. Key-mask requests are only sent when a runtime
  override file exists (protocol default 0xFFFFFFF8 otherwise); the
  temporary /tmp override was removed and the app relaunched.
- TV session (desktop + owner present): physical remote CONFIRMED working
  after the multi-seat fix (TV advertises 5 wl_seats; the LG remote keys
  arrive on a later seat, seat global id 23 observed). Shell route shows the
  widget tree, focus moves with the remote, Enter/LongPress/Back update the
  status line. AAC audio CONFIRMED working on the 20s H.264+AAC clip after
  the burst-feeding fix (earlier silence was the same starvation cause).
  Fast media loop restored: the installed app dir is root-owned, so spike
  files/fixtures stage in /tmp/silo-<app uid> (created/chmod 0777 by the app)
  while debug API files stay in the app dir.
- M3.2 first slice: media source model + resolver (src/media/). SourceType
  classification (local/file/http/https/ether; SMB/DLNA explicitly
  unsupported, never faked as local), local availability = regular file
  readable, HTTP availability = well-formed attempt (real network errors
  surface at open), and resolution = first available SUPPORTED source in
  declared order, nullopt when none. Host-tested. PlayerSession,
  PlaybackRequest lifecycle and LibraryStore persistence follow.
- M3.2 second slice: media::PlayerSession (host-tested with a fake
  PipelineAdapter). It resolves the request source, opens local or HTTP
  media, requires a supported video stream, selects exactly one audio
  track by Kodi codec priority, builds the LoadSpec (codecs, size, fps,
  resume pts), loads the pipeline, and exposes Ready/Playing/Paused/
  Stopped/Failed snapshots. play/pause/seek/stop propagate backend
  refusals instead of claiming success; seek does demux seek + flush +
  arm; unload failure is reported. Tests cover stream selection and
  spec contents, fail-fast without pipeline work on a missing source,
  transport transitions, and unload failure. Next: Sources screen and
  persistence (LibraryStore).
- M3.2 third slice: media::LibraryStore - JSON-backed resume/library state
  (id -> title, source uri, position, duration, watched, updatedAt).
  Progress is clamped to [0,duration], watched items retire from Continue
  Watching by default, new sub-duration progress re-opens them, and a
  corrupt file yields an explicit error plus an empty library instead of
  silently dropping state. Host-tested round-trip, absence, corruption,
  clamping and ordering. SQLite migration waits for the first real
  open/play/stop flow.
- M3.2 fourth slice: media::SourcesModel - registered local/HTTP sources
  with probe-based validation, duplicate/unsupported/unavailable
  rejection, clamped focus selection, removal re-clamp, and JSON
  persistence (selected index included; availability is re-probed on
  load so a deleted file shows unavailable rather than disappearing).
  Host-tested validation, selection, persistence and reload.
- M3.2 fifth slice: ui::SourcesScreen - the first production-shaped
  screen: rows from SourcesModel with a focus graph chained up/down,
  selection mirrored into the model, Enter -> OpenSelected, Back -> Back,
  and an honest empty state with no focus. Exact rects asserted
  (source rows at y=160/240, 1744x72). Host-tested. Next: wire it into the
  device shell route and start PlayerSession on OpenSelected.
- M3.2 sixth slice: ShellRuntime gained a route stack boundary - with a
  sources path it starts on the Sources screen, Down/Up move focus,
  Enter publishes a one-shot pending OpenSelected request for the
  playback owner (takePendingOpen), and Back returns to the M2 shell
  route. /state reports the current route/focus/tree from whichever
  screen is active. Host-tested both routes, one-shot handoff, and the
  empty-sources case. Next: main creates a PlayerSession from the
  pending request and plays it while the shell route owns the UI.
- M3.2 seventh slice: the session is now real playback machinery.
  PlayerSession::pump(nowNs) reads bounded packets from the demuxer and
  feeds them through the existing player::FeedScheduler (lead targets,
  decode order, per-stream BufferFull backoff), pacing off the
  pipeline-reported presentation PTS so the horizon advances instead of
  starving. Pump results are honest: BufferFull is backoff, FeedResult::
  Error fails the session with a reason, and position is published only
  from observed pipeline presentation. Host tests cover a full drain of
  the fixture in bounded calls, BufferFull backoff, and refusal failure.
- M3.2 eighth slice: device wiring. ShellRuntime starts on the Sources
  route with state files beside the staged media (/tmp/silo-<uid>/
  sources.json, library.json), add/remove sources persist and refresh the
  screen, and the debug API gained POST /sources {"url"|"remove"}. The
  frame loop turns an OpenSelected request into a PlayerSession over the
  Starfish adapter, resumes from LibraryStore, pumps each frame, stops on
  Back, persists progress on stop/end, and skips shell painting while the
  pipeline owns the video plane. Host + cross builds green.
- M3 remediation (Astra review round 1 returned DO NOT MERGE with 17
  findings). Wave A: new shared player::PlaybackCore replaces the
  duplicated M1-lite logic in PlayerSession.
  * planPlaybackRoute(): pure route decision - one video track, DV
    classified (ambiguous profiles refused, never as plain HEVC/AV1), the
    highest-priority audio track routed or the whole file refused (no
    silent substitution of a lower-quality track), duration from the
    container.
  * Packet conservation: a queue-rejected packet is retained verbatim and
    retried before any further demux read; oversized packets fail loudly;
    non-EOF demux errors fail; only packets from the selected video/audio
    stream are ever submitted (subtitles/other tracks are skipped and
    counted).
  * Annex-B conversion is required for H.264/HEVC and its failure fails
    the session; conversion resets on seek.
  * Initial Play is owned by the adapter's LOADCOMPLETED path (never a
    duplicate), feed starts only on loaded+playingObserved, and
    completion requires a settled EOS from the current generation, not
    merely demux EOF.
  * Honesty: presentation is published only from pipeline callbacks;
    requestStartNs is separate; paused sessions do not feed; resume keeps
    scheduler pacing; load/first-frame/stall/drain timeouts fail loudly.
  * Demuxer audio selection now resets on close (a reused demuxer no
    longer inherits the previous file's track).
- M3 remediation Wave B (platform lane, work item 1 + part of 4/7):
  session ownership made single-transition and observable.
  * One teardown path `endSession(outcome, status)` captures the terminal
    snapshot, persists only observed progress, unloads exactly once and
    destroys the attempt; callers never touch the session afterwards (the
    Back path previously dereferenced a destroyed session).
  * `sessionPlaying` is atomic (the HTTP worker reads it), and a new attempt
    resets the one-shot pause/stop flags.
  * Natural end retires Continue Watching (markWatched); user stop keeps the
    resume point; progress checkpoints every 5s only when hasPosition.
  * Open waits (bounded, 5s) for the exported video plane and passes its id
    into Load; without a plane the attempt fails loudly instead of playing
    into nowhere.
  * Playback presents through `Surface::renderFramePlayback()`: transparent
    clear + subtitle/OSD overlay only, never the hello/version texture.
  * `/state` is published every frame from the frame thread and reports the
    live session (route "player", state, observed position or null, error,
    first-frame, stream ids, fed/skipped/refused counts, route codecs, DV
    profile, passthrough flag) instead of a stale default.
- M3 remediation Wave C (platform lane, Astra decision 6 / finding 6):
  every externally initiated mutation now goes through one bounded,
  frame-owned command queue. /input and /sources admit a command id (202
  for sources), the frame thread applies at most 16 per frame in FIFO
  order, and results are pollable at GET /commands/{id}
  (applied/rejected/cancelled/expired). Route changes bump a generation
  that cancels work queued for the old route, and a full queue still
  coalesce-admits Back so navigation cannot wedge. HTTP workers never
  touch the UI, session or store. Host-tested ordering, admission,
  rejection reasons, cancellation and expiry.
- M3 remediation Wave D (platform): QA staging is no longer world-writable
  just because the app dir is root-owned. The QA gate file stays in the
  root-owned app dir; the /tmp staging dir is chmod 0777 only when that
  gate exists, and 0755 otherwise. Production playback cannot be
  influenced by another uid dropping fixtures into the staging dir.
- M3 remediation Wave E (storage lane): durable, honest state.
  * `media::json_store`: one atomic writer (serialize+validate in memory,
    O_EXCL|O_NOFOLLOW temp file 0600, short-write/EINTR handling, fsync,
    checked close, renameat, directory fsync; post-rename fsync failure is
    reported DurabilityUncertain, never success). Readers classify absent /
    inaccessible / corrupt and cap document size.
  * `media::state_directory`: private writable state dir in the documented
    order (SILO_STATE_DIR override, platform data dir, /media/developer,
    /media/internal, XDG/HOME on host), each candidate created, lstat-checked
    (symlinks and foreign owners rejected), tightened to 0700 and proven
    writable with a real probe. Nothing verified => explicit session-only
    result, never a silent /tmp.
  * LibraryStore: strict schema/range validation, a corrupt or
    unsupported-schema store is flagged and refuses to save until an explicit
    reset (never overwritten with an empty library), progress clamped against
    the effective known duration.
  * SourcesModel: same hardening plus a bounded source count.
  * `media::redact`: URI/text redaction (userinfo stripped, query values
    redacted, names kept) for logs, state and UI.
- Wave 1 batch A merged (host + cross green):
  * Q1: one FIFO for every external command, atomic route generation,
    reserved Back/Stop admission (an admitted command is never rewritten),
    Pending/Pending->Applied completion states, and the dead duplicate
    key deque removed.
  * H: honest debug API - /input admits with a command id, /sources is
    strictly validated and answers 202+id (no payload echo), /commands/{id}
    distinguishes pending / applied / rejected / cancelled / expired with
    bounded age-expired retention and 404 for ids never admitted; error
    text is redacted.
  * X1: trusted QA launch gate - the app-dir gate file is the only trust
    root (symlinked, world-writable or third-party gates refused), staged
    spike config is consulted only after the gate validates, SILO_QA can
    veto but never grant, and the refusal is published in /state.
- Wave 1 batch B merged (host + cross green):
  * R: exact-version resolution - a requested version is resolved or the
    open fails with a redacted reason; first-available substitution is
    gone, identity (canonical path+size+mtime locally, unknown remotely
    until observed) is separate from the delivery URI, unknown schemes are
    never probed as local paths.
  * B: Annex-B conversion is honest - a filter that could not parse the
    extradata no longer passes AVCC bytes through mislabeled as converted,
    malformed/empty/oversized packets fail without poisoning the filter,
    reset() reopens with identical parameters or reports failure, and
    post-conversion growth is measurable.
  * T1: scripted test doubles wired through the production
    CallbackDispatch/EosTracker/SeekSetup, with delayed/duplicate/missing
    callbacks, stale registration identity, a PacketLedger that pins exact
    packet conservation, and a VirtualClock on a realistic device epoch.
- Wave 1 batch C merged (host + cross green):
  * I1: Contract A frozen (player/media_io.hpp) plus a bounded, thread-safe
    IoHandoff: separate video/audio lanes with per-stream packet and shared
    byte budgets, an independent control channel that a saturated packet
    lane cannot block, stale-attempt rejection, cancel that wakes blocked
    producers, an EOF watermark that can never overtake in-flight media, and
    acknowledged close keyed by attempt value.
  * N: range reads are cancellable (stop token + progress callback) and
    strict - 206 Content-Range validated with overflow safety, resource
    identity (ETag/Last-Modified/total) compared on every refill and
    classified on change, redirect hops cannot leak stale metadata, a
    Range-ignoring 200 is refused, truncation/disconnect classified, and
    every error string is redacted.
  * A: adapter honesty - a Feed reply is an exact token (Ok / BufferFull),
    anything else is an error with counters and text, and teardown is
    single-invocation: no destructor unload after an explicit one, repeated
    stop is a no-op, unproven unload is never success.
- Wave 1 batch D merged (host + cross green). Wave 1 complete.
  * V1: playback capture reads the already-rendered playback frame instead of
    redrawing hello/shell; playback has its own transparent paint path
    (premultiplied clear, optional overlay rects, subtitle overlay) and the
    overlay quad now sets its own GL state; M2 goldens unchanged.
  * U: remote URL text entry as pure logic with a 2D D-pad grid (arrows move
    key selection, Enter activates, Back cancels and restores), both cases,
    Shift/Sym layers and the reserved URL punctuation reachable by remote,
    a grid-independent insert/erase/caret API for hardware keys, 2048-byte
    bound, masked mode that never leaks the value into labels, and a render
    model the Add-source screen can paint.
  * O: printable-ASCII glyph coverage with a statically-checked table order,
    a visible replacement glyph for unknown code points, UTF-8-aware text
    layout (decode with U+FFFD substitution, measure, wrap, ellipsize,
    clipped glyph runs), and a colour/origin text paint plus an overlay
    variant that emits no full-canvas clear.
- Wave 2 batch E merged (host + cross green): Ether-first groundwork.
  * EC: docs/ether/api.md is the cited Ether HTTP contract (every fact with
    a file:line into ether-src), with 13 sanitized fixtures and typed, strict
    parsers: malformed/missing/wrong-type/unsupported-version and
    NotOriginalQuality all fail explicitly, so a remux-only or transcode-only
    answer can never be mistaken for original playback.
  * D: demuxer now proves the probe rewind (a failed seek fails open as
    ProbeRewind instead of starting mid-file), classifies errors, supports
    cancellation during open/probe/read/seek (also cancelling the range
    stop source), and publishes language, title, disposition flags and a
    derived stream role so commentary/accessibility tracks cannot outrank the
    programme.
  * L: one qualified audio route builder - profile-aware ranking (DTS-HD MA /
    DTS:X / DTS-ES keep their wire profile and dtsInfo), explicit refusal
    reasons instead of lossy substitution, and no route with unobserved
    channels/sample rate.
- CORRECTION (Astra review 2): the earlier note claiming packet O was
  merged with batch D was wrong - the O commit (b6e6dec) was left behind in
  its worktree while only V1 and U were cherry-picked. O is merged now, so
  printable-ASCII coverage, UTF-8 text layout and the no-clear overlay paint
  are genuinely in the tree. Ledger claims must be checked against git, not
  against a lane report.
- Ether foundation merged (ET + EA) with the transport contract unified.
  Astra found ET and EA each declared their own ether::HttpRequest/
  HttpResponse, which is an ODR violation (it segfaulted the test binary).
  Now ether/http_client.hpp owns the single transport contract: request
  carries ClientIdentity plus validated extraHeaders (CR/LF refused, never
  split), the client sends X-Silo-Device-Name, and EA's EtherSession consumes
  those types through an injected Transport. A join test compiles both public
  headers together and drives a session through a client-shaped transport, so
  the two can never silently diverge again.
- Platform fixes for Astra P0s (coordinator lane):
  * Back now cancels an open that is waiting for the exported video plane.
    The HTTP worker only sets an atomic intent; the frame thread owns the
    pending URI, so there is no cross-thread string access.
  * Back inside one command batch clears the runtime's pending open as well,
    so Enter-then-Back can never leave an attempt that starts after the user
    left (regression test added).
- Wave 3 lanes B and C merged (host + cross green):
  * B (cancellation/identity): the demuxer takes the attempt's stop_source and
    hands the same token to RangeAvio and to the FFmpeg interrupt check, so a
    cancel aborts a stalled initial fetch instead of waiting for the server.
    IoHandoff moves Failed/Cancelled/Closed to a dedicated terminal queue that
    can never be capacity-refused or blocked behind media/EOF, refuses
    Opened/Prepared/SeekCompleted after cancel/close/failure, and records close
    acknowledgements per attempt. HTTP identity now fails when a previously
    established validator disappears, uses checked range arithmetic, requires
    redirect continuity and sanitizes server header text. Annex-B framing is
    established from trusted configuration and ambiguous bytes are refused.
  * C (inventory/URL/admission): tools/check_test_inventory.py fails the gate
    when a src file is in no target, a unit test is unregistered, or a source is
    registered twice - the defect that let packet O vanish while the ledger
    claimed it merged. The text-entry grid reaches all 95 printable ASCII
    characters with signed-URL punctuation byte-for-byte, rejects malformed
    UTF-8, edits whole code points and refuses overlength instead of truncating.
    The debug server now has exactly one admission function.
- Wave 3 lane A (lifecycle/audio/evidence) merged after finishing it by hand
  (the lane hit its wall clock with the work staged, not committed):
  * PlaybackCore now builds candidates and picks the active audio route through
    player::buildNativeAudioRoute/audioStreamPriority, so a commentary track can
    no longer outrank the programme, DTS profile 61 is declared DTSX, and a
    track with unobserved channels is refused instead of declared playable.
  * Playing requires current-attempt Play acceptance; Load and Starting have
    separate deadlines.
  * Seek landing is segment-scoped: fence armed after flush, target-relative
    tolerance, checkpoint eligibility invalidated, seeks refused while
    draining, paused time excluded.
  * Frozen presentation is diagnosed separately from frame-callback activity.
  * Pipeline failure has global precedence (Draining/Paused included), so a
    decoder error can never become a natural end.
  * HDR signalling is a route precondition: a refused setHdrInfo fails before
    any packet is fed, and the four evidence levels (metadata preserved,
    signalling accepted, decoding observed, output mode confirmed) stay
    independent with output mode never inferred. A stream with no colour
    metadata is never guessed as HDR (regression test on a real no-metadata
    fixture; the previous test fixture was misnamed and carried none).
  * Session phases/outcomes/cleanup results are explicit, a second open is
    refused, chooseAudio() resolves the choice without reopening, and
    src/platform/playback_evidence.* publishes the retained, nullable /state
    evidence record including a terminal snapshot.
- Add-source route wired end to end: the Sources screen's fixed "+ Add
  source" row pushes ui::AddSourceScreen as its own route (root/focus/paint
  all route-aware), the remote text grid consumes keys, Save submits through
  the same frame-owned command path as the debug API (durable write decides
  Applied vs Rejected), and Cancel/Back returns to the list without touching
  the store. Silo and golden targets now register the text-entry/add-source
  sources they link (the inventory checker caught the duplicate registration
  immediately).
- Wave 4 merged (host + cross green):
  * I2: concrete MediaIoWorker - one demuxer+AVIO owned by one jthread for an
    attempt's lifetime; open/probe/read/seek/conversion/close never touch the
    caller thread; attempt identity on every command and packet; cancel
    requests the shared stop source and wakes blocked producers; close is
    acknowledged only after the demuxer actually closed (no caller join);
    conversion failure is Failed, never pass-through; EndOfInput carries the
    last pushed sequence and read == pushed+filtered+refused.
  * W: StateWorker - one worker thread serializing durable mutations, bounded
    non-blocking enqueue, copy-commit-on-success (a failed write leaves memory
    and file untouched), completion dominates stale checkpoints, first-play
    completion upserts, corrupt stores refuse mutation until reset, and
    durability-uncertain is reported as such rather than Applied.
  * ER: EtherPlaybackResolver - POST /api/v2/playback/start exactly per the
    documented contract, and an answer is accepted only when it proves the same
    media file, session, protocol 3 and device; remux/transcode-only answers are
    Unavailable with the server's reason; releaseBinding stays nullopt unless the
    server proves a concrete binding, so the UI cannot claim an exact release.
- Production state is durable and asynchronous: main.cpp resolves a verified
  private StateDirectory, runs a StateWorker, and no longer writes the QA
  staging dir. Sources/CLI resume decisions read a committed in-memory
  snapshot refreshed from worker results on the frame thread; progress is a
  checkpoint of an observed position with a monotonic revision, natural end is
  a completion upsert, and failed/uncertain/rejected writes are logged instead
  of being reported as saved. With no verified directory the app runs
  session-only and says so.
- Astra periodic review 02 (STOP-AND-FIX) recorded, and the coordinator-side
  fixes it named are in: status text and logs use redacted URIs, resume and
  history use the stable media identity instead of the URL, and /state's
  player object is built through the shared playback-evidence schema (nullable
  unknowns) with the terminal attempt record retained after teardown instead of
  being blanked.
- Wave 6 merged (host + cross green): the P0 repairs Astra's periodic review
  demanded.
  * WK: MediaIoWorker attempt identity is component-wise (a seek carries a new
    segment, a selection a new track revision, both admitted against the
    session), stale-segment packets and EOF are rejected, selection publishes a
    completion, blocked producers wake on seek/close, close acknowledgement
    belongs to the attempt that owns the resources, a failed-open cancel no
    longer spins, and read == pushed+filtered+refused+failed.
  * SW: StateWorker loads before any mutation (two workers can no longer
    overwrite each other), a premature flush cannot replace a store, an
    uncertain write adopts the landed state and blocks further mutation,
    json_store refuses a document that would exceed its own read cap,
    completion upserts, and ordering is revision-based so a backwards clock
    cannot reject a newer update.
  * EQ: Ether plans are quarantined - an unproven concrete release is not
    Playable and no raw URI is handed over, plan identity/timeline/audio
    selection and allowed=false/negative-start/missing-source cases are
    rejected, 401 is classified from the transport path, and a rejected start
    triggers a coordinated cleanup.
  * C2: production playback now runs through MediaIoWorker - PlayerSession owns
    no demuxer, open() admits and pumpOpen() enforces the deadline across
    ticks, route planning consumes the published inventory, seek needs the
    producer's acknowledgement plus a fresh presentation, and teardown
    cancels/closes with a bounded ack wait.
  * F3: Home screen (settled hero, Continue Watching + Recently Added rails,
    bounded windows, honest empty states, Add source on cold launch).
- Wave 7 merged (host + cross green): Ether settings route (remote-only
  server URL + masked token, validated through ether::checkSettings), state
  worker initialization/uncertainty repairs (a durable worker loads before any
  mutation, an uncertain write adopts the landed state and blocks further
  writes, oversized documents are refused before replacing a store), Ether
  release quarantine (an unproven concrete release is Unverified with no
  openable URI; capability denial, wrong attempt key, missing source, negative
  start, inconsistent audio selection and protocol 2 are all rejected), and the
  standalone-player QA script over the debug API.
- RULING: the WK lane (worker attempt-component identity, close ownership)
  timed out with its own new tests failing; the partial work was reverted
  rather than shipped. The previous worker (all tests green) stays, and the
  repair is re-queued as its own bounded lane. Shipping a half-fixed I/O owner
  would have been worse than the defect it targeted.
- Astra review 02 fixes continued (wave 7): truthful HDR signalling states
  (Pending/Accepted/Failed; no feed or Play while pending, deferred refusal
  fails the attempt), Play reserved once per load generation, setup success
  required before feeding, lossless audio families no longer rank below lossy,
  DEFAULT disposition honoured and visual-impaired classified as audio
  description, paused seek no longer traps the session, double stop cannot
  claim a successful cleanup after a failed unload, short seeks cannot "land"
  without moving, malformed DOVI refused. Runtime: a source mutation is Applied
  only after a durable write (failed save -> Rejected, model untouched),
  session-only is reported as its own state instead of a fake pending,
  unavailable rows are recoverable (Retry/Remove), route generations are real.
  Added the Ether settings route (server URL + masked token) and the standalone
  player QA script.
- Wave 8 merged (host + cross green):
  * WK2: attempt identity is component-wise (IoHandoff::advanceAttempt owns the
    forward-only step; seek = new segment, selection = new revision; the
    previous segment's lanes and queued EOF are discarded, a parked producer
    wakes), MediaIoWorker admits only session + a forward step and stamps the
    new key on every command/packet/event, selection publishes SelectCompleted
    with the selection, close ownership is per attempt (A and B cannot
    overwrite each other, no packet retrievable after an acknowledged close),
    cancellation of a failed open no longer spins, and accounting covers
    conversion failure and oversized packets.
  * CH: Kodi-style chapters - ChapterNavigation (sorted/clamped chapters,
    duplicate and zero-length collapse, timestamp labels for unnamed chapters,
    current/next/prev without wrap, keyframe-tolerant isCurrent, jumpTarget
    clamping) and ChapterMenu (focusable list overlay, current chapter marked,
    8-row scrolling window, Enter selects, Back closes).
- DEVICE: first real playback through the production async path on the TV
  (LG OLED, the installed IPK built from this tree). Evidence from the device
  probe (sources -> add link -> Enter):
    attempt 1: playing, firstFrame=true, fedV=30 fedA=87, frames=10,
               observed position advancing, terminal at 1.933s, verified.
    attempt 2: playing -> draining -> terminal 1.933s, distinct attempt id,
               distinct retained terminal sample, no errors.
  Two root causes were found and fixed on the way:
  * Astra's ruling: feeding was gated on an observed PLAYING callback, which
    this firmware only emits after elementary data - a circular startup
    dependency. Feeding now starts on accepted Play (feedReady) while
    playingObserved stays strictly callback evidence (A9/C9 lanes).
  * The firmware's Feed reply is JSON ({"returnValue":"Ok"}), not the bare
    token; the strict token classifier rejected it as an error and the session
    failed with "pipeline refused a packet" after zero accepted packets. The
    classifier now validates a complete object and its returnValue, and still
    refuses unknown values, other keys and truncated documents.

## Night of 2026-12-14 (owner asleep; Astra is decision authority)

Astra produced the night plan (`/tmp/astra/night-plan-out.md`, to be copied into
docs/superpowers/audits/): six waves, three lanes, four device batches, with the
explicit goal "a daily-driver candidate by morning".

Landed so far tonight (all host-suite green, ARM cross build green, pushed):
- `2ae85df` firmware Feed reply is JSON; device playback verified end to end.
- `428733d`/`84d6a44` F002 resume baselines the real PLAYING callback count;
  F010 repeat seek is a no-op; F014 a cached seek keeps its keyframe;
  snapshot publishes resumeCallbackBase/resumePending.
- `5533dbb` one command path for physical and debug keys, Application boundary
  (`src/platform/application.*`), honest QA runner (exit status propagates).
- `12171ef` F004 a late validator cannot authorize a changed redirect target.
- `6cd3db5` F006 checked chapter rescale (av_rescale_q) and exactly one current
  chapter.
- `4f43cf4` glyph atlas (bounded, LRU, prewarmed), textured glyph quads in the
  GLES path, dirty-update HUD, theme tokens (88 px safe margin).
- `1d1747d` F013/redaction: a title with parentheses no longer splits the signed
  query out of the URI; 131 MB fixture accidentally committed was removed from
  history (push was blocked by GitHub's 100 MB limit) and replaced with the 6 MB
  encode.
- Fixtures for the device batches (`tools/make-device-fixtures.sh`):
  chapter-fixture.mkv (chapters at 0/60/120 s), dual-audio.mkv (440/880 Hz),
  long-mixed.mkv (two audio tracks + ASS cues + chapters), plus spike-subs.mkv.
- `tools/device_probe.py`: runs on the owner desktop and drives whole device
  scenarios (transport, chapters, resume, subs, perf) through ordinary remote
  keys, printing one JSON line per observation and a verdict line.

Process notes for whoever continues:
- The judge desktop sleeps; device batches wait for it and then run
  `tools/device-batch.sh` (install) followed by `device_probe.py <scenario>`.
- The docker host build mounts the main tree, so lanes must run in the main
  working tree one at a time; `third_party/ffmpeg` is gitignored and absent from
  worktrees.

### Night ledger corrections (the periodic review caught these)

- The F006 and F013 entries above are transposed: F013 (signed-query redaction
  around parentheses) landed in `7ec6c25`; F006 (checked chapter rescale, one
  current chapter) landed in `b51b772`. `1d1747d` is the fixture replacement.
- The night plan is now in the tree at
  `docs/superpowers/audits/2026-12-14-astra-night-plan.md`, the mid-night review
  at `...-midnight-review.md`.
- Commits after `34697cb`: `67ff9ca` (resource identity, chapters in the session,
  AwaitingStartDecision/continueOpen), `5c5c810` (F009 audio tail), `b2b1ce4`
  (standalone loop, FreeType in production, resume offer, real IPK font),
  `adcd308` + `777c9c6` (subtitles: ASS/SRT/bitmap off the frame thread, then
  one owner / one render identity / the GL overlay reaching the screen),
  `1b8a213` (resume persistence in the production binding, network identity,
  evidence fields), `19b95df` (audio/subtitle choosers), `3dda8ce` (audio
  switching transaction), `c60a540` (packet ledger), `57d6154` (Feed reply is
  parsed, not scanned), `cb91be0` (a signed locator cannot substitute another
  movie mid-stream), plus `711b1e7` (this review) and the rehearsal
  `tests/unit/test_application_e2e.cpp`.
- Two claims were overstated and are corrected here: the packet ledger balances
  "at every instant" only per counter update, not as a coherent atomic snapshot
  (the review measured 29 inconsistent samples in one run); and "audio selection
  is a proven transaction" was not true under a full old-route queue - that is
  being fixed as P0.4.

## Device-run reconciliation, 2026-12-14 morning (owner present)

Proven on the TV (LG OLED48C46LA, webOS 10.3.1) with the IPK built from
`b0534ac`+`6528fee`+`d3ac35f`:

- playback to natural end, reopen on a fresh attempt, verified positions.
- chapters: chapter next landed exactly at 60.000 s
  (`landingNs == landingTargetNs == 60000000000`), verified, playback continued.
- resume: checkpoint 21.533 s -> Back (userStop) -> reopen -> the app offered
  21.533 s with `decision: pending` and focus on "Resume from" -> Enter ->
  `decision: resume`, landed 20.0 s (keyframe), observed 20.3 s, verified.
- the track choosers appear in the transport row and their menus open
  (`[prev, play, next, chapters, audio, subtitles]`).
- subtitle selection engages libass: `selected: 3`, `backend: "ass"`.

Defects found by that run and fixed since:
- Back on Sources left the viewer in the M2 shell screen with no way out
  (`d3ac35f`); a source just added did not take focus (`6528fee`); the range
  server served only one file, so most fixtures 404'd (`tools/range_server.py`).

Defects found on the device and still open at the time of writing:
- selecting a second audio track killed the session with
  `pipeline error: STR_ERROR` (in-place switch refused by this firmware).
  Astra ruled the production path must RELOAD the pipeline for audio changes
  (`docs/superpowers/audits/2026-12-14-astra-device-ruling-audio-subtitles.md`).
- subtitles composed with `error: "no_font"` because libass had no fontconfig
  face on the device; the bundled DejaVuSans.ttf must be registered with libass
  and `SessionConfig::subtitleFontPath` must be set in the production binding.

Commit-addressable list since `34697cb` (the periodic review asked for this):
`67ff9ca` inventory/AwaitingStartDecision, `5c5c810` F009 audio tail,
`b2b1ce4` standalone loop + FreeType in production, `adcd308` subtitles off the
frame thread, `1b8a213` resume persistence in the binding, `19b95df` choosers,
`3dda8ce` audio transaction, `c60a540` packet ledger, `57d6154` Feed parsing,
`cb91be0` locator substitution, `918a381`/`68b8619`/`16b6791` HDR ordering and
the audio fence, `d3ac35f` shell Back, `6528fee` add-source focus, `13bef43`
scheme case, `d27d5fc` snapshot redaction, `ded70ee` date/object-key identity,
`8122bc0` normalised-source dedupe + replay reopens Continue Watching + decoded
Feed keys, `cd32507` locator/identity separation, `bfda3f6` track choosers
wired to the session, HUD and /state.

## 2026-12-14 afternoon: subtitles proven on the TV

Device evidence (LG OLED48C46LA, installed IPK from `736b950`):

- `subs-dense.mkv` (SRT): cue 18.5-23.0 s rendered, `/state` `visible: true` with
  matching `cueStartNs`/`cueEndNs`, `renderSerial` advancing; between cues
  `visible: false`, cue fields null, serial frozen. Screenshot captured.
- `ass-styled.mkv` (new fixture, real ASS with two styles):
  - bottom cue 2-9 s: `rect {y: 962, h: 76, w: 787, x: 575}` - bottom centre;
  - `\an8` top cue 12-19 s: `rect {y: 45, h: 81, w: 773, x: 578}` - top centre,
    rendered **yellow** with the authored size;
  - italic cue 22-29 s: bottom centre again.
  Screenshots captured; the ASS style (colour, alignment, size) is honoured.
- Root causes fixed today: read-ahead discarded subtitle packets read before a
  selection (`081e4ad`), then the canvas was the video size instead of the
  display (`736b950`), which laid cues out for 320x180 and drew them at the
  origin of a 1920x1080 surface.

Recorder verified on the device: `GET /events` returns typed records
(`app.boot`, `app.surface.ready`, ...) with mono/wall time, evidence and
route/attempt; `GET /diagnostics?seconds=180` returns events + samples with
honest coverage (`complete: false` when the process is younger than the window);
counters include `capacity 4096`, `producerDrops 0`, `maxReporterLagMs`.
Records carry no strings at all, so redaction is structural.

## 2026-12-14: C and D on the device

Chapters (D + the producer hook): `chapter-fixture.mkv`, HUD reads
`0:01:00 - Second chapter` and `Next: 0:02:00 - Credits (0:00:59 left)`; pressing
Enter on "Next ch" gives `requested 60.000 s`, `landing 60.000 s`,
`observed 60.6 s`, segment 2 - a verified chapter landing with the container's
own name in the chrome.

Back responsiveness (C), read straight out of the recorder instead of guessing:

```text
command.admitted        cmd 3 (back)   24215.970 s
command.apply.started                  24215.979 s
session.stop.started                   24215.972 s
command.completed       route sources  24215.942 s   <- controller free
session.stop.completed                 24216.078 s   <- teardown 99 ms later
session.terminal                       24216.078 s
```

So Back returns to the source list in well under a millisecond and the
attempt-owned teardown finishes asynchronously ~100 ms later; two further Back
presses at home are no-ops that name "Already at home". That is the P0.5
behaviour the review asked for, observed rather than assumed.

## 2026-12-14 evening: the device gate now fails closed, and resume needed a validator

The device gate was rebuilt to Astra's H2 standard and is proven in both
directions:

- `tools/device_probe.py --self-test` runs every scenario against a **frozen**
  target (immutable `/state`, commands "applied") and requires them to fail:
  4/4 scenarios failed, 0 wrongly passed.
- Each check names its observation, reads `ui.*` (which is where chrome and
  chapters are published), proves the running build via `/diagnostics.build`,
  and proves it opened the *requested* file by its title.
- Against the real TV: `chapters` 14/14 (chapter count, focus on the control,
  landing exactly at 60 s, segment advanced, verified), `subs` 12/12 (cue
  visible with interval + rect, backend ass, clears at the end), `resume` 13/13
  (checkpoint 11.933 s -> Back -> offer 11.933 s pending -> accept -> landing
  10.0 s keyframe, verified).
- `tools/device-batch.sh` now starts from a defined screen, propagates
  install/launch failures instead of masking them through `tail`, and requires
  authenticated readiness.

Finding from that work: resume silently did nothing for a link whose server
sends no validator. `resourceIdentity()` is verified-only (correct), so the
checkpoint had no key, and nothing told the viewer. The fixture server now sends
a strong `ETag` (the proof path), and the missing product behaviour - resume on
explicitly *uncertain* identity, labelled as such - is the next lane.

## 2026-12-14 evening: a real-world remux, and what it exposed

Tried a live TorBox CDN link on the TV: a 2160p DV/HDR HEVC remux with 5 audio
tracks, 80 subtitle tracks and 24 chapters, over HTTPS ranges.

- the probe read the real container over the WAN: `hevc 3840x2160`, 5 audio,
  80 subtitle, 24 chapters - the first non-fixture inventory of the project.
- Play refused: `audio track choice required: flac: no Starfish codec for audio
  codec: flac` (`disposition: audioChoiceRequired`, outcome userStop, cleanup
  succeeded). Honest in kind - this TV has no FLAC decoder and the app will not
  silently substitute a lossy track - but wrong in degree: the release carries
  five audio tracks, so the chooser should have been offered instead of a
  dead-end "Cannot play".
- the Detail screen showed the whole URL with `token=***&filename=***`: secrets
  correctly hidden, the movie name pointlessly hidden too.

Two follow-ups queued: reach the audio chooser on `AudioChoiceRequired` and
continue the same open with the chosen index; and a display title from an
allowlisted `filename=` value with the transport URL kept separate.

Device gate on this build: transport 11/11, chapters 14/14, subtitles 12/12.

## 2026-12-14 late: uncertain resume, proven on the TV

A validator-less link (`noetag-*.mkv` served without ETag or Last-Modified) now
resumes, and says what it knows:

```
resume: {decision: "pending", identityKnown: true,
         identityStrength: "uncertain", offeredPositionNs: 62.4s, watched: false}
```
Screen: **"Resume from 1:02 - this link could not be verified"**, with Start over
and Cancel. Accepting landed at 60.0 s (keyframe) and observed 60.3 s, verified.
So a plain link keeps its resume across a stop, without ever being called
verified - Astra's M2 ruling, implemented and observed.

Cover artwork (M8) is inventory-only now, so an MP4 with `attached_pic` routes
like the same file without it; a real second timed video stream is still refused
with a reason.

## 2026-12-14: a 2160p remux stuttered - measured, not guessed

Rocky (1976) 2160p DV/HDR HEVC remux, 81.6 GB, 7181.95 s -> **90.9 Mbit/s average**
required. Selected the DTS 5.1 track from the new chooser; playback started and
the HDR declaration was accepted and decoding observed.

Measured on the TV (own counters, 25 s window):

| Measurement | Value |
|---|---|
| media advanced | 1.71 s in 24.6 s wall -> **speed ratio 0.069** |
| frames delivered | 1.6/s (expected 23.976) |
| bytes fetched | 20.8 MB -> **6.8 Mbit/s** |
| max callback gap | 2003 ms |
| pipeline errors / buffer-full | 0 / 0 |

Measured on the desktop, same CDN link:

| Path | Throughput |
|---|---|
| one connection, 100 MB sustained | 8.6 MB/s = **68.9 Mbit/s** |
| eight parallel connections | **~256 Mbit/s** aggregate |

Conclusion: the decoder is starved, not overloaded (no decode errors, no dropped
frames beyond 8). Two separate causes, and both are measurable:

1. **Our transport loses a factor of ten.** A single connection can do 68.9
   Mbit/s; the app sustains 6.8. `RangeAvio` creates and destroys its curl easy
   handle per 256 KiB window, so every window pays a fresh TCP+TLS handshake -
   3.2 windows/s at the observed rate, which matches the ceiling exactly. Fix:
   one attempt-owned handle, keep-alive, larger windows, and prefetch that does
   not serialise behind decode.
2. **This file needs more than one connection can give.** 90.9 Mbit/s average
   versus 68.9 Mbit/s measured on one connection, while eight parallel streams
   reach ~256. After fix 1 the app should play most content; a release this
   heavy needs two parallel range streams (each validating the same resource
   identity) or a lighter release.

## 2026-12-14 (later) - the 2160p stutter, settled by measurement

The owner challenged the first explanation twice, and both challenges were
right. What the measurements finally say, in order:

| Step | Observation |
|---|---|
| transport lane landed (one attempt-owned handle, 2 MiB windows, read-ahead) | 6.8 -> **84 Mbit/s**, every window prefetched, media advancing 1.0x |
| but a chapter seek still went rough | fed 24 packets/s, `DROPPED_FRAME` 4.6/s, `maxCallbackGapMs` 1202 |
| 4K HDR10 control at 12 Mbit/s | 0 drops - proved nothing about DV, as the owner said |
| fixture server fixed (streams ranges, hashes once) | the server itself had been capping the TV at 24 Mbit/s |
| 4K HDR10 control encoded at ~95 Mbit/s over LAN | 127 Mbit/s, fed 26.4/s, **0 drops** |
| the owner's real DV Profile 7 remux, first 120 s, `-c copy`, served over LAN | fed 21-26/s, **0 drops**, lead 1.58-1.75 s, 89-150 Mbit/s |
| same CDN link from the owner's desktop, parallel | 1 connection **70 Mbit/s**, 2 connections **194**, 4 connections 162 |
| attempt death at 985 s | the signed link had expired (HTTP 400 to a plain GET afterwards) |

Settled: **DV Profile 7 decodes correctly on this TV, and the stutter is
delivery.** One CDN connection cannot sustain a 90.9 Mbit/s release; two can,
with margin. Astra's ruling stands (two validated range streams, keep the
honest buffering hold as the fallback) and the two-connection work is
deliberately parked for later at the owner's instruction - the cause is
established, the app matters more.

Landed in this stretch, all green on host + ARM:

- durable application state actually bound on the TV (it was never wired: the
  store existed but nothing used it, so every add was session-only). Device now
  reports `/state.stateStore{durable:true}` from `/home/prisoner/...`, with every
  candidate it may not use named. Cold restart keeps the saved links.
- a saved position belongs to an opaque `sourceId`, never to a redacted display
  string: Continue Watching can no longer open a different release, and an
  ambiguous legacy record offers no resume instead of guessing.
- an impossible saved position (`position > duration`, a replay the old build
  could write) is repaired on read - bound dropped, position kept - instead of
  making the whole library unreadable at the next start.
- bounded retries for transient range refusals; a 400 on a later window now ends
  with "the link may have expired" instead of a bare range error.
- a buffering hold with evidence, and the fix that makes it reachable on a real
  attempt: the cushion that runs out is the firmware's **feed lead**, not a
  packet queue that feeding never fills, and a source that is slow from the
  first second counts as established so it can still hold.
- `POST /open {"url"}` - a saved source opened by exact URI through the same
  admission a selected row uses, so probes and measurements stop depending on
  focus walking.
- the fixture server serves ranges from a file handle, hashes each file once and
  counts requests/bytes/connections (`/stats`); `slow-<name>` serves a capped
  rate so a device batch can prove a visible hold instead of silent drops.

Device work is paused while the owner is watching TV: from here the tree is
developed and verified on the host suite and the ARM cross build only, and
`tools/device-batch.sh` is not run. Anything claimed for the TV stays as of the
last batch (`3bf50af` installed and its QA passed before the pause).

## 2026-12-15: source-review blockers H1 first half and H6 strict reader

- **H1 first half** (`968afec`): `main.cpp` probes state-directory candidates
  once at startup into a bounded vector and `buildState()` only copies it, so
  `/state` no longer creates/chmods/writes/unlinks probe files on the frame
  owner. The frame loop only calls `Application::setLibrary` when the committed
  `shared_ptr` changes, and `Application::setLibrary` itself returns early for
  the same pointer. Tests cover unchanged-pointer/no-refresh and repeated
  `/state` candidate publication. Host suite + ARM cross build green.
- **H6 strict range policy** (`aa4f555`): `RangeAvio::RangePolicy::Strict`
  requires a known Content-Range total, a syntactically valid quoted strong
  ETag, identity Content-Encoding, a pinned effective resource and sends
  `If-Match` for the pinned validator on every request after the validated
  initial window. Unquoted/weak/missing ETags are never promoted to Verified
  even in the standard policy (legacy length-only stays Uncertain). Each
  transfer now shares one absolute 60 s attempt budget with the retry backoff
  instead of each request getting its own 60 s timeout. Range tests 44/44
  passed; full unit run had only the known flaky subtitle-service timing case,
  which passed on targeted rerun. ARM cross build requested after commit.
- **H3 preferences sidecar**: track preferences moved out of `library.json`
  into an independent versioned `preferences.json` with its own atomic write,
  blocked/uncertain status and reset path; `library.json` now carries only
  links/progress. Legacy embedded preferences migrate idempotently on first
  load, invalid embedded preferences never block healthy progress, corrupt
  sidecars block only preference writes, and old-build library edits/deletes
  win while proven preferences survive the downgrade round trip. Full host
  suite 3/3 green (unit 59.9 s); ARM cross build requested after commit.
- **H2 remembered-track commit model**: the production binding now wires
  `Application::setPreferenceSink` to `StateWorker::savePreference` and
  publishes observed PLAYING. Startup audio captures its profile/source/edition/
  identity/revision at TransportAccepted and commits only after observed
  playback; restore notices and subtitle/audio save/notice paths require the
  same observation. Remembered choices require exact Verified identity and a
  unique compatible track; uncertain identity reports `identity-uncertain` and
  never auto-restores. Tests cover ACK-without-playback, deferred restore
  notice, uncertain probe identity, plus the existing application and library
  suites (59/59 and 22/22). ARM cross build green.
- **H4 typed refill recovery** (`e7b309a`): typed `TerminalReason`
  (`REFILL_TIMEOUT`), monotonic episode deadline checked at `>=` 20 s before
  late progress branches, recovery requires current-generation fresh PLAYING
  plus advancing presentation past the resume watermark, and an interactive
  Retry / Versions / Back recovery sheet. Retry reopens the exact same
  source/edition at the last verified position; failure preserves the verified
  checkpoint and never retires progress as watched. Host unit gate passed
  (90.88 s), silo target built, inventory OK. Astra's frozen end-to-end ruling
  recorded at `docs/superpowers/audits/2026-12-15-astra-endtoend-ruling.md`
  (`15cbb53`).
- **Still queued from the source review**: H5 idempotent `PlatformClose`,
  M1/M2/M3/M4 fixes, Ether grant implementation/integration, remaining P0
  parity items and physical LG release gates.

## 2026-12-16: subagent-driven end-to-end push

- **H5 PlatformClose** (`8553033`): one-way idempotent coordinator for Home
  Exit/native Close/fatal display loss with ordered bounded shutdown, native
  ExitConfirm modal, Surface deterministic teardown (render stop, media/export
  release, GL while current, EGL/Wayland teardown/flush/disconnect), bounded
  worker joins and incomplete-cleanup terminal policy; 11 coordinator tests +
  full host gate (3/3) and ARM build green.
- **P0 Home/navigation slice** (`04c1455`, merged `60c8aa2`): root-only Skyline
  top bar and bar focus/restore/Back chain; passive text-first marquee; unified
  Home geometry/focus identity/keyed restoration, honest CW captions/progress;
  server-ordered Ether shelves with stable per-section ids; metadata-only labels;
  Detail `Resume` labels/Start Over; cached Ether search; display presets/strings
  table; non-colour-only focus.
- **Playback controls + M2/M1** (`c76a654`): HUD -10s/+10s skip controls with
  clamping, focus order, chapter ticks, 5 s auto-hide; subtitle options overlay
  with delay/size/offset/background/reset wired to SubtitleService/Compositor
  where provable (authored ASS/bitmap style controls disabled with reason) and
  sidecar persistence; P7+EL shared refusal with real Versions/Back recovery
  sheet and no retained plane; Probing Back layer order, held-Back repeat
  suppression and focus cancellation tests.
- **M4 catalogue/settings hardening + Ether client contract** (`237b433`,
  `b236ceb`, merged `d3db80e`): per-scope Home capabilities and `item_limit=20`
  query with 422 fallback, P0-5 optional metadata, off-lock parsing and
  generation/request fencing, trusted redirect/credential isolation, async
  settings persistence with visible status, strict frozen grant v1 request,
  response, problem and expiry-deadline contract layer.
- **Ether server grants** in `/home/dgargdipin/repos/ether-strict` branch
  `lane/direct-play-grants` (`7b055c51a4`): frozen capability feature/revision,
  `POST /api/v2/direct-play/grants` and `/grants/renew`, sessionless source
  resolution, immutable binding, origin Range 0-0 qualification, replay-safe
  rotation, typed frozen failures and zero managed playback side effects.
- Merged main host unit run: **997 passed, 0 failed, 1 skipped**.
- **Production Ether direct-play wiring** (`db6bb4e`, merged `6395206`):
  capability-gated Detail play/retry/resume, off-frame grant service, strict
  grant-bound RangeAvio policy, Expected grant length/ETag/identity/media URL
  validation before bytes publish, redacted Selected/Bytes verified/Playing
  evidence, no managed Plan/Open/StartStream/progress/cleanup calls, and
  exact-pinned/auto grant requests. Build fixes `7c7e553`/`fe035a3` keep the
  site and golden targets linked and update shell QA to the new top bar walk.
- **Live renewal + durable pins** (`f21e8cc`, merged `f4a5b43`): single-flight
  renewal (`attempt, oldGrantGeneration`) wired through the live prefetch loop,
  current-first-hole 206/If-Match probe before atomic URL/generation rotation,
  seek-during-renewal re-probe, 20 s refill deadline precedence, typed redacted
  failures, renewal evidence counters; durable versioned
  `direct_play_pins.json` sidecar stores only exact selectors (never URL,
  renewal handle, token or grant id), corrupt sidecar isolation, profile scope
  filtering and fail-closed next-day Resume/Retry; explicit Auto chooser row.
- **Verified combined gate**: host build + ctest **3/3** (unit, shell QA,
  goldens) passed; ARM cross build linked `silo`.
- **Adaptive two-lane Auto transport** (`79087dd`, merged `d4a0acb`): every
  attempt starts single-lane; strict identity/clean-window/demand/cache guards;
  second lane only on pinned strong-ETag 206 representation after 3 clean
  windows with 2x2 s samples, kept only at >=15% contiguous validated goodput
  with no worse first-hole wait/rebuffer; single-lane lock on comparable
  failure; incomparable samples park; 120 MiB shared RAM accounting (no flash
  spill); seek/renewal fencing across both lanes; Retry-After/backoff;
  `SILO_PARALLEL_READ`/`SILO_TRANSPORT_MODE=single` override; redacted
  adaptive IO evidence and Parallel read active wording.
- **Final post-merge gate**: host build + ctest **3/3** passed (unit 99.72 s,
  shell QA, goldens), ARM cross build linked `silo`; IPK packaged as
  `dev.ether.silowebos.native_0.1.0_arm.ipk` (SHA-256
  `ac69c0c2a58b05cae1d8365758df8185ec3a846a348dae361ed36140e8d11392`,
  includes DejaVuSans.ttf + licence), inventory OK (75 src sources, 74 unit
  tests). Desktop/TV SSH timed out during this pass, so physical LG
  qualification, downgrade IPK round trip and final Astra review remain
  pending hardware/network availability. Ether server work is on
  `ether-strict` branch `lane/direct-play-grants`; production fork `ether-src`
  was deliberately left untouched per Astra's ruling.

## 2026-12-17 — Astra implementation-review fix wave (2693aeb review)

- **Integrated review fixes** (`900be42`, merges `1810489`/`05019ca`/`30c4233`,
  follow-ups `286e79d`, `bcc21f8`, `dddde03`):
  - **H1–H4/M1**: stable version-row IDs/activation fencing against queued
    stale OK/Back and overlay swaps; immutable exact Retry request (local
    identity and Ether pin) with mismatch staying in recovery; monotonic
    `PlayIntent` generation fencing grant results, staged opens and player
    ownership; typed Ether Continue Watching selector resolution from cold
    Home with exact-pin revalidation/profile-mismatch reasons; typed Detail
    checkpoint vs status and explicit `PlayDefault`/`ResumeExact`/
    `StartOver`/`StartAtChapter`/`RetryExact` intents.
  - **M2/M5**: explicit timeline scrub preview/commit (no traversal seeks),
    paused/scrub/modal auto-hide suppression, HUD top-layer ownership and
    suppressed underlying focus, passive notice Back handling; stable source
    IDs across async recovery/removal/add-form outcomes with draft retention
    and Home invoker status.
  - **M3/M4**: Home shelf/item anchors preserved across refreshes; real
    role-based FreeType typography/size buckets/measured ellipsis/clip,
    readable High Contrast focus/backgrounds, durable `display.json`
    sidecar, consistent Reduce Motion, Surface-token clear background.
  - **M6/M7**: debug projection skipped when disabled, immutable published
    snapshots away from frame lock, bounded non-blocking diagnostics close;
    adaptive Auto uses verified contiguous union (incl. ready successor),
    genuine schedulable demand/headroom at both widths, matched
    depth/window shapes, sustained-deficit/falling-runway triggers.
- **Host gate (final commit)**: `tools/host-build.sh` build + ctest **3/3
  passed** (`unit` **1088 passed, 0 failed, 1 skipped**, 78.72 s;
  `m2_shell_qa` 2.72 s; `m2_shell_goldens` 3.08 s). Inventory OK
  (**76 src sources, 75 unit tests registered**). Shell QA clear probe and
  two typography-affected goldens updated for the M4 Surface/type changes.
- **Opt-in adversarial QA target**: restored compilation/link
  (`-DSILO_QA_TESTS=ON`, `build-qa/qa_tests`) by updating stale
  `qa_audio_decisions`/`qa_pending_open`/`qa_remote`/`qa_sources_restart`
  adapters and the shared production source list.
- **ARM cross build**: SDK GCC 16.2.0 build green, linked `build/silo`
  (ELF 32-bit ARM EABI5). IPK packaged as
  `dev.ether.silowebos.native_0.1.0_arm.ipk`, SHA-256
  `e26b97780e845a8d0ef7ee2c605dab4e50edaef8da58701ff5a9e1f5da2c7518`
  (includes `DejaVuSans.ttf` + licence).
- **Blocked on network/hardware**: TV `192.168.1.13` and desktop jump host
  `100.74.93.2:22` both time out (local TV LAN ping down), so physical LG
  qualification, crash/exit logs, downgrade-IPK round trip and final Astra
  post-fix review remain pending reachable hardware.
