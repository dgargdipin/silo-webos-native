1. **FIXED** `src/main.cpp:938–968`
2. **FIXED** `src/main.cpp:1332–1334`
3. **FIXED** `src/player/packet_queue.hpp:293–304`
4. **FIXED** `src/main.cpp:608–610`, `tools/tv_run.py:166–173`
5. **PARTIAL** `tools/tv_run.py:94–95,503` Pending unload fixed. Reproduced `ok` with stage `feeding`, outcome `done`. Require authoritative stage `done` when present.
6. **FIXED** `tools/tv_run.py:346–372,1154–1159`
7. **FIXED** `src/main.cpp:1581`
8. **PARTIAL — BLOCKER** `src/main.cpp:274–276,616–619`, `tools/tv_run.py:1057–1062` Schema names agree, but hashes merely echo host expectations. Independently hash the running executable and opened fixture, compare equivalent artifacts, and verify run-ID propagation through TV launch.
9. **FIXED** `src/main.cpp:63–79,996–1007`
10. **PARTIAL** `src/main.cpp:1223–1229,1453–1457`, `src/player/demuxer.cpp:431` Backward keyframe seek can accept target audio well before presentation. Skip stale target packets and require acceptance near switch time.
11. **PARTIAL** `src/player/pipeline_adapter.hpp:121–156` Reproduced an old duplicate settling request 2 after request 1 completed and reset. Require genuine callback isolation or proven quiescence.
12. **PARTIAL** `src/main.cpp:835–845`, `src/player/starfish_pipeline.cpp:168–170,259,598–605` Fence opens during demux seek and before segment setup succeeds. Fence continuously through confirmed setup and exclude rejected callbacks from progress.
13. **FIXED** `src/main.cpp:1425–1428,1512–1515`
14. **PARTIAL** `tests/unit/test_player_queue.cpp:543–588,639–657` Test recreates the stage machine and delivers stale EOS before rearming. Exercise shared production transitions and duplicate callbacks after rearming.
15. **FIXED** `tools/tv_run.py:541–557,1177–1184`
16. **FIXED** `src/main.cpp:1014,1171,1205,1503`
17. **FIXED** `tests/unit/test_subtitle_decoder.cpp:78–87`
NEW-1 **FIXED** `src/player/starfish_pipeline.cpp:622–631`, `tools/tv_run.py:503–513`
NEW-2 **FIXED** `tools/tv_run.py:507–513`
NEW-3 **FIXED** `src/player/pipeline_adapter.cpp:120`
NEW-IMP-1 **FIXED** `tools/tv_run.py:461–466,1135–1136`
NEW-IMP-2 **FIXED** `tools/tv_run.py:558–573`
NEW-IMP-3 **FIXED** `src/player/starfish_pipeline.cpp:648–654`, `src/main.cpp:637`
Previous EOS blocker **PARTIAL** `tools/tv_run.py:482–487,1132–1133` Reproduced `ok` for pending request 2 after observing request 1 settle in the same generation. Key evidence by generation and request ID, respecting explicit unsettled state.
A **FIXED** `src/main.cpp:1441–1449` · B **PARTIAL** `src/main.cpp:600–606,1156–1157`, `tools/tv_run.py:273,295` Preserve fractional minima. Reproduced −0.8 ms becoming zero.
C **FIXED** `src/main.cpp:658,686` · D **FIXED** `src/player/starfish_pipeline.cpp:590–593`, `src/main.cpp:723–729` · E **FIXED** `src/player/pipeline_adapter.cpp:19–43`
**NEW BLOCKER** `src/main.cpp:1197–1223,1291–1295` Switch retains queued video but rereads it, duplicating packets. The `<= acceptedEnd` cutoff also drops boundary/reordered pictures. Preserve video demux continuity with a separate audio reader or exact decode-order deduplication.
**NEW IMPORTANT** `src/player/starfish_pipeline.cpp:305–311`, `src/main.cpp:1544–1549` Fence-blocked EOS consumes all three retries without calling firmware. Wait for bounded quiescence separately from ABI retries.
**NEW IMPORTANT** `tests/unit/test_debugapi_gating.cpp:385–390` Retry masks HTTP errors and malformed responses. Retry transport timeouts only and fail immediately on invalid responses.
**MERGE: no**
