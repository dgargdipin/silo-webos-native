1. **FIXED** — `src/main.cpp:698–727,1141,1222` All Feed paths share route validation.
2. **FIXED** — `src/main.cpp:1048–1050` Unknown/data packets discarded before queue selection.
3. **PARTIAL** — `src/main.cpp:1158–1174` Accepted packets continually reset the watchdog. Add an absolute first-frame deadline and bound escape duration.
4. **PARTIAL** — `tools/tv_run.py:110–118` Sign corrected (−2,524 ms reproduced). Emit maximum accepted ends and leave unavailable lead null instead of substituting last PTS.
5. **PARTIAL** — `tools/tv_run.py:355–389` Zero frames rejected, but failed-stage plus completed unload still returns `ok`. Require explicit successful stage and completed unload unconditionally.
6. **PARTIAL** — `tools/tv_run.py:648–665,703–707,755–760` Command failures and ID matching fixed. Require both device hashes and generate collision-resistant IDs.
7. **FIXED** — `src/main.cpp:481–538,1282` Owner-thread snapshot publication replaces live HTTP reads.
8. **PARTIAL** — `src/main.cpp:492–524`, `tools/tv_run.py:78–118` Runner understands v1. Player lane omitted schema emission entirely. Publish all seven typed groups, identity, hashes, genuine clocks and terminal facts. Current app cannot earn `ok`.
9. **FIXED** — `src/main.cpp:63–79,754–767,845`, `src/player/load_payload.cpp:92–106` Effective codec options, DTS variants and initialization failure handled.
10. **PARTIAL** — `src/main.cpp:951–966,1178–1191` Target acceptance required for `switchOk`, but demux remains ahead or at EOF. Reprime near presentation and fail switch mode without target acceptance.
11. **PARTIAL** — `src/player/starfish_pipeline.cpp:269–289,568–578` Inline reservation fixed. Late prior-segment EOS can still settle a new request. Fence callback generations and test rejection/duplicates.
12. **PARTIAL** — `src/player/packet_queue.cpp:45–55`, `src/main.cpp:600–612,912–915,1232–1233` Scheduler invalidates correctly. Fence stale callbacks, gate seek-two on fresh presentation and abort failed seeks.
13. **FIXED** — `src/main.cpp:1118–1124,1141–1147,1220–1226` Attached audio uses bounded pumping in feed and drain.
14. **PARTIAL** — `tests/unit/test_player_queue.cpp:48–61,105–116,354–408` Variable costs and pre-pump checks added. Exercise actual watchdog-to-EOS transitions with a fake clock and callbacks.
15. **FIXED** — `tools/tv_run.py:787–815` Mocked endpoint loss, missing ID and changed ID all downgrade success.
16. **PARTIAL** — `src/main.cpp:773,925–929,1212–1216` Initial routes fixed. Update `activeAudio` on both successful late-attach paths.
17. **FIXED** — `tests/unit/test_subtitle_decoder.cpp:78–87` PGS explicitly remains unqualified pending fixture.

**New Blockers**
- `src/player/starfish_pipeline.cpp:559–564`, `tools/tv_run.py:360–379` Unload clears EOS evidence. `--expect-eos` rejects successful completion, and EOS before unload dispatch is rejected prematurely. Preserve settled evidence through unload and wait for terminal stage.
- `tools/tv_run.py:370–371,390` Pending unload bypasses the deadline indefinitely. Reproduced at twice the deadline. Enforce timeout before returning pending.
- `src/main.cpp:492,1282`, `src/player/starfish_pipeline.cpp:534`, `src/player/pipeline_adapter.cpp:45` Truncated UTF-8 can throw during unguarded frame-thread JSON serialization and terminate playback. Sanitize callback text and guard serialization.

**New Important**
- `tools/tv_run.py:351–353,617–618`, `src/main.cpp:1169–1172` Runner's default five-second zero-frame cutoff races the player's five-second escape. Allow the escape and drain window before rejection.
- `tools/tv_run.py:254–271,345–389,802–809` Classification and settling ignore canonical typed failures. Reproduced `ok` with typed pipeline errors. Consume typed stage, outcome and error counters consistently.
- `tools/tv_run.py:167–168,207,228` Flat `playing` can reflect Play return alone, and aggregate BufferFull is attributed to both streams. Leave these unavailable facts null.

**MERGE: no**
