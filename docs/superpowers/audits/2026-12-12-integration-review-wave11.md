1. **FIXED** — Teardown proof is tracked independently per registration.
2. **FIXED** — `leave()` locks before decrementing the active count.
3. **FIXED** — Retired callback exceptions are rejected under the stats mutex.
4. **STILL PRESENT** — `src/player/pipeline_adapter.hpp:216` releases ownership permanently. Retain unproven registrations in an outliving registry and process late teardown proof before rejecting disabled callbacks.

**New findings**
- **High — `src/player/starfish_pipeline.cpp:81,197`** Registrations are reclaimed before the pinned API is destroyed. A synchronous destructor callback can dereference freed registration memory. Destroy the API outside the mutex before reclaiming registrations.
- **Medium — `tests/unit/test_player_queue.cpp:1245`** The failed-unload test skips `abandonUnproven()`, so sanitizer passes miss the production leak. Exercise destruction followed by late teardown and verify reclamation.

VERDICT: needs work
