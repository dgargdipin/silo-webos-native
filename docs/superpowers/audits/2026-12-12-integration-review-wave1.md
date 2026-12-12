## Blocker

1. `src/main.cpp:1017–1023,1074–1079,1129–1131` — **Semantic integration regression.** The normal scheduler pump and late-audio drain bypass the audio lane's route invariant. Extract one validated Feed function shared by all three paths.
2. `src/main.cpp:999` — Unknown/data packets still enter `audioQ` and reach the ABI as `esData=0`. Explicitly discard non-video/non-audio packets before queue selection.
3. `src/player/packet_queue.cpp:96–102`, `src/main.cpp:1042–1046,1100` — A zero-frame stream longer than 1.6 seconds stops feeding before drain and can hang indefinitely. Add a bounded first-frame/no-progress watchdog and a controlled preroll escape.
4. `tools/tv_run.py:83–86,364–370` — **Lead sign reversed.** Reproduced the historical −2,524 ms starvation as positive +2,524 ms. Calculate `(maxAcceptedEndNs − presentationPtsNs)/1e6` and correct the self-test.
5. `tools/tv_run.py:239–261,428–432` — Reproduced `ok` for zero frames and for EOS before unload with host identity enabled. Require positive frame progression, successful terminal stage and completed unload. Wait for pending unload instead of rejecting early.
6. `tools/tv_run.py:506–513,546–555` — Preflight, staging and launch exit codes are ignored. An existing process can supply accepted evidence. Fail on command errors and require an exact generated run-ID match with device-verified artifacts.

## Important

7. `src/main.cpp:463–520` — P0.2 snapshot ownership remains unimplemented. HTTP threads still read live mutable playback state. The new concurrency test exercises a different publication path. Migrate the spike to `publishState()`.
8. `tools/tv_run.py:74–141` — Runner expects root-level groups absent from the app and substitutes resolution caps for actual dimensions, segment acceptance for Play acceptance. Implement the agreed `player.schemaVersion=1` contract and leave unavailable facts null.
9. `src/main.cpp:678–701,93–95` — Software AC3 retains source AAC/DTS options, and attach/switch lose DTS profile variants. Build options from the effective wire route once. Fail immediately when transcoder initialization fails.
10. `src/main.cpp:855–880` — Switch success remains possible after demux EOF with zero target packets. Reset audio scheduler state, reprime at presentation time and require accepted target packets before declaring success.
11. `src/main.cpp:1148–1165`, `src/player/starfish_pipeline.cpp:254–263,539–541` — Counter snapshots cannot exclude stale EOS callbacks, and inline completion can disagree with `eosSettled`. Centralize request-before-call bookkeeping in the adapter.
12. `src/player/packet_queue.cpp:45–50,80–85` — Backward seek retains the old presentation clock and defeats feed-ahead limits. Invalidate presentation until a fresh segment sample arrives.
13. `src/main.cpp:1056–1060,1128–1133` — Late-audio still submits one packet per UI iteration, then bursts without bounded backpressure during drain. Route attached audio through the normal pump.
14. `tests/unit/test_player_queue.cpp:48,90–105` — Throughput tests assume 50 µs Feed calls and sample lead only after pumping. Add variable Feed costs, pre-pump lead checks and integrated EOF/no-callback regressions.
15. `tools/tv_run.py:584–601` — Endpoint disappearance or identity change during settling can preserve `ok`. Downgrade both to explicit failures.

## Minor

16. `src/main.cpp:334–338` — Initial `activeAudioStream` is populated only in switch mode. Publish it for every attached route.
17. `tests/unit/test_subtitle_decoder.cpp:78–85` — Bitmap coverage is now visibly skipped. Keep PGS explicitly unqualified until a required fixture exists.

**Baseline:** The normal multi-packet pump survives integration, with independent refusal handling. Actual TV throughput remains unverified. No new automatic DV demotion found.

**MERGE: no**
