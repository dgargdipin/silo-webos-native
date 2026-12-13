# Morning handoff - overnight recovery loop (2026-12-12 -> 13)

## Where we are
- Branch: `integration/recovery-wave1` (based on `feat/native-m1-player-core`), pushed to origin.
- Last integrated commit: `cef26f1` (+ this docs commit).
- Gates on the integrated tree: host suite 131/131 PASS, ASan+UBSan+LSan PASS,
  Valgrind 131/131 with 0 errors / 0 leaks, ARM cross-build links.
- TV: audio root cause found and fixed (feed starvation -> burst feeding in PTS
  order); owner confirmed audio works. Video plane visibility fixed (transparent
  EGL clear). Real AV1/VP9/P5/P7/P8.1/P8.4/P10 samples decode on-TV.

## What the overnight loop did
1. `gpt-6.3-astra` recovery audit (docs/superpowers/audits/2026-12-12-recovery-audit.md):
   M1 rated red; P0.1-P2 backlog, do-not list, schema v1 contract.
2. Astra decision memo (2026-12-12-overnight-decisions.md): merge order,
   M2 sequencing, DV native-first, observability schema, prohibitions.
3. 16 fix waves executed by isolated subagent lanes (runner/player split),
   each integrated with the full gate set and re-reviewed by Astra
   (reviews wave 1-11 in this directory).
4. Fixed along the way: the ASan use-after-free in the host suite, feed
   scheduler extraction + starvation, audio route construction, DV route
   classification and callback-generation/teardown fencing, evidence-runner
   identity and EOS accounting, and M2 UI foundation (element tree, layout,
   focus/shell, typed debug input).

## Remaining (latest Astra pass, wave-11 review)
- STILL PRESENT: unproven callback registrations must outlive the adapter
  (retain them and process late teardown proof before rejecting disabled
  callbacks) - src/player/pipeline_adapter.hpp:216.
- HIGH: registrations are reclaimed before the pinned API is destroyed; a
  synchronous destructor callback can touch freed registration memory -
  src/player/starfish_pipeline.cpp:81,197.
- MEDIUM: the failed-unload test skips `abandonUnproven()`, so sanitizer
  passes miss the production leak - tests/unit/test_player_queue.cpp:1245.
Astra verdict: needs work (not yet merge-signed-off).

## Also open
- TV-only media gates (need the TV): audible/A-V sync qualification, panel DV
  mode confirmation, forced-HDR10 route, VP8 real sample, P7 FEL contribution.
- M2: Tasks 1-3 done; Task 4 core done (typed /input, parentId /state,
  ShellRuntime, RemoteInput); remaining: Wayland keyboard listener, --headless,
  renderer + goldens, OpenWiki init.
- Samples still wanted: real VP8, AV1 DV (P10) - P10 was supplied and passed;
  P8.4 fetched from Jellyfin; P7 supplied.

## How to resume
- Read this file, then the wave-11 review and `progress.md` Phase 20-22.
- Continue the loop: create the next lane script under `.pi/subagents/`
  (gitignored), run it with the `subagent` workflow tool in worktree mode,
  integrate lane commits in order, rerun host + ASan + Valgrind + ARM gates,
  then ask Astra to review the integrated diff.
- TV fast loop: `/tmp/fastrun2.sh <file-in-Downloads> <mode>` (desktop jump host
  must be online; desktop HTTP servers on 8765/8766, firewall rules
  silo-fastmedia-8765 / silo-downloads-8766).
