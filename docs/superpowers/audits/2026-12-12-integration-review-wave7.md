8. **STILL BROKEN — BLOCKER** `tools/tv_run.py:208,1558–1561`, `src/player/load_payload.cpp:140`, `src/main.cpp:306–313` Runner writes `id`, app reads `runId`. Actual Python→C++ round-trip produced null ID and `run-id-unavailable`. Parse `id` and add a cross-language regression.
8b. **PARTIAL** `src/player/demuxer.cpp:146–148`, `src/main.cpp:359` `source()` returns a pathname. Hash the same open fixture descriptor used by FFmpeg.
11. **FIXED** `src/player/pipeline_adapter.hpp:191–209,228–233`
14. **PARTIAL** `tests/unit/test_player_queue.cpp:768–784`, `src/player/starfish_pipeline.cpp:132–136` Test explicitly accepts the old duplicate settling request 2. Use per-load callback contexts and assert stale rejection after rearming.
Previous EOS blocker **PARTIAL** `tools/tv_run.py:246–252,324–344` Original reproductions fixed. Reproduced `ok` with stale settled generation and missing settled request, and fractional request ID `2.8`. Reject incomplete or noninteger typed identities before legacy fallback.
Switch video blocker **PARTIAL** `src/player/demuxer.cpp:430–438,455–463` Unknown reread packets now fail, but an existing cursor missing both position and DTS disables deduplication entirely. Reject ambiguity when arming.
EOS before seek landing **FIXED** `src/main.cpp:1619–1644`, `src/player/pipeline_adapter.hpp:396–404`
SHA vectors **FIXED** `tests/unit/test_load_payload.cpp:41–76`
Stage manifest override **FIXED** `tools/tv_run.py:182–197,1572–1579`
Null player fallback **FIXED** `src/player/starfish_pipeline.cpp:517–528`
Default empty player test **FIXED** `tests/unit/test_debugapi_gating.cpp:376–383`
Startup codec race **FIXED** `src/main.cpp:558–559,720,844–845`
**NEW BLOCKER** `src/main.cpp:1619–1624`, `src/player/pipeline_adapter.hpp:400–404` Seek-one landing is recomputed from seek-two PTS. Reproduced valid 333ms second landing blocked until 1s, potentially timing out. Latch seek-one landing independently.
**NEW IMPORTANT** `src/player/pipeline_adapter.hpp:206–209,228–233` Reproduced reset → old callback → duplicate → teardown → next load permanently hard-fenced. Clear prior callback activity on teardown or respect teardown proof in every reset branch.
**NEW IMPORTANT** `tools/tv_run.py:1558–1561,1580–1586`, `src/main.cpp:306` Runner supplies a host path to external commands; final device-file refresh remains wrapper-dependent. Verify the final descriptor is installed before Luna launch.
MERGE: no
