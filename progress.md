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
- Spike 4 (route capability + audio switch) — RERUN 2026-12-12 on current working-tree build (reviewer WEAK verdict fab952a0 applied; earlier entry overstated): tight-poll `/state` sequence: stage1 loads=1 audioSwitched=false activeAudioStream=1 fedAudioPackets=97 frameReady=1 errors=1 (`INT_ERROR Audio Codec Not Supported`) presentationPtsNs=133000000; stage2 audioSwitched=true audioSwitchOk=true activeAudioStream=2 loads=1 fedAudioPackets=121 frameReady=8 errors=2 (`STR_ERROR `) presentationPtsNs=1533000000; stage3 fedAudioPackets=121 (plateau — no further feeding from track 1 post-switch, <176 total) frameReady=10 presentationPtsNs=1933000000 unloadCompleted=1. So: no-restart switch (`loads==1` at switch moment), selection flipped to the second audio stream, queued old-track audio flushed, frames continued after switch, 2 non-fatal errors. A first non-tight rerun agreed (fedAudioPackets=120, frameReady=10, loads=1). platformCode=-1 in every poll; direct novacom-run stdout capture (Start-Process pattern, 8s) contained the version lines + `silo-spike: done` but NO `LSCallOneReply=` line — the detached Luna thread was still blocked inside LSCallOneReply (webOS TV 10.3.1 recorded earlier; >=6 branch still inferred, not proven).
- Spike 5 (seek/flush) — RERUN 2026-12-12 CORRECTS earlier PASS claim (reviewer WEAK fab952a0: the old `seg=ok` evidence was vacuous): two tight-poll runs agree. Run A: seekDone=true at frameReady=3/presentationPtsNs=600000000 (pre-seek cue correct: pts 200ms, visible=true, bottom y=1016); seeksApplied=1, seekOkCount=0, seek2Done=false, errors=2 lastError=`sendSegmentEvent failed`, presentationPtsNs then frozen at 600000000 through drain (final poll 67000000 at stage3, frameReady 3->5, unloadCompleted=1, cue visible=false ptsNs=600000000 y=1016). Run B: same shape (pts frozen 533000000, final 0, frameReady 3->4, seekOkCount=0, seek2Done=false). NOT met: seekOkCount>=1, no poll showed presentationPtsNs in the [1.1s,1.5s] landing window after seek 1, second seek never fired (needs frameReady>=framesAtSeek+3 before EOS; frames only resumed at drain), so the <0.9s post-seek-2 window and the expected top/bottom cue-rect checks at the seek landings were not observed. What does hold: flush=ok + demux seek=ok logged, clean unload, frames do continue post-seek (at drain). Seek landing via setTimeToDecode/sendSegmentEvent remains an open failure (`sendSegmentEvent failed` now surfaced honestly instead of masked).
- Spike 6 (HDR10) — earlier pre-rerun run reported hdrApplied=True; RERUN 2026-12-12 on current binary: hdrApplied=false, log `spike: setHdrInfo=FAILED`, hdrType=HDR10, supportHDR=false, platformCode=-1, frameReady=13, errors=0, presentationPtsNs=2533333333, clean unload. Conflicting results between runs (binary changed in between: seek/switch/Luna fixes); on the current build setHdrInfo fails — HDR10 route taken to be NOT proven.
- Rerun builds: `tools/host-build.sh` green (unit PASS); SDK cmake cross build green (ninja: no work — built tree current). Ops note: a stale jailer pid survived novacom-shell `kill -9` (uid 5101 vs prisoner shell); heredoc-form `ares-launch --close` cleared it; the direct novacom-run binary (prisoner uid) did respond to `kill -9`.
