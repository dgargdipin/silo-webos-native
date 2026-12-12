1. **FIXED** `src/main.cpp:1003–1032`
2. **FIXED** `src/main.cpp:1394–1396`
3. **FIXED** `src/player/packet_queue.hpp:293–304`
4. **FIXED** `src/main.cpp:643–646`, `tools/tv_run.py:189–196`
5. **FIXED** `tools/tv_run.py:105–115,531–541`
6. **FIXED** `tools/tv_run.py:369–396,1122–1129,1222–1224`
7. **FIXED** `src/main.cpp:559,1686`
8. **PARTIAL — BLOCKER** `src/main.cpp:126–129,334–342`, `tools/tv_run.py:9,1078,1113–1124` Documented IPK hash cannot match running ELF. Hash the packaged ELF and same opened fixture, open `/proc/self/exe` directly, and provide run-ID transport through TV launch.
9. **FIXED** `src/main.cpp:65–81,1060–1073`
10. **PARTIAL** `src/player/pipeline_adapter.hpp:322–323`, `src/main.cpp:1523–1527` Reproduced 60s audio qualifying at a 10s switch. Bound both sides and latch qualifying acceptance per packet.
11. **PARTIAL** `src/player/pipeline_adapter.hpp:157–173,182–204`, `src/player/starfish_pipeline.cpp:636` Reproduced pending request 1 → reset → frame → request 2 → late EOS settles 2. Require proven callback isolation before rearming.
12. **PARTIAL** `src/player/starfish_pipeline.cpp:457,551–557` Segment success opens the fence despite failed decode-time setup. Require both operations to succeed, including deferred retries.
13. **FIXED** `src/main.cpp:1489–1497,1582–1587`
14. **PARTIAL** `tests/unit/test_player_queue.cpp:558–564,705–718` Still manually disarms watchdog and delivers stale EOS before rearming. Extract and test production handoff with delayed old callbacks.
15. **FIXED** `tools/tv_run.py:577–585,1237–1253`
16. **FIXED** `src/main.cpp:1079,1236,1272,1575`
17. **FIXED** `tests/unit/test_subtitle_decoder.cpp:78–87`
NEW-1 **FIXED** `src/player/starfish_pipeline.cpp:655–666` · NEW-2 **FIXED** `tools/tv_run.py:534–541`
NEW-3 **FIXED** `src/player/pipeline_adapter.cpp:128`, `src/main.cpp:805`
NEW-IMP-1 **FIXED** `tools/tv_run.py:481–489,1200–1201`
NEW-IMP-2 **FIXED** `tools/tv_run.py:586–601` · NEW-IMP-3 **FIXED** `src/player/starfish_pipeline.cpp:683–693`
Previous EOS blocker **PARTIAL** `tools/tv_run.py:133–140,247–259` Reproduced `ok` with generation 2 and settled generation 1. Preserve and validate exact settled generation/request and reject explicit pending requests.
A **FIXED** `src/main.cpp:1507–1518` · B **FIXED** `src/main.cpp:635–641`, `tools/tv_run.py:296,318`
C **FIXED** `src/main.cpp:722,750` · D **FIXED** `src/player/starfish_pipeline.cpp:617–620`, `src/main.cpp:787–793` · E **FIXED** `src/player/pipeline_adapter.cpp:19–43`
Switch video blocker **PARTIAL** `src/player/demuxer.cpp:419–433` Missing position/DTS falls back to reordered PTS; cursor spans all video tracks. Use an exact selected-track cursor or independent audio reader.
EOS quiescence **FIXED** `src/main.cpp:1616–1656`
Poll retries **PARTIAL** `tests/unit/test_debugapi_gating.cpp:397–402` Timeout-only retry fixed, but malformed JSON containing `"player":{` passes. Parse and validate the body.
**NEW BLOCKER** `src/main.cpp:1595–1623,1660–1675` EOS dispatched before seek-one landing permanently suppresses seek two yet permits `done`. Defer EOS until required seeks complete, with bounded failure.
**NEW IMPORTANT** `src/player/pipeline_adapter.hpp:182–204`, `src/player/starfish_pipeline.cpp:105,664–666` Reproduced settled EOS → unload → next load permanently hard-fenced. Preserve teardown evidence across reset.
**NEW IMPORTANT** `src/main.cpp:666–673`, `tests/unit/test_load_payload.cpp:9–28` SHA vectors omit new permanent staged/match fields. Add snapshot regressions for match, mismatch and unavailable identities.
MERGE: no
