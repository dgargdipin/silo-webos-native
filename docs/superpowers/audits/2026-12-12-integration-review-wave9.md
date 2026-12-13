**Verdict — Needs work.**

1. **High — `src/player/starfish_pipeline.cpp:800`** An old callback can pass the context check, block in `Play()`, then overwrite a newer load’s readiness. Recheck the context under lock before committing Play and HDR results.
2. **High — `src/player/starfish_pipeline.cpp:41`** The shared pointer keeps the API alive, but callbacks still dereference raw `this`. Destruction can race an in-flight callback. Disable callback entry and drain active callbacks before destroying adapter state.
3. **High — `src/player/starfish_pipeline.cpp:94`** Reload leaves `stats_.loaded` true if the previous unload timed out. Rejecting its late callback now preserves that stale readiness. Reset `loaded` before each Load.
4. **Medium — `tools/tv_run.py:382`** Negative EOS identities pass validation. I reproduced an `ok` result with `eosPendingGeneration=-1`. Reject negative values for all unsigned identity fields and add a regression case.
5. **Medium — `tests/unit/test_player_queue.cpp:790`** The new tests exercise `EosTracker` directly, so removing the adapter’s stale-event guard would still pass. Test actual event dispatch with stale `UNLOADCOMPLETED` and a blocked `Play()` spanning reload.
