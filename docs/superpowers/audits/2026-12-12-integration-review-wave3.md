1. **FIXED** `src/main.cpp:894–922`
2. **FIXED** `src/main.cpp:1255–1257`
3. **FIXED** `src/player/packet_queue.hpp:293–304`
4. **FIXED** `src/main.cpp:577–588`, `tools/tv_run.py:110–123`
5. **PARTIAL** `tools/tv_run.py:412–433` Reproduced `ok` with two unload requests and one completion. Require no pending unload and authoritative terminal stage.
6. **PARTIAL** `tools/tv_run.py:307–318` Random IDs fixed. Missing host artifacts bypass verification. Require both expected and device hashes.
7. **FIXED** `src/main.cpp:498,1494`
8. **PARTIAL — BLOCKER** `src/main.cpp:591–600` Seven groups emitted, but ID and both hashes are hardcoded null. Consume staged ID and calculate device hashes. Actual app still cannot earn `ok`.
9. **FIXED** `src/main.cpp:952–963,1042`
10. **PARTIAL** `src/main.cpp:1150–1165,1379–1396` Scheduler rebasing never repositions demux. Reprime target near presentation and fail every switch-mode exit without accepted target packets.
11. **STILL BROKEN** `src/player/pipeline_adapter.hpp:91–114`, `starfish_pipeline.cpp:609` Generation increments but callbacks never check it. Establish callback-generation isolation or quiescence before rearming.
12. **PARTIAL** `src/main.cpp:791–808,1179,1440` Failed seeks abort and seek-two checks freshness. Late old callbacks still qualify. Fence segment callbacks and invalidate published presentation.
13. **FIXED** `src/main.cpp:1348–1351,1429–1432`
14. **PARTIAL** `tests/unit/test_player_queue.cpp:484–490,514–539` Tests manually disarm and independently exercise EOS. Test the actual watchdog→drain→EOS transition and stale callback after rearming.
15. **FIXED** `tools/tv_run.py:955–962`
16. **FIXED** `src/main.cpp:1124,1420`
17. **FIXED** `tests/unit/test_subtitle_decoder.cpp:78–87`
NEW-1 **FIXED** `src/player/starfish_pipeline.cpp:588–597`, `tools/tv_run.py:430–443`
NEW-2 **FIXED** `tools/tv_run.py:436–443`
NEW-3 **FIXED** `src/player/pipeline_adapter.cpp:103`, `src/main.cpp:711`
NEW-IMP-1 **PARTIAL** `tools/tv_run.py:375,400,768` Twenty seconds includes startup. Start grace at first Feed and accommodate the full escape/EOS window.
NEW-IMP-2 **PARTIAL** `tools/tv_run.py:969–976` Typed counters work. Reproduced preserved `ok` after typed stage/outcome changed to failed. Recheck both during settling.
NEW-IMP-3 **PARTIAL** `src/main.cpp:614`, `src/player/starfish_pipeline.cpp:659–661` App still equates Play acceptance with observed PLAYING. Latch the actual callback separately.
**New Blocker** `tools/tv_run.py:419–420,915–916` Reproduced `--expect-eos` passing with completed=1/requested=2 and across generations. Require matching current-generation completion.
**New Important** `src/main.cpp:1362–1372` Cumulative pre-seek frames cancel escape after one pump. Synchronize scheduler escape with watchdog state.
**New Important** `src/main.cpp:581–583,638,666` `minLeadMs` contains nanoseconds. Divide by 1e6 and sample before pumping as presentation advances.
**New Important** `src/main.cpp:551–552,635,663` Negative AAC timestamps become null. Use explicit timestamp validity.
**New Important** `src/main.cpp:567–574,698–706` Callback gaps measure frame-loop observations and terminal render/swap statistics drift. Timestamp callbacks directly and freeze terminal measurements.
**New Important** `src/player/pipeline_adapter.cpp:19–30` Sanitizer accepts overlong UTF-8, surrogates and out-of-range scalars. Validate Unicode scalar ranges. Replacement-mode JSON prevents the original crash.
**MERGE: no**
