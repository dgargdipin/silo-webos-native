## 1. Remaining three hours

**Finish P3 and S1, then rehearse the integrated player headlessly. Defer audio switching and Home.**

The tree here is already at `adcd308`, including P3 (`b2b1ce4`) and S1 (`adcd308`). I reviewed both. There are integration gaps that change tonight's priorities.

| Time | Assignment |
|---|---|
| 0–75 min | P3 fixes persistence and identity. S1 finishes production selection, overlay submission, invalidation and evidence. |
| 75–145 min | Rehearse the complete viewing loop with the real `Application`, `PlayerSession`, temporary persistent store and scripted pipeline. Repair the device runner alongside it. |
| 145–180 min | Regression gates, ARM build, package verification, freeze the candidate and prepare tomorrow's batch. |

Reuse `tests/support/{scripted_pipeline,scripted_media_io,virtual_clock}.hpp`. Exercise the production binding currently in `src/main.cpp`. Another recording stub like `tests/unit/test_application.cpp` would miss the most important failures.

The rehearsal must survive **open → play → pause → seek → resume → Back → reopen → accept checkpoint → natural end → reopen at zero**.

If you finish early, audio switching outranks Home. I would still hold its integration until the baseline device batch passes.

## 2. Two highest risks

**A. Resume persistence is already broken in the production binding.** Higher priority than the FIFO.

- `src/main.cpp:677–684` declares the library mirror and calls `stateWorker.load()`, but never polls the worker or assigns the returned library. Every lookup misses.
- `src/main.cpp:694,889` calls `mediaIdentity(uri)` without the network identity. `src/media/library_store.cpp:114–119` consequently returns empty for HTTP. Network checkpoints silently disappear.
- `src/platform/application.cpp:256–258` accepts an empty probe identity when storage has one. Fix the network case explicitly while preserving separately established local-file identity.

Capture one authoritative identity per attempt and use it consistently for lookup, checkpoint and completion. Never persist signed credentials in `sourceUri`. Keep `continueOpen` generic.

One further correction: `src/player/range_avio.cpp:234` accepts known length **or** a strong validator. Same-path, same-length replacement remains possible without a validator. Make that policy explicit before relying on it for durable resume.

**B. FIFO and HUD ownership across transitions.** Confirmed. Test queued Enter/Back across probing, prompt appearance, HUD dismissal, EOS and return to Sources. Require exactly one stop, no accidental reopen, restored focus and retained terminal evidence.

The existing application tests are encouraging. They do not prove the production binding.

## 3. Subtitle guard rails

- **Lifetime.** Stop admission, wake and join the subtitle worker before closing its media producer. `src/player/subtitle_service.cpp::shutdown()` currently requests stop and relies on destruction for joining. `PlayerSession::stop()` assumes the join already happened. Fix that contract.
- **Thread ownership.** One worker owns decoder initialization, font loading, libass library/renderer/track, rendering and destruction. Copy rendered pixels into owned bounded storage. GLES stays frame-affine. Currently font loading and decoder opening still happen on the caller thread.
- **Clock and identity.** Bind every render to an immutable `(attempt, segment, subtitle revision, verified presentation time)` captured before rendering. Revalidate before publication and consumption. `compose()` currently stamps the current key **after** rendering, allowing an old render to acquire a new identity. Seek/off must immediately clear the displayed texture. Pause freezes karaoke.

## 4. Do not attempt tonight

- Live audio switching, Home rails, Ether catalog, HDR expansion or another rendering redesign.
- A generic test framework. Build one executable rehearsal around existing doubles.
- Silent subtitle fallback, speculative resume, or relaxing firmware evidence gates to get green results.
- Declaring S1 complete from decoder tests. The production overlay handoff and `subtitles.*` publication are still missing.

**Repair `tools/device_probe.py` before sleeping.** It currently sends unsupported `pause`, `play`, `chapternext` and `chapterprev` keys. `src/platform/remote_input.cpp` accepts seven ordinary remote keys. Drive actual HUD focus. Observe command completion and wait for state transitions. One Back can merely dismiss chrome.

Also export `resumeCallbackBase`, `resumePending` and `playingCallbacks` through `src/platform/playback_evidence.cpp`. The probe expects fields the production schema currently omits.

## 5. Tomorrow morning — one device batch

Install one frozen IPK. Record its hash, verify the running build, FreeType backend and fixture availability. Stop on the first foundational failure.

| Order | Scenario | Decisive pass observation |
|---|---|---|
| 1 | Cold `spike-clear.mkv` | Real first frame followed by `naturalEnd`, proven EOS and successful cleanup for that attempt. |
| 2 | Open `chapter-fixture.mkv` | Fresh attempt produces advancing verified presentation with transparent HUD over visible video. |
| 3 | Pause, seek while paused, resume | Fresh PLAYING callback exceeds the resume baseline and verified presentation advances in the new segment. |
| 4 | Chapter next, next, previous | Verified landings correspond to 60 → 120 → 60 seconds, with matching current chapter indices. |
| 5 | Back through HUD, reopen | Same source regains focus and reopening offers the committed checkpoint before issuing a start request. |
| 6 | Accept Resume, then reopen and Start over | Each choice produces its corresponding verified landing, saved position then zero. |
| 7 | `spike-subs.mkv` | Captured overlay shows the bottom cue, clears, then shows the top cue at the verified presentation times. |
| 8 | `long-mixed.mkv`, pause during cue, seek across it, disable subtitles | No stale overlay survives the transition and A/V continues advancing. |
| 9 | Dedicated short video with two-second audio tail | Audio drains through proven natural EOS without a stall or premature teardown. Prepare this fixture tonight. |

I inspected the actual fixtures. `spike-clear` is only two seconds long, so it is unsuitable for transport testing. `long-mixed` contains SubRip; `spike-subs` contains ASS.

**Morning success means one trustworthy, repeatable viewing loop on firmware.** That is worth considerably more than two additional host-green features. No device qualification is claimed here.
