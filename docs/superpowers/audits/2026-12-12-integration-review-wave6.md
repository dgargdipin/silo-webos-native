8. **PARTIAL — BLOCKER** `tools/tv_run.py:129–143,172–183`, `src/main.cpp:297–303,334–343` ELF hashing fixed. Luna transport remains missing. Read a staged `spike.identity.json` once at startup and hash the same fixture descriptor used by FFmpeg.
10. **FIXED** `src/player/pipeline_adapter.hpp:413–422`, `src/main.cpp:1030–1031,1533–1536`
11. **PARTIAL** `src/player/pipeline_adapter.hpp:164–179,194–198` Reproduced reset → consume old callback → rearm → old duplicate settles request 2. Require teardown or isolated callback contexts before rearming.
12. **FIXED** `src/player/pipeline_adapter.hpp:281–295`, `src/player/starfish_pipeline.cpp:456–461,558–566`
14. **PARTIAL** `tests/unit/test_player_queue.cpp:558–582,738–754` Shared handoff implemented. Old callback still arrives before rearming. Test an old duplicate after rearming.
Previous EOS blocker **PARTIAL** `tools/tv_run.py:279–291,665–672` Reproduced `ok` for requested=2/settled=3, completed=1/settled=2 and missing settled generation. Require exact matching IDs, generation and consistent counters.
Switch video blocker **PARTIAL** `src/player/demuxer.cpp:426–432,449–456` Per-track cursor fixed. Unknown position/DTS explicitly permits duplicate video. Use independent audio demux or reject ambiguous reprime.
Poll retries **FIXED** `tests/unit/test_debugapi_gating.cpp:391–406,418–423`
EOS before seek landing **PARTIAL** `src/player/pipeline_adapter.hpp:388–392`, `src/main.cpp:1615–1642` Seek-one drain wait fixed. Seek-two dispatch alone permits EOS without landing. Require fresh second-segment presentation with bounded timeout.
Hard fence across reset **FIXED** `src/player/pipeline_adapter.hpp:188–193,220–225`, `tests/unit/test_player_queue.cpp:757–773`
SHA vectors **PARTIAL** `tests/unit/test_load_payload.cpp:27–39`, `src/main.cpp:652–678` Tests cover comparison enums only. Assert serialized staged/match fields for both artifacts, including nulls.
**NEW BLOCKER** `tools/tv_run.py:1374–1378,1408–1413` Mocked `run_locked` returned `ok` when the stage manifest replaced both explicitly pinned hashes. Reject conflicting declarations and preserve expected identities.
**NEW IMPORTANT** `src/player/starfish_pipeline.cpp:432,456,516–517` Deferred decode-time retry can dereference a null player before the segment helper checks it. Guard the fallback before `getPipeline()`.
**NEW IMPORTANT** `tests/unit/test_debugapi_gating.cpp:375–385,399`, `src/platform/debug_server.hpp:65` Pollers can receive the default empty player before first publication. Publish one valid snapshot synchronously before starting pollers.
**NEW IMPORTANT** `src/main.cpp:842,1707`, `tools/tv_run.py:626–629` The same startup race affects real runs. Reproduced immediate `codec-unverified` on the default snapshot. Wait for typed codec publication until deadline.
MERGE: no
