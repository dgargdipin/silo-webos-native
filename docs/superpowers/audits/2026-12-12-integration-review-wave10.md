1. **FIXED** — Play/HDR result commits recheck the registration under lock.
2. **STILL PRESENT** — `src/player/starfish_pipeline.cpp:72,193` Successful final unload can free contexts from earlier timed-out loads. Track teardown proof per registration and retain unproven contexts.
3. **FIXED** — `loaded` resets before each Load.
4. **FIXED** — All seven negative EOS identities are rejected, including integral floats.
5. **FIXED** — Dispatch-level tests cover stale unload and Play/HDR results spanning reload.

**New findings**
- **High — `src/player/pipeline_adapter.hpp:137`** `leave()` decrements before locking, allowing `drain()` to return and destroy the gate before notification. Lock before decrementing.
- **Medium — `src/player/starfish_pipeline.cpp:98,711,725`** Exceptions from retired callbacks still update current error statistics through `guarded()`. Context-check error recording under the same mutex.
- **Medium — `src/player/starfish_pipeline.cpp:84`** Failed unload permanently leaks every registration and its shared gate. Retain only unproven registrations in an owned retirement list and reclaim them when teardown is confirmed.

VERDICT: needs work
