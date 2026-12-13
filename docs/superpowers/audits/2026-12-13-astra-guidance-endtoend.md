# Verdict — DO NOT MERGE yet

**Keep the shared `PlaybackCore` architecture. Reopen Wave A for correctness fixes before building the rest of M3 on it.**

Extracting playback orchestration from `main.cpp` was the right decision. The route planner, retained packets, typed audio route, adapter-owned initial Play and separation of requested and observed positions are all worth preserving.

However, several of the guarantees recorded in `progress.md` are stronger than the implementation. There are deterministic timeout defects, a device-path null dereference, a silent HDR10+ quality reduction, and gaps in seek and completion evidence.

I reviewed `9fe3ee05f7f8e75202f50c5666dbf8f8652f3295`, the revised direction, progress ledger, implementation, tests and qualification scripts. The remediation roadmap is untracked in the branch's original worktree and absent from the detached review checkout. I read it there. **Commit that roadmap so future reviews have the same baseline.**

This is a read-only source review. I did not run builds, tests or TV sessions, and changed no files. Historical device results below are attributed to the progress ledger.

---

# 1. Ranked remaining defects

## P0 — Merge blockers

| Rank | Defect | Required correction |
|---|---|---|
| 1 | Back can dereference a destroyed session | Make termination a single, exclusive transition. |
| 2 | Watchdog mixes milliseconds and nanoseconds | Use one injected monotonic clock throughout. |
| 3 | Frozen presentation permanently defeats stall detection | Measure fresh callback progress and independent absolute deadlines. |
| 4 | HEVC conversion silently strips HDR10+ | Preserve metadata or explicitly refuse the route. |
| 5 | Seek can wait forever or finish without landing | Require bounded, generation-specific landing evidence. |
| 6 | EOS completion is weaker than the signed-off recovery contract | Match the exact request and generation, require presentation and successful teardown. |
| 7 | Debug worker races the frame thread | Serialize mutations through a bounded command queue. |
| 8 | Blocking I/O prevents remote cancellation | Move all potentially blocking media I/O off the frame thread. |

### 1. Back has a direct null-dereference path

`src/main.cpp:650–660,1026–1035`

`endSession()` destroys `session`. The calling branch then immediately evaluates `session->snapshot()`.

This is undefined behavior on an ordinary Back operation. It is the first fix I would make.

Centralize all termination through one controller transition. Capture the terminal snapshot, stop and unload exactly once, preserve the outcome, destroy the session, then return to the originating route. Never inspect a session after that transition.

### 2. The timeout implementation is dimensionally incorrect

`src/player/playback_core.cpp:11–15,172–173,280,296,306–312,337,357,371,426,463–464`

`nowMs()` returns steady-clock milliseconds. `tick()` receives steady-clock nanoseconds.

Both units are assigned to `stageStartMs_` and `lastProgressMs_`, while comparisons expect nanoseconds.

Consequences include:

- An asynchronous Load can time out on its first device tick.
- An accepted packet resets the progress timestamp into the wrong unit.
- Resume can immediately appear stalled.
- Synthetic tests starting at zero can behave differently from a running TV.

Do not repair this with scattered multiplication.

Use `std::chrono::steady_clock::time_point` and typed durations, or exclusively `int64_t` nanoseconds with an injected clock. Supply that same clock to start, tick, resume, seek, drain and teardown.

### 3. The stall watchdog is ineffective after the first presentation

`playback_core.cpp:280,300–313,355–360`

`hasPresentationPts` is persistent adapter state. Once true, every subsequent tick refreshes `lastProgressMs_`, even if firmware has produced no new frame.

Also, successful Feed resets progress before the first frame. A decoder accepting packets indefinitely can evade the intended first-frame deadline.

The recovery baseline already contains useful machinery in `ProgressWatchdog` and `DrainHandoff`. Wave A bypasses it.

Restore separate deadlines.

| Condition | Recommended initial budget |
|---|---:|
| Exported window unavailable | 5 s |
| Load completion | 15 s |
| Play acceptance and readiness | 5 s after Load completion |
| First frame | 5 s normal + 5 s bounded preroll escape |
| Seek landing | 10 s of active playback |
| Established playback without fresh presentation | 15 s |
| EOS settlement | 15 s |
| Unload | 1.5 s |

These are proposed engineering defaults, subject to TV measurements.

Count an advancing `frameReady` counter as fresh callback evidence. Track presentation advancement separately to detect repeated timestamps. Feed acceptance measures transport progress only.

### 4. HDR10+ is still being silently demoted

`src/player/bitstream.cpp:229–231`

The shared HEVC converter calls:

```cpp
*joined = stripHevcHdr10PlusSei(*joined);
```

This happens regardless of the core's route plan.

Preserving DV while silently deleting HDR10+ dynamic metadata still violates the stated fidelity policy.

There are two additional signalling defects.

- `playback_core.cpp:59–68` checks DV only when `hasDovi` is true. `demuxer.cpp:299–303` derives that flag from a successfully parsed positive profile. A `dvhe` or `dvh1` tag with missing or malformed configuration can therefore enter the ordinary HEVC route. The spike explicitly refuses this at `main.cpp:1356–1358`.
- The new core never calls `setHdrInfo()`. The spike's HDR10/HLG metadata preparation at `main.cpp:1378–1414` has no production equivalent.

Make metadata handling a first-class part of `RoutePlan`. Remove unconditional stripping from framing conversion. Preserve the observed colour information, mastering metadata, content-light metadata, DV configuration, compatibility ID and layer layout.

A malformed DV declaration must remain distinguishable from ordinary non-DV media.

### 5. Seeking has no actual landing deadline

`playback_core.cpp:302–307,357,394–396,430–466`

`awaitingLanding_` disables stall detection indefinitely. No replacement deadline exists.

Further problems:

- Any valid presentation clears the flag.
- No explicit post-flush frame baseline is captured by the core.
- No target-relative landing window is checked.
- `firstFrameSeen` survives the seek.
- Initial resume does not establish a landing requirement.
- EOS can be sent while landing is outstanding.
- The `Draining` recovery branch at line 465 is unreachable because lines 431–434 reject that state.

The real adapter does clear its stored presentation during flush and has a seek fence. Preserve those protections. The core must also verify the contract independently.

I want this sequence:

1. Validate the target and increment the segment generation.
2. Close the old presentation fence and flush.
3. Capture frame and seek-success baselines.
4. Reposition demux and reset conversion, queues and scheduler.
5. Arm the new segment.
6. Require successful decode-time and segment setup.
7. Require a fresh presentation in the expected landing interval.
8. Resume normal watchdog operation and permit completion.

Report the observed landing position, including keyframe imprecision. A paused seek can remain pending until playback resumes, with its active-playback deadline suspended.

### 6. EOS and terminal outcomes have regressed

`playback_core.cpp:283–298,349–354,365–375,469–479`

The adapter already exposes stronger evidence than the core consumes.

`EosTracker` publishes request identity, pending identity, settled identity, generation, callback rejection and hard-fence state. The new core checks a raw callback count, a Boolean and the current generation. Its `Playing` branch has an even weaker completion path.

The required successful completion predicate is:

```cpp
requestId > 0 &&
stats.generation == expectedGeneration &&
stats.eosSettled &&
stats.eosSettledGeneration == expectedGeneration &&
stats.eosSettledRequest == requestId &&
stats.eosRequested == requestId &&
stats.eosCompleted == requestId &&
stats.eosPending == 0
```

Prefer returning a typed EOS receipt from the adapter so synchronous callbacks cannot confuse acquisition of the request identity.

Additionally require:

- Clean demux EOF and empty retained/queued media.
- Fresh presentation evidence for the relevant segment.
- No outstanding landing or track switch.
- No terminal pipeline error.
- Successful unload before publishing a clean terminal outcome.

Restore `EosDrainPolicy`'s distinction between blocked rearming and actual firmware invocation failures. A hard fence requires isolated teardown. Do not retry an ambiguously delivered EOS indefinitely.

The current core can reach `Done` with zero frames. `PlayerSession` then maps `Done` to `Stopped`, and `main.cpp` reports `Finished` even if unload subsequently fails.

That is a false-success pathway.

### 7–8. The platform integration still invalidates the core's guarantees

`main.cpp:628,950–973,992–1045`

The HTTP worker reads non-atomic `sessionPlaying` and mutates the Sources model and UI directly. Atomic pause and stop flags also collapse repeated commands and can survive into the next attempt.

Meanwhile, demux opening, probing, reading, seeking and unloading happen on the frame thread. `range_avio.cpp` permits a 60-second transfer timeout. A blocked frame cannot enforce its own watchdog or service Back.

These are architectural blockers. Decisions 4 and 6 below resolve them.

---

## P1 — Must fix before M3 qualification

### 9. Scheduler and packet conservation are incomplete

`playback_core.cpp:183–234,237–281`

The retained-packet implementation is a meaningful improvement. Its remaining limits are:

- Packet size is checked before conversion, although Annex-B conversion can enlarge a packet.
- The independent `maxPacketBytes` value can exceed the destination queue's configured byte capacity.
- A permanently unqueueable packet can remain in `pending_` forever.
- One full stream stops further demux reads, potentially starving the other.
- The core does not use `nextWakeDelayNs()` or the recovery baseline's bounded preroll escape.

There is also a conservation hole upstream. `demuxer.cpp:308–379` reads packets during metadata probing and ignores the result of its rewind. A failed rewind can skip the beginning of the file before the core ever sees it.

**Fix:** bounded per-stream handoff, post-conversion capacity checks, checked probe restoration, scheduler wake scheduling, and explicit conservation accounting.

Also, `Demuxer::readNext()` already discards unselected audio internally. The core's `skipped` count cannot describe every discarded demux packet. Expose separate demux-filter and core-filter counters.

### 10. Playback state reports more than was observed

`player_session.cpp:36–44,93–128,131–146`

- Loading is represented as Ready.
- Draining is represented as Playing.
- `play()` can return true when the core refused resume outside Paused.
- Pause and resume report completed transitions immediately after ABI acceptance.
- A refused seek can put the wrapper in Failed while the core remains operational and later republishes another state.
- `stop()` can overwrite an earlier failure with Stopped.
- A second `open()` is not guarded against an existing attempt.

The adapter's `playingObserved` is historical within a load. It can arrive before `Play()` returns. Require successful Play acceptance as well, and distinguish current transport state from historical observation.

Use explicit phases:

```text
Idle → Opening → Loading → Starting → Playing
                               ↕
                     Pausing → Paused
                               ↓
                            Seeking
                               ↓
                 Draining → Unloading → Terminal
```

Keep terminal outcome separate from phase.

```text
NaturalEnd | UserStop | Cancelled | Failed
```

Keep teardown result separate again. Preserve the first failure and any subsequent cleanup failure.

### 11. Audio routing is structurally safer but incomplete

`playback_core.cpp:70–98`, `load_payload.cpp:18–90`, `main.cpp:70–91`

The core correctly rejects an unnameable highest-ranked codec. However:

- Codec priority operates on FFmpeg codec names, while several priority entries represent profiles.
- DTS-HD MA and DTS:X may arrive under the generic `dts` codec name.
- The spike's profile-specific `DTSX` and `DTSE` preparation is missing from the core.
- `PlaybackRequest::preferPassthrough` is unused.
- A wire codec mapping does not establish decoder support, sink compatibility or passthrough.
- Default-track disposition, language, commentary and accessibility purpose are absent from selection.

An E-AC3 commentary track can outrank the main programme under a codec-only policy.

Create one qualified audio-route builder shared by initial selection and switching.

### 12. Presentation and persistence still manufacture misleading results

`main.cpp:639–660,1001–1016`

The app:

- Records position without checking `hasPosition`.
- Can replace an existing resume point with zero after an opening failure.
- Never calls `markWatched()` on natural completion.
- Uses the potentially signed URI as both identity and persisted source.
- Immediately announces Playing after successful Load submission.

`Surface::renderFrame()` already clears transparently, but its no-argument version also draws the hello/version texture (`surface.cpp:399–426`). Production playback needs its own transparent overlay-only presentation path and a nonempty exported window ID before Load.

Finally, the normal shell snapshot does not contain the live production session's real pipeline evidence. The rich schema belongs to the spike path.

**M3 cannot be device-qualified through the current normal `/state` response.**

---

# 2. Ten decisions

## Decision 1 — Port the spike modes first, then retire the loop

**DECISION: Option C followed by B.**

Freeze the existing spike as a temporary, explicitly selected qualification reference. Build a scenario harness that operates through the same `PlayerSession` and `PlaybackCore` as production.

Port in this order:

1. Normal playback and range playback.
2. Pressure, refusal and packet-lifetime scenarios.
3. Seek and drain-stage seek.
4. HDR and native DV signalling.
5. Subtitle timing and overlay.
6. Audio switching and reprime.

Keep destructive packet experiments and fidelity-reducing legacy experiments isolated from production. They must never be selectable through normal playback or untrusted staging files.

**Why:** The legacy harness contains hard-won device-specific behavior missing from Wave A. Premature deletion would discard the best comparison available.

**Risk:** Two implementations will diverge if maintained indefinitely. Freeze legacy feature development and delete its independent orchestration once the shared path passes the equivalent device batch.

## Decision 2 — Require explicit audio choice

**DECISION: Refuse with explicit user choice required.**

Selecting another original embedded track is permitted when the viewer explicitly chooses it. Automatic substitution and lossless-to-lossy conversion remain prohibited.

For a TrueHD + AAC file, show:

> **Choose an audio track**
>
> English · TrueHD 7.1 — Unavailable on this output  
> English · AAC stereo — Available, lossy
>
> **Play with AAC stereo**  
> **Cancel**

Do not start playback behind the dialog. Do not preselect or automatically activate the lower-quality choice.

Represent the decision structurally:

```cpp
enum class RouteDisposition {
    Playable,
    AudioChoiceRequired,
    Unsupported,
    Unverified
};

enum class SelectionReason {
    ExplicitUser,
    SavedExplicitChoice,
    SourceDefault,
    FidelityPriority
};
```

Track source codec, wire codec, profile, channels, language, role, capability status and selection reason independently.

Allow remembering an explicit selection for that exact media version and output configuration. Revalidate it when either changes.

**Why:** This preserves original tracks and keeps a playable alternative accessible.

**Risk:** Some files require an extra interaction. That is preferable to making an undisclosed fidelity decision.

## Decision 3 — Qualify DV per profile, layout and output

**DECISION: Native-first, metadata-preserving, capability-qualified playback. No automatic HDR downgrade.**

There are four distinct evidence levels:

1. Source metadata identified.
2. Original elementary stream submitted with correct signalling.
3. Firmware reports advancing presentation.
4. Independent evidence establishes the actual display mode and relevant enhancement behavior.

Expose them separately.

| Route | UI before qualification | UI after sufficient qualification |
|---|---|---|
| P8.1 | Dolby Vision P8.1 · Display mode unverified | Dolby Vision P8.1 · Verified on this TV |
| P8.4 | Dolby Vision P8.4 · Display mode unverified | Dolby Vision P8.4 · Verified on this TV |
| P7 MEL | Dolby Vision P7 MEL · Output unverified | Dolby Vision P7 MEL · Verified on this TV |
| P7 FEL | Dolby Vision P7 FEL · Enhancement contribution unverified | Dolby Vision P7 FEL · Enhancement contribution verified |
| P7 unknown subtype | Dolby Vision P7 · Enhancement layer present | Retain that description until subtype is established |
| Separate BL/EL tracks | Unavailable · Separate Dolby Vision layers unsupported | Only promote after synchronized layer handling is proven |
| P5 / P10 compatibility ID 0 | Dolby Vision required · Output unverified | Dolby Vision-only · Verified on this TV |
| P10 compatibility ID 1 or 4 | Dolby Vision P10 · Output unverified | Qualified profile-specific description |
| HDR10+ | HDR10+ detected · Dynamic metadata support unverified | HDR10+ only with output evidence |

If native HDR10+ cannot be preserved, show:

> **HDR10+ playback unavailable**  
> This playback route cannot preserve the dynamic metadata.

Do not offer a metadata-stripping HDR10 fallback under the current rules. A separately supplied HDR10 version can be selected explicitly.

Likewise, DV-only profiles must never be sent as ordinary HEVC or AV1. Unqualified DV-only output should remain unavailable in normal viewing, with native qualification available through the QA harness.

Require matched fixture identity, verified preserved bitstream metadata, correct Load signalling, advancing callbacks, clean EOS, and independent display-mode evidence before advertising support. FEL additionally requires an enhancement-sensitive reference test.

**Why:** The historical P7, P5, P8 and P10 runs establish useful transport evidence. They do not establish panel mode or FEL reconstruction.

**Risk:** Capability badges will initially be conservative. That is the correct product behavior.

## Decision 4 — Dedicated playback I/O worker

**DECISION: Option A, combined with cancellable curl and FFmpeg interruption.**

Keep the initial Starfish ownership arrangement until moving its ABI calls has been device-qualified.

| Owner | Exclusive responsibilities |
|---|---|
| Frame thread | Wayland, EGL, remote input, UI, route transitions, immutable snapshot publication |
| Playback controller | Core state machine, adapter commands, scheduling, generation validation |
| Media I/O worker | File access, curl, AVIO, FFmpeg open/probe/read/seek/close, bitstream conversion |
| Firmware callbacks | Existing gated callback dispatch and synchronized adapter evidence |
| Storage worker | Durable writes, database transactions, library scans |

Initially the playback controller can run bounded steps on the frame thread. Measure Starfish calls separately. Split blocking unload into begin/poll/completion, or place the entire adapter command ownership on one qualified playback thread if ABI latency requires it.

### Handoff contract

Every operation carries:

```cpp
struct AttemptKey {
    uint64_t session;
    uint64_t segment;
    uint64_t trackRevision;
};
```

Worker outputs are immutable messages:

```text
Opened(inventory, duration)
PacketReady(stream, sequence, timestamps, bytes)
SeekCompleted(actualDemuxPosition)
EndOfInput
Failed(error)
Cancelled
Closed
```

Rules:

- Exactly one thread owns each demuxer and AVIO instance throughout its lifetime.
- Core decisions consume immutable stream inventory.
- Separate bounded audio and video queues enforce packet and byte budgets.
- Reserve a control channel so EOF, errors, close and cancellation cannot be trapped behind media.
- Preserve packet ordering and address-stable immutable payloads.
- Stop and seek invalidate old work immediately.
- Discard stale generations at both delivery and consumption.
- Worker waits must wake on cancellation, including queue-capacity waits.
- Never synchronously join a potentially blocked worker from the frame loop.
- Require explicit close acknowledgement before freeing worker-owned resources.

Enable curl progress callbacks and `AVIOInterruptCB`. Check cancellation during metadata probing, skipped-packet loops and network transfers. Verify the device libcurl resolver behavior because synchronous DNS can defeat timeouts with `CURLOPT_NOSIGNAL`. [curl progress callback](https://curl.se/libcurl/c/CURLOPT_XFERINFOFUNCTION.html) · [curl resolver limitation](https://curl.se/libcurl/c/CURLOPT_NOSIGNAL.html)

**Acceptance target:** visible Back acknowledgement within 100 ms under an intentionally stalled HTTP transfer, with no stale playback starting afterward.

**Risk:** Concurrency introduces lifetime and cancellation races. Explicit ownership and generations are the mitigation.

## Decision 5 — Probe private, persistent storage under the installed application identity

**DECISION: Introduce `StateDirectory` and separate production data from QA staging immediately.**

Use these initial candidates:

| Installation environment | Candidate |
|---|---|
| Developer-mode native IPK | `/media/developer/.dev.ether.silowebos.native/` |
| Packaged native jail where the developer mount is unavailable | `/media/internal/.dev.ether.silowebos.native/`, only if the installed process proves it is writable and private |
| Platform-provided private application data directory | Prefer it when available and verified |
| Host development | `$XDG_STATE_HOME/silo/` or `$HOME/.local/state/silo/` |
| No verified persistent location | Explicit session-only mode with a visible warning |

The webOS Homebrew documentation describes `/media/developer` as writable in the developer jail and `/media/internal` as read-only there. A separate native-player implementation documents different mount permissions in another installation profile. These are useful candidates, not proof for Silo's installed profile. [webOS jailer documentation](https://www.webosbrew.org/develop/guides/vocabulary/) · [Native application deployment observations](https://raw.githubusercontent.com/plxnative/plx-native/main/docs/distribution.md)

LG also documents that disabling Developer Mode uninstalls developer-installed applications. Do not promise data survival across that event. [LG Developer Mode lifecycle](https://webostv.developer.lge.com/develop/getting-started/developer-mode-app)

### Atomic-write protocol

1. Open a validated, application-owned directory with mode `0700`. Reject symlinks and incorrect ownership.
2. Serialize and validate the complete new document in memory.
3. Create a unique temporary file in that same directory using `O_CREAT | O_EXCL | O_NOFOLLOW`, mode `0600`.
4. Write all bytes, handling short writes and interruptions.
5. Check `fsync(tempFd)` and `close()`.
6. Atomically replace the destination with `renameat()`.
7. Call `fsync(directoryFd)`.
8. Publish durable success only after every required operation succeeds.

Directory synchronization is a separate durability requirement. [Linux fsync documentation](https://man7.org/linux/man-pages/man2/fsync.2.html) · [Atomic rename semantics](https://man7.org/linux/man-pages/man2/rename.2.html)

Distinguish absent, inaccessible, corrupt, unsupported-schema, write-failed and durability-uncertain outcomes. Never overwrite an unreadable or corrupt store with an empty one.

Use hardened JSON for M3. Migrate to SQLite transactions for M4, with a reversible, tested import.

**Risk:** No persistent location has yet been established for this application on the target installation. Prove create, write, rename, reopen, relaunch and reboot from inside the installed app.

## Decision 6 — Single bounded command queue with explicit completion

**DECISION: All externally initiated mutations pass through the frame-owned controller.**

Extend `ShellRuntime`'s existing 64-slot FIFO.

Each command contains an ID, enqueue sequence, route generation, optional attempt key, operation, validated payload and deadline.

Contract:

- FIFO ordering at successful enqueue under one mutex.
- Initial capacity of 64, with reserved admission for Back/Stop.
- Bounded payloads and an independent total byte limit.
- Apply at most 16 ordinary commands or 2 ms of command work per frame.
- Never coalesce Enter, Back, add, remove or track selection.
- Coalesce continuous scrub updates only under an explicit latest-target policy.
- Never execute callbacks while holding the queue mutex.
- Invalidate route-scoped queued work when the route changes.
- Cancel superseded opens, including Enter followed by Back in one batch.

HTTP behavior:

| Situation | Response |
|---|---|
| Invalid authentication | `401` |
| Invalid request | `400` |
| Unknown source | `404` |
| Stale generation or conflicting action | `409` |
| Queue full or stopping | `503` |
| Accepted asynchronous operation | `202` with command ID |
| Completed operation | Explicit result and resulting revision |

Preserve `/input` compatibility by keeping its existing `200` admission response with an added command ID and `queued: true`. It must not imply execution success.

Provide bounded completion records through `GET /commands/{id}`. Retain the latest 256 records for up to 60 seconds. Terminal states are `Applied`, `Rejected`, `Cancelled`, `Failed` or `Expired`.

Source mutations are successful only after durable persistence succeeds. A disconnected HTTP client must not leave the application waiting.

**Why:** Physical and debug input should exercise identical application semantics.

**Risk:** Delayed commands may otherwise affect a different screen or playback attempt. Route and attempt identity prevent that.

## Decision 7 — M4 is a focused standalone library

**DECISION: Build a complete personal-media viewing experience around existing sources, including basic SMB2/3 browsing.**

The revised direction takes precedence over the roadmap's narrower M4 description. Basic track selection, subtitles, resume and OSD belong in M3. M6 expands them.

### Required M4 surface

| Screen | Minimum usable behavior |
|---|---|
| Home | Continue Watching, Recently Added, Movies, Series, useful empty state |
| Library | Virtualized poster grid, folders, watched filters, stable ordering |
| Detail | Artwork, title, year, synopsis when available, duration, Resume, Restart, Versions |
| Series | Seasons, episodes, episode progress, next unwatched episode |
| Search | Local title search with remote keyboard and immediate filtering |
| Sources | Local files/folders, HTTP originals, SMB2/3, add/edit/remove/retry/rescan |
| Player | Minimal transport OSD, timeline, tracks, subtitles, technical information |
| Settings | Essential playback preferences, source management, storage and diagnostics |

Maintain the five-destination navigation limit in the revised spec.

Use SQLite, stable item/version identifiers, local artwork and sidecars, embedded metadata, bounded image decoding and texture caching. Keep the 120 ms focus animation and 150 ms settled-focus hero dwell as initial parameters.

**Explicitly exclude** mandatory accounts, internet scraping, recommendation engines, downloads, plugin systems, DLNA, NFS, optical-disc menus, speculative transcoding, elaborate settings trees, and web-app parity work.

**Risk:** SMB and artwork can consume the milestone. Deliver the entire local/HTTP library workflow first, then integrate SMB behind the same source interface. If SMB remains unqualified, record that disposition explicitly.

## Decision 8 — Build a deterministic playback contract harness

**DECISION: Add a scripted adapter, synthetic packet source, virtual clock and end-to-end headless controller.**

The current recording adapter creates presentation immediately from accepted video. Its flush does not model a generation change, and EOS is immediately settled.

One existing test named `"m3 core refuses unsupported routes instead of substituting"` opens the supported clear fixture and checks only window ID propagation.

That is insufficient coverage.

Build these components:

- **ScriptedPipelineAdapter** using the real `CallbackDispatch`, `EosTracker`, `SeekSetup` and callback registry where possible.
- **ScriptedPacketSource** capable of arbitrary timestamps, interleaving, queue pressure, EOF, errors, seek results and metadata.
- **VirtualClock** supporting arbitrary starting epochs and deterministic event ordering.
- **Packet ledger** tracking stream, segment, sequence, payload hash, enqueue, refusal and acceptance.
- **Headless production controller** driving the actual Sources → Player → Sources path through HTTP.

Required scenarios include:

- Inline, delayed, duplicated and missing Load/Play callbacks.
- Accepted feeds with zero frames.
- Frozen PTS after genuine playback.
- Asymmetric BufferFull and permanently refused heads.
- Queue rejection followed by byte-identical retry.
- Conversion growth beyond queue capacity.
- Forward, backward, paused and near-EOF seeks.
- Failed or deferred segment setup.
- Old callbacks arriving during new attempts.
- Synchronous, stale, duplicated, missing and wrong-request EOS.
- Cancellation during probe, read, seek and queue blocking.
- TrueHD + AAC, DTS profiles, malformed DV configurations and HDR10+ preservation.
- Loop intervals of 8, 16, 25 and 50 ms.

Run seeded randomized traces in addition to deterministic cases. Retain failing seeds.

**Risk:** An elaborate fake can encode the same assumptions as the implementation. Use independent expected packet ledgers, real FFmpeg fixtures and recorded device callback traces.

## Decision 9 — Evidence-driven device qualification

**DECISION: Extend the existing qualification runner. Every claimed pass must be reproducible from archived evidence.**

`tools/tv_run.py` already contains substantial identity, EOS and teardown validation. Preserve it.

Each run must retain:

- Git revision, packaged ELF SHA-256, fixture identity and unique run ID.
- Device model, board, firmware, platform code and observed output configuration.
- Raw immutable snapshots, ordered callback events and command transcript.
- Expected route, original stream inventory and actual wire declaration.
- Timing, queue occupancy, accepted endpoints, refusal counts, errors and teardown.
- Screenshots where GLES is the subject.
- Independent audio/panel observations when those are the claim.
- Machine-readable verdict and exact failure reason.

For controlled HTTP fixtures, establish identity through an independently verified immutable test-server manifest and transfer evidence. The existing runner requires device hashes for successful artifact verification, while the spike intentionally leaves its network fixture hash unavailable. Design a separate explicit network identity contract. Never manufacture a matching device hash.

### Minimum batch per milestone

| Milestone | What must be demonstrated |
|---|---|
| M1 | Matched H.264/AAC, HEVC, long AAC, high-bitrate DTS, VP9/AV1 controls, HDR/DV profile samples, negative routes, packet pressure, two seeks, switch, subtitles, EOS and teardown |
| M2 | Physical remote and debug equivalence, all seats, focus-loss recovery, screenshot probes, animation settlement, zero present errors, playback overlay regression |
| M3 | Cold independent launch, local and HTTP playback, pause/resume, forward/back seek, explicit audio selection, subtitle selection, cancellation, interruption, stop/reopen, relaunch resume and natural-end retirement |
| M4 | Real library scan, SMB qualification, browsing/search/details, artwork pressure, offline recovery, exact focus restoration, resume after reboot |
| M5 | Optional authentication, original-version resolution, account isolation, expired-link recovery, independent playback during Ether outage |
| M6 | Profile-specific fidelity matrix, sustained audio and sync, track switching, subtitle positioning, chapters and timing controls |
| M7 | Multi-hour soak, repeated playback cycles, suspend/resume, network changes, storage exhaustion, release-package verification and regression matrix |

For every successful playback case require advancing presentation, expected selected-stream packet accounting, bounded queues, no unexplained errors, expected seek landings, exact EOS settlement when appropriate, and successful unload. User cancellation has a different expected outcome.

Adopt initial performance gates of 30 repeated open/stop cycles, a two-hour continuous playback soak, and no unexplained sustained memory growth after warm-up. Measure remote responsiveness and A/V behavior independently.

**Risk:** SSH, `/state`, and GLES screenshots cannot independently prove visible panel video, DV mode, FEL contribution, receiver passthrough or audible synchronization. Those rows must remain unverified until an appropriate observation exists.

## Decision 10 — Protect identity, evidence and lifecycle now

**DECISION: Treat these as product invariants before expanding features.**

Five additional pitfalls deserve explicit rulings.

1. **Media identity must not be a URL.** Use stable source, item and version identifiers. Signed URLs expire. Distinct cuts of a movie must not share resume positions accidentally.
2. **Remove automatic version substitution.** `SourceResolver::resolve()` currently returns the first available supported source. Require an exact requested version unless an equivalence relationship is verified or the viewer chooses another.
3. **Separate QA control from shared `/tmp`.** Current mode `0777` staging permits other writable-context participants to influence spike selection and inputs. Production must ignore spike configuration entirely. Never store credentials or authoritative state there.
4. **Protect the host gates.** `CMakeLists.txt:40–41` adds `playback_core.cpp` unconditionally while demuxer and converter implementations remain FFmpeg-conditional. This introduces a likely no-FFmpeg host link regression. Ensure the full qualification build requires FFmpeg, curl and libass, and verify that the expected media tests actually execute.
5. **Do not infer playback quality from transport.** The adapter recognizes Feed success by substring matching `"Ok"` (`starfish_pipeline.cpp:319`). Replace permissive response matching with a validated observed response contract. Unknown responses must fail explicitly.

**Risk:** A polished library can conceal incorrect version selection, unsafe state handling and optimistic playback reporting. These defects become much more expensive after persistence and discovery are widely integrated.

---

# 3. The exact next 10 work items

Execute these in order. Each item must be independently reviewable and revertible.

The standing integration gate is the full host suite, ASan/UBSan/LSan, Valgrind, ARM cross-build and the applicable scripted device checks. Add TSan for concurrent host components. Preserve complete failure output.

## 1. Fix session termination and establish the regression harness

**Scope:** Extract the normal session controller from `main.cpp`, fix Back destruction ordering, introduce a fake clock and scripted backend.

**Acceptance criteria**

- Back during loading, playing, paused and draining terminates safely.
- Exactly one unload per successful Load.
- No stale pointer access or double stop.
- Terminal outcome and teardown outcome survive session destruction.
- Regression tests reproduce the current timeout and frozen-presentation defects before their fixes.
- Full media-enabled host build and documented minimal host configuration are both validated.

## 2. Restore playback lifecycle and recovery guarantees

**Scope:** Unify the clock, integrate recovery watchdogs, repair readiness, seek, scheduler and EOS handling.

**Acceptance criteria**

- Every timeout passes boundary tests at zero and realistic monotonic epochs.
- No first frame, frozen presentation, failed seek, missing EOS and blocked rearm all terminate within their respective budgets.
- Fresh post-seek callback and target-window evidence are mandatory.
- No completion with zero frames or pending landing.
- Exact generation/request EOS matching.
- Pause and resume preserve pacing, with no paused feed.
- Every rejected selected packet is eventually accepted identically or explicitly accounted for by termination.

## 3. Make the route planner fidelity-complete

**Scope:** Immutable stream inventory, typed route disposition, DV/HDR metadata, profile-aware audio and explicit choice.

**Acceptance criteria**

- TrueHD + AAC yields `AudioChoiceRequired` with zero pipeline calls.
- Explicit AAC selection feeds only the original AAC track.
- Unsupported single-track audio refuses before Load.
- DTS profile variants receive the intended wire declaration.
- Tagged, malformed and ambiguous DV never enter plain HEVC/AV1.
- HDR10+, DV RPU and EL preservation are tested across conversion and seek.
- Post-conversion oversized packets fail immediately.
- Probe rewind failure cannot silently skip media.
- Ordinary playback has no reachable quality-reducing conversion route.

## 4. Establish command ownership and truthful observability

**Scope:** Bounded command/completion queue, immutable production snapshots, redaction and authenticated debug handlers.

**Acceptance criteria**

- HTTP workers never access live UI, session or demux state.
- Physical remote and HTTP commands use the same controller.
- Saturation, ordering, cancellation, stale commands and shutdown are tested.
- `/state` exposes schema v1 for the production session, including terminal evidence.
- Unknown observations serialize as `null`.
- Signed URLs, credentials and bearer tokens are absent from logs, responses, snapshots, screenshots and persisted display fields.
- Concurrent stress tests are clean under TSan.

## 5. Introduce cancellable asynchronous media I/O

**Scope:** Move file and HTTP open, probe, reads, conversion, seek and close behind the worker contract.

**Acceptance criteria**

- Back visibly responds within 100 ms during deliberately stalled transfers.
- Cancellation works during open, probe, read, seek and full-queue blocking.
- Stale attempts cannot issue a late Load or feed a new session.
- Memory remains bounded under multi-gigabyte non-range responses.
- Invalid ranges, changed resource identity, redirects, short responses and disconnects produce classified failures.
- No frame-thread worker join or blocking curl operation.
- Recovery scheduler throughput remains intact on high-rate synthetic traces.

## 6. Qualify durable storage and repair resume semantics

**Scope:** In-app path probe, hardened atomic JSON storage, stable media identity and explicit resume policy.

**Acceptance criteria**

- Installed-process create/write/rename/read evidence recorded for each supported installation profile.
- State survives relaunch and verified reboot.
- Corruption, permission failure, full disk and interrupted writes preserve recoverable state.
- Failed persistence never reports successful durable completion.
- Unobserved position never replaces a saved resume point.
- Progress checkpoints occur periodically and on pause, stop and lifecycle changes.
- Natural completion retires Continue Watching. User stop does not.
- No raw signed URL is used as a permanent media identity.

## 7. Unify the M1 qualification harness and production video plane

**Scope:** Port the legacy scenarios onto the shared core, establish exported-window readiness, remove hello rendering from playback, and adapt both QA runners.

**Acceptance criteria**

- Missing exported window fails before Load after a bounded wait.
- Production playback presents only a transparent UI overlay, subtitles and intentional OSD.
- The shared core runs the normal, range, pressure, seek, HDR, subtitle and switch qualification scenarios.
- Archived legacy and shared-core runs use matched fixtures and comparable evidence.
- `tv_assert_shell.py` can explicitly exercise its shell fixture while production navigation has a separate test flow.
- No regression in established transport and recovery cases.
- Delete the legacy orchestration only after equivalent shared-core device evidence exists.

## 8. Finish and qualify M3 as a standalone player

**Scope:** Complete real source entry, navigation, essential Home, transport OSD, track selection, subtitles, cancellation and restoration.

**Acceptance criteria**

A viewer can complete this entirely with the remote:

```text
Cold launch
→ Add source
→ Select a file
→ Play
→ Pause and resume
→ Seek forward and backward
→ Select audio
→ Enable subtitles
→ Stop
→ Return to the originating item
→ Relaunch
→ Resume from Continue Watching
→ Reach natural completion
```

Additionally:

- The visibly focused item is the one opened.
- Long lists scroll correctly.
- Back cancels a pending open.
- Unsupported tracks, unavailable sources and network failures provide recovery actions.
- Supported track changes preserve the playback session.
- The M3 TV batch passes every machine-observable criterion, with independent output evidence separately recorded.

**This is the principal milestone. Do not begin substantial catalog development before it.**

## 9. Deliver and qualify the M4 library

**Scope:** SQLite migration, source scanning, SMB2/3 integration, Home, Library, Detail, Series, Search, artwork and version selection.

**Acceptance criteria**

- Existing M3 state imports without losing progress.
- A mixed library of at least 1,000 test items remains navigable with bounded texture and metadata memory.
- One activation resumes Continue Watching.
- Search, episode navigation and explicit version selection work without Ether.
- Artwork arrival never moves focus.
- Returning from playback restores exact item and scroll position.
- Source disappearance, reconnection and interrupted scans preserve library consistency.
- A real local/network viewing workflow passes on TV.

## 10. Complete M5–M7 through three independent release gates

**Scope:** Optional Ether integration, advanced playback qualification and release hardening. Keep these as distinct subsequent milestones within the final workstream.

| Gate | Acceptance criteria |
|---|---|
| M5 | Optional account setup, original-only resolution, version identity, isolated progress synchronization, token renewal and independent playback during server failure |
| M6 | Chapters, supported seamless audio/subtitle switching, sidecars, bitmap/text subtitles, delay controls, qualified HDR/DV/audio matrix and explicit unsupported dispositions |
| M7 | Soak and lifecycle tests, memory and latency budgets, accessibility, error recovery, production package inspection, debug and spike isolation, reproducible installation and rollback |

Reconcile the Product Acceptance Matrix, update source documentation, refresh OpenWiki through its documented maintenance process and verify the completed generation run. Archive the final device evidence.

**Exit condition:** A release candidate can be built and evaluated without undocumented setup or silent fidelity compromises. Owner acceptance remains a distinct status.

---

# 4. Risks of proceeding without the owner

| Risk | Severity | Decision |
|---|---|---|
| Incorrectly claiming DV, FEL or receiver passthrough | Critical | Keep output qualification independent from transport results. |
| Losing the only device-proven playback reference | Critical | Freeze and retain legacy QA until matched qualification succeeds. |
| Shipping a fidelity-reducing compatibility workaround | Critical | Explicitly refuse the route. Do not authorize conversion or stripping. |
| Losing library history through installation or storage assumptions | High | Verify the actual installed sandbox, transactional persistence and reboot behavior. |
| Misjudging the owner's audio-language or accessibility preferences | High | Provide explicit choices and reversible per-item preferences. |
| Developing against one particular firmware's private ABI | High | Key qualification by device and firmware. Requalify after firmware changes. |
| Confusing automated input coverage with actual viewing quality | High | Preserve separate physical-remote, panel and audio evidence requirements. |
| Expanding product scope before playback is dependable | High | Enforce the M3 standalone acceptance gate. |

I would continue autonomous engineering, reversible defaults, device qualification, packaging and release-candidate preparation. I would not manufacture owner acceptance, waive failed fidelity criteria, change persistent TV settings, or declare the application a daily-driver replacement without the corresponding evidence.

**The governing principle for the remaining work is that every playback attempt must have an accountable outcome.** The application should be able to explain exactly which source, version, video layers and audio track it consumed, what it submitted, what the firmware actually reported, and what remains unknown.

That is the foundation required for both the playback quality and the effortless UI you want.
