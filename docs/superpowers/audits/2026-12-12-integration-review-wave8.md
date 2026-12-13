8. **FIXED** `tools/tv_run.py:205–226,482`, `src/player/load_payload.cpp:114,140`
8b. **FIXED** `src/player/demuxer.cpp:472–500`, `src/main.cpp:363`
14. **FIXED** `src/player/starfish_pipeline.cpp:137–147,716`, `tests/unit/test_player_queue.cpp:768–788`
Previous EOS blocker **PARTIAL** `tools/tv_run.py:346–389,517–520` Original reproductions rejected. Reproduced `ok` with both settled fields explicitly null and with fractional `eosPendingGeneration`. Validate all typed identities and distinguish absent legacy fields from explicit nulls.
Switch video blocker **FIXED** `src/player/demuxer.cpp:457–469`, `src/main.cpp:1374–1376`
Seek-one landing latch **FIXED** `src/main.cpp:1334–1343,1631–1636`, `src/player/pipeline_adapter.hpp:418–440`
Teardown proof **FIXED** `src/player/pipeline_adapter.hpp:213–242`, `tests/unit/test_player_queue.cpp:790–808`
Final descriptor before Luna **PARTIAL** `tools/tv_run.py:1735–1760` Inline transport and post-launch verification work. Prelaunch verification rereads the host file. Require device-side installation and readback before Luna dispatch.
**NEW BLOCKER** `src/player/starfish_pipeline.cpp:610–619,650–716` Only EOS checks callback context. An old `UNLOADCOMPLETED` can clear a current pending EOS and falsely satisfy unload. Reject stale contexts before processing any event.
**NEW IMPORTANT** `src/player/starfish_pipeline.cpp:90,113,617,762–775` Callback reads `api_` concurrently with replacement and retains a raw pointer across unlocked ABI calls. Synchronize ownership and pin the originating API through callback completion.
**Verification** Runner self-test passed. Production Python→C++→Python round-trip preserved `runId` → `id` and both hashes. Mocked final descriptor returned `ok`; stale descriptor returned `artifact-mismatch`.
MERGE: no
