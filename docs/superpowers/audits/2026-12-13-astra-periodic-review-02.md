# Periodic Astra review - 2026-12-13T20:55:24+05:30

Reviewed range: `15d3840..HEAD` (6 commits), tip `686f0e9`.

# 1. VERDICT — STOP-AND-FIX

The previous review identified missing contracts and production integration. This pass establishes that **three newly implemented contracts are themselves unsafe to integrate**. The media worker loses reclamation acknowledgements, the state worker can overwrite an existing store, and the Ether resolver authorizes playback without proof of the selected release. Several earlier P0s also remain in production despite being recorded as resolved. I am withdrawing clearance to proceed directly with C2/Q2 integration until those defects are corrected.

### Review evidence

I reviewed the committed audit history, plans, specifications, progress ledger, and the complete requested diff against the current tree.

| Evidence | Result |
|---|---|
| Baseline | `15d3840` |
| Reviewed HEAD | `686f0e9` |
| Commits | `d1927af` ER, `7f61e67` W, `686f0e9` I2 |
| Diff | 10 files, 3,441 insertions, 5 deletions |
| Qualified host unit build | PASS |
| Existing host suite | 391 passed, 1 skipped, 9,911 assertions |
| Additional adversarial probes | Multiple reproducible contract violations |
| Test inventory checker | PASS |
| `git diff --check` | PASS |
| Cross-build, sanitizers, Mesa, installed TV | Unverified in this pass |
| Live Ether and TorBox | Unverified in this pass |

I ran the host build and additional diagnostics in a disposable container with the checkout mounted read-only. I also checked the available Go server source, including its existing uncommitted changes. That establishes implementation behavior, without establishing what is deployed.

**No repository files were modified. The working tree remains clean.**

# 2. REGRESSIONS AND LEDGER RECONCILIATION

The last written review covered through `5c5a1bf`. The requested comparison starts later, at `15d3840`. I distinguish intervening remediation from defects introduced by the three new commits.

There is no substantial production-path change in the requested diff. The new workers are compiled into the executable but remain unused. Ether playback resolution is registered in the unit target only.

See `CMakeLists.txt:40–44,83,124–132` and `src/main.cpp:617–624,1134–1159`.

## 2.1 Claims that do not survive inspection

| Ledger claim | Finding |
|---|---|
| `progress.md:834–838` — 13 sanitized Ether fixtures and strict parsing | **Incorrect.** There are 12 tracked files under `tests/fixtures/ether/`. Important plan inconsistencies still pass admission. |
| `progress.md:839–844` — accessibility tracks cannot outrank programme audio | **Incomplete.** `src/player/demuxer.cpp:336–341` ignores `AV_DISPOSITION_VISUAL_IMPAIRED`. |
| `progress.md:855–863` — unified Ether transport verified through the session | **Partially verified.** The conflicting declarations are gone. `tests/unit/test_ether_headers_join.cpp:21–31` does not exercise a real request through the client. |
| `progress.md:865–870` — Enter followed by Back cannot leave a pending attempt | **False in production.** Physical Back bypasses the runtime queue. `src/main.cpp:1010–1014,1110–1119,1222`. |
| `progress.md:875–881` — reliable attempt-specific closure and redirect continuity | **Incomplete.** I2 loses close acknowledgements across replacement. A newly appearing validator can incorrectly authorize a changed resource path. |
| `progress.md:882–887` — inventory prevents another missing packet and malformed UTF-8 is rejected | **Overstated.** The checker cannot discover an entirely absent packet. The UTF-8 validator accepts overlong three-byte sequences, surrogates and out-of-range scalars. `tools/check_test_inventory.py:112–138`, `src/ui/text_entry.cpp:62–78`. |
| `progress.md:903–908` — refused HDR signalling fails before any packet is fed | **False for deferred signalling.** Reproduced with 16 packets fed after rejection. |
| `progress.md:909–912` — retained terminal evidence is published through `/state` | **False in the executable.** The helper exists. Production still builds its own JSON and clears it during teardown. `src/main.cpp:685–698,1193–1221`. |
| `progress.md:913–918` — durable save decides Applied versus Rejected, Back cancels Add | **False on both counts.** A failed write receives Applied and physical Back never reaches the editor. |

The ledger ends at commit `c8ce39c`, before all three commits under review. ER, W and I2 therefore have **no committed completion record yet**.

## 2.2 Direct divergence from my previous decision

`docs/superpowers/audits/2026-12-13-astra-review2.md:538–559` explicitly required quarantine of unprovable Ether offers.

The new resolver does this:

- Returns `PlaybackKind::Playable`.
- Returns a raw stream URI.
- Explicitly records the concrete release binding as unknown.

See `src/ether/playback.cpp:313–325`.

Worse, `tests/unit/test_ether_playback.cpp:152–166` positively requires this outcome. The suite now protects behavior contrary to the product specification.

**Reverse that expectation before any Ether integration.**

## 2.3 Earlier repairs that genuinely landed

I independently confirmed the following.

- Packet O is present, including text layout, printable glyph coverage and overlay paint. The correction at `progress.md:849–854` is substantiated.
- ET and EA share the transport types.
- `PlaybackCore` consumes the qualified audio route builder. See `src/player/playback_core.cpp:147–207`.
- Separate startup deadlines, frozen presentation detection and decoder failure precedence have materially improved. See `src/player/playback_core.cpp:495–505,576–642`.
- Losing an established HTTP validator now fails the attempt. See `src/player/range_avio.cpp:374–391`.
- The URL keyboard and Add screen exist and are compiled.

I would retain these changes. The integration claims need to be narrowed to the guarantees actually demonstrated.

# 3. REMAINING DEFECTS

P0 blocks integration or violates a hard product rule. P1 blocks standalone product acceptance. P2 is material engineering debt with a defined failure scenario.

## P0 — Release and integration blockers

### P0.1 — Required HDR signalling can fail while playback proceeds

**Production defect.**

`src/player/playback_core.cpp:325–337` treats a successful return from `setHdrInfo()` as confirmed signalling.

`src/player/starfish_pipeline.cpp:537–552` returns success when it merely stores the payload for a later callback.

When the actual firmware call fails, `src/player/pipeline_adapter.cpp:215–234` records an error string. `src/player/starfish_pipeline.cpp:792–815` still proceeds to Play.

My host diagnostic produced:

```text
HDR lastError=setHdrInfo failed
accepted=true
hdrInfoOk=0
feedCount=16
```

This uses the real callback dispatch and core with a recording adapter. Actual panel output remains unknown.

A second callback race exists at `pipeline_adapter.cpp:119–131`. Two LoadCompleted events before the first Play commit can both request Play. I reproduced both requests.

**Decision:** Require explicit pending, accepted and failed signalling states. A mandatory signalling failure terminates the attempt before Feed. Reserve Play exactly once per load generation.

### P0.2 — The new media worker breaks attempt identity

**Introduced by `686f0e9`.**

Contract A requires a new segment on seek and a new track revision on selection. See `src/player/media_io.hpp:14–23`.

The implementation accepts commands only when the complete key equals the current key. See `src/player/media_io_worker.cpp:93–105,202–222,491–501`.

Consequently:

- A seek carrying its correct new segment is refused.
- A seek carrying the old segment is admitted.
- Previously queued packets and EOF retain valid-looking identities.
- Selection has no positive completion event.
- A selected subtitle stream is validated and subsequently filtered out at `media_io_worker.cpp:231–246,280–285`.

The probe confirmed:

```text
new segment seek admission=false
same key=true
```

A viewer can seek or switch tracks and receive packets belonging to the previous selection under the same identity.

Additionally, a producer blocked inside `IoHandoff::pushPacket()` cannot wake for an ordinary seek or selection command. The worker signals a different condition variable.

See `media_io_worker.cpp:105,293–299,338` and `io_handoff.cpp:149–162`.

With a one-packet lane, I admitted a seek and observed no completion while the lane remained full. A controller waiting for that completion before consuming media can deadlock.

### P0.3 — Close acknowledgement can disappear or be fabricated

**Introduced by I2.**

`src/player/media_io_worker.cpp:396–416` settles whichever attempt is currently referenced. `open()` replaces that reference at `462–487`.

I exercised this sequence against the real loopback HTTP stall fixture:

1. Open A and stall its initial HTTP transfer.
2. Request close A.
3. Immediately open B.
4. Release the stalled response.
5. Observe B open successfully.
6. Wait for A's close acknowledgement.

```text
bOpened=1
waitClosed(A)=0
```

The reverse ordering is also unsafe. At `media_io_worker.cpp:535–549`, closing a superseded attempt immediately acknowledges reclamation without establishing whether its in-flight transfer has actually returned.

`src/player/io_handoff.cpp:119–124` leaves existing packets queued on close. I successfully retrieved a video packet after `waitClosed()` reported success.

**Decision:** Reclamation belongs to the attempt that owns the resources. Preserve that ownership independently of the currently requested attempt. Invalidate queued delivery immediately. Acknowledge only after actual closure.

### P0.4 — The new state worker can destroy existing persistent state

**Introduced by `7f61e67`.**

`src/media/state_worker.cpp:56–63,199–241,255–267,341–368` starts with empty models and permits mutations before loading existing stores.

I created one durable worker, added source A and destroyed it. I then created another worker on the same directory and added B through the public API without first issuing `load()`.

```text
after two workers with no load:
count=1 first=https://b.example/two
```

A was overwritten.

The same admission defect permits a premature flush to replace existing stores, including files whose corruption has never been observed.

The public contract at `state_worker.hpp:75–110` does not enforce initialization ordering.

**Decision:** A durable worker must initialize before executing mutations. It may queue operations during initialization. Failed or uncertain stores remain independently blocked until explicit recovery.

### P0.5 — Ether can authorize an unverified, denied or inconsistent plan

**Introduced by `d1927af`.**

I used the existing sanitized fixtures and injected transport. Every following case returned playable.

| Fault injected | Observed |
|---|---|
| Capabilities returned `allowed=false` | Playable after failed refresh |
| HTTP 200 carrying a playable plan | Playable |
| Missing plan source | Playable |
| Different `plan_attempt_key` | Playable |
| Negative player start position | Playable |
| Inconsistent selected audio ID | Playable |
| Unknown concrete release binding | Playable |

Relevant implementation:

- `src/ether/session.cpp:207–213`
- `src/ether/playback.cpp:138–155,174–177,252–273,313–325`
- `src/ether/contract.cpp:389–390,444–474`

Contract references are `docs/ether/api.md:249–261,319–353`.

The fundamental identity issue remains. In the available Go checkout:

- `internal/frontends/silo/source_offers.go:22–25` constructs Auto offers.
- `internal/sessions/version_handles.go:458–469` permits alternative release resolution.
- `internal/frontends/silo/playback.go:468` populates echoed identities from the requested file ID.

Matching request echoes cannot establish the effective concrete release.

**Decision:** Return an explicitly unverified, non-playable result until the server supplies an enforceable exact-release guarantee. Require that guarantee throughout resolution, delivery and renewal. Preserve the plan's selected tracks and timeline through to actual stream verification.

### P0.6 — Production playback still blocks the remote and frame loop

`src/main.cpp:617–624,1103–1159,1177` owns the demuxer and synchronously drives the session.

`src/media/player_session.cpp:153–168` re-probes the URI and opens the demuxer without a caller-controlled stop source.

`src/player/playback_core.cpp:359–425,720,764` still performs media reads, conversion, seek and teardown.

`src/player/range_avio.cpp:244–254` permits a 10-second connection timeout and 60-second transfer timeout.

A stalled TorBox request can therefore prevent Wayland input dispatch, cancellation, rendering and command completion. A bounded packet count does nothing to constrain the duration of a blocking read.

Unload and callback draining also require examination at `starfish_pipeline.cpp:67–98,375–400`.

C2 remains mandatory. Integrating the present I2 implementation would transfer several correctness failures into this production path.

### P0.7 — Signed URLs leak and failed saves report success

`src/main.cpp:1117,1148–1149` places raw resource URIs into status text and logs. Status and element text enter the debug snapshot through `src/platform/shell_runtime.cpp:279–292`.

`src/main.cpp:659–671,1139–1140` uses the full URI as persistent media identity.

`src/media/library_store.cpp:166–175` serializes the identity and source URI. `sources_model.cpp:110` also persists source data.

The stores still live beside staged media at `main.cpp:611,651`, potentially under `/tmp` according to `src/platform/qa_launch.cpp:83`.

Separately, `shell_runtime.cpp:73–89,183–191,227–234` ignores save failure after changing the visible model.

My diagnostic submitted a source to a missing parent directory:

```text
add to missing parent Applied=true
```

A viewer sees a successful save, restarts the TV and loses the source. A signed link may additionally remain in logs and persistent history.

**Decision:** Use verified private storage, opaque media identities, explicitly classified sensitive resource data, and completion driven by the committed state result. Ephemeral storage must be disclosed as such.

### P0.8 — Automatic audio selection can still silently demote quality

`src/player/load_payload.cpp:37–49,104–130` gives unrecognized codec families priority zero. That includes lossless families such as ALAC and PCM. AC-3 receives priority one.

`src/player/playback_core.cpp:170–208` chooses the highest numeric priority among programme tracks without honoring the observed default disposition.

A default lossless programme track with an accompanying AC-3 compatibility track can therefore select AC-3 automatically before the unsupported preferred route ever reaches the explicit chooser.

Likewise, visually impaired audio description can be classified as ordinary programme audio because `demuxer.cpp:336–341` lacks that disposition.

Preserve intended programme identity independently of route support. Ambiguous choices and unsupported preferred tracks require explicit viewer selection.

### P0.9 — HTTP resource continuity and Ether authorization remain unsafe

`src/player/range_avio.cpp:92–109,244–254,374–406` permits HTTPS-to-HTTP redirects and excludes query parameters from effective-resource comparison.

It also installs a newly observed validator before deciding whether a changed path is permissible.

A first response from resource A without a validator followed by resource B with a newly appearing ETag can pass continuity checks. That ETag says nothing about A.

For Ether, `src/ether/http_client.cpp:148–165` follows redirects automatically and drops the JSON body for DELETE. The contract requires authenticated media requests and structured termination data at `docs/ether/api.md:375–398`.

`src/player/media_io.hpp:82` accepts a string resource. `range_avio.cpp:233–236` constructs only the Range header. There is no complete path for an origin-scoped Ether media grant.

Require explicit redirect policy, prohibit protocol downgrades, and distinguish signed CDN delegation from authenticated Ether requests. Unknown continuity must never authorize splicing resources.

## P1 — Standalone acceptance blockers

| Defect | Concrete failure |
|---|---|
| **Paused seek traps the session** | A paused seek publishes Seeking, which `play()` refuses. The paused core cannot feed or land. Reproduced. `src/media/player_session.cpp:75–77,242–249,264–277`, `playback_core.cpp:548–550,629–630,656–660`. |
| **Failed cleanup becomes successful** | Stop after a failed unload, then stop again. The second call reports successful cleanup without another unload. Reproduced with exactly one unload call. `player_session.cpp:287–318`. |
| **Seek and startup sequencing remains permissive** | Feed continues after deferred or failed decode-time/segment setup. Startup can count an accepted segment despite failed decode-time setup. `starfish_pipeline.cpp:292–314,714–765`. The five-second landing tolerance can certify an unchanged position following a short seek. `playback_core.hpp:102–106`. |
| **Malformed DV declaration can disappear** | A malformed DOVI side-data record becomes `hasDovi=false`. Only `dvhe` and `dvh1` receive the independent tag guard. Other containers can reach ordinary HEVC/AV1 routing. `demuxer.cpp:160–165,205–206,376–380`, `playback_core.cpp:109–135`. Escalate to P0 for any admitted affected route. |
| **Physical and debug commands diverge** | Remote Back is consumed outside the FIFO. Remote Enter coalesces through an atomic flag. Debug player commands receive IDs and immediate rejection. `src/main.cpp:1005–1048,1060–1069`. |
| **The audio chooser is destroyed** | `PlayerSession` correctly leaves the resource open in ChoosingAudio, but `main` interprets the false return as terminal failure and destroys it. `player_session.cpp:182–189`, `main.cpp:1143–1159`. |
| **Production evidence is misleading** | Opening sets Playing status. Video-only playback can report audio passthrough. Teardown destroys terminal evidence. `main.cpp:1143–1149,1193–1219,685–698`. The new helper also assigns aggregate buffer-full counts to both streams. `playback_evidence.cpp:186,209–217`. |
| **Persistence can become unreadable** | An oversized library successfully saves and then fails its own 4 MiB read limit. Reproduced. `src/media/json_store.cpp:16,108–112,134–150`. First-play completion can disappear because `library_store.cpp:214–219` updates existing entries only. |
| **Uncertain writes permit subsequent rollback** | W re-reads files to infer the outcome after save failure and retains the old in-memory model. A subsequent mutation can overwrite a rename that succeeded before directory synchronization failed. `state_worker.cpp:28–46,404–442`, `json_store.cpp:196–206`. |
| **Cancellation can consume an entire CPU core** | Cancel following failed open leaves the worker's wait predicate continuously true. Settlement explicitly excludes failed attempts. `media_io_worker.cpp:117–119,387–390,416`. Measured approximately 245 ms CPU during 250 ms elapsed. |
| **Worker accounting and delivery are incomplete** | Conversion failure produced one packet read and zero accounted. Oversized packets have the same defect. Ordinary controls, including EOF, can expire after bounded retries. `media_io_worker.cpp:310–341,350–384`. |
| **Remote-only recovery is incomplete** | Unavailable rows cannot receive focus, preventing recovery actions. No real playback HUD, track selection, subtitle controls or visible seek timeline exist. `src/ui/sources_screen.cpp:57–71,175–215`, `main.cpp:1015–1023,1223–1226`. |
| **Ether session lifecycle is incomplete** | The real client's HTTP status error precedes the session's 401 handling. Rejected started sessions have no coordinated cleanup. `src/ether/session.cpp:181–195`, `src/ether/playback.cpp:205–325`. |

## P2 — Correctness and maintenance debt

- **Route generations.** Add opens and closes without incrementing generation or updating the route identifier. A queued activation can operate on the next screen. `src/platform/shell_runtime.cpp:181–219,270–275`.
- **Long URL editing.** The editor lacks a useful scrolling viewport and explicit full-buffer feedback. The viewer can lose sight of the caret or fail to notice refused input. `src/ui/text_entry.cpp:115–127,244–247,280–285`.
- **Protocol classification.** SMB, DLNA, NFS and FTP are misclassified as Ether. `src/media/source_resolver.cpp:51–68`. This becomes dangerous when Ether support is enabled.
- **HTTP scheme handling.** I2's lowercase prefix check disagrees with the resolver's case-insensitive classification. `src/player/media_io_worker.cpp:25–27,166–168`. A valid uppercase HTTP scheme can take a different media path.
- **Clock-based ordering.** W can reject a newer revision after the television's wall clock moves backwards. Its revision history is process-local. `src/media/state_worker.cpp:450–473`.

# 4. ARCHITECTURE AND DIRECTION

## Keep the decomposition, reduce the number of owners

The revised product scope is correct. The project needs one excellent native direct-play engine with two ways to obtain the exact resource.

```text
Remote + authenticated debug commands
                  │
             Application
           ┌──────┴──────┐
      Navigation      StateWorker
           │
    Playback request
           │
     Resource resolution
      ┌────┴─────┐
  Direct HTTP   Ether
      └────┬─────┘
    Exact playable resource
           │
      PlayerSession
      ┌────┴─────────────┐
  MediaIoWorker     PlaybackCore
  FFmpeg / AVIO     FeedScheduler
  Bitstream         Starfish adapter
  Subtitles              │
      └──────────┬───────┘
           Evidence
```

### Retain

- `PlayerSession` as the application-facing lifecycle and selection authority.
- `PlaybackCore` as the bounded playback controller.
- The existing scheduler, packet queues and Starfish adapter.
- `MediaIoWorker` as the exclusive owner of media I/O after its contract repairs.
- `StateWorker` as the exclusive persistent mutation authority after initialization and uncertainty repairs.
- Existing UI primitives, text layout and transparent composition.

### Merge or delete

| Current duplication | Decision |
|---|---|
| Frame-owned playback in `main.cpp` and asynchronous I2 | Remove direct demux ownership through C2/X2. |
| Production `/state`, `PlaybackEvidence` and spike diagnostics | One session evidence schema with diagnostic extensions. |
| Physical atomics, player intent results, shell FIFO | One ordered application command service. |
| Direct `LibraryStore` and `SourcesModel` writes alongside W | Remove production write access outside W. |
| `redactForDisplay()` in `sources_screen.cpp:30–48` | Replace with the shared resource presentation policy. |
| Ether plan parsing in both `contract.cpp` and `playback.cpp:205–250` | Parse once into a complete typed contract, validate once against the request. |
| I2 and core independently owning conversion and packet buffering | Transfer ownership. Avoid permanently stacking two complete media pipelines. |
| Separate headless and installed application orchestration | Extract a platform-neutral `Application`. Keep platform-specific rendering and input adapters. |

The largest architectural drift is **a second implementation of the player inside `main.cpp`**, followed by a second authorization parser inside the Ether resolver.

The historical spike remains useful as a reference. Freeze it until X4 proves equivalent behavior through the production session. X5 can then remove the redundant orchestration.

## Scope decisions

Delete the general-purpose source acquisition roadmap from the active product plan.

No SMB, USB browser, DLNA, NFS, WebDAV, network discovery, scanner, generic source plugin system or local catalogue database. Keep local fixture access for controlled development and qualification.

Ether owns catalogue discovery and server semantics. The TV owns exact selection, presentation, remote interaction, safe local state and truthful playback reporting.

A direct TorBox URL and an Ether-issued playable resource should converge on the same media engine. They differ in authorization, identity, expiry and renewal.

# 5. PERFORMANCE — TWO-CORE ARM TV

The most immediate performance issue is the failed-worker cancellation spin. The next is synchronous media and storage work on the frame thread.

## Concrete costs

| Area | Risk and estimate |
|---|---|
| Frame scheduling | `main.cpp:1103` uses the existing spike wait. `playback_core.cpp:670` computes a scheduler wake delay that production does not consume. A fixed 16 ms wake can miss a 4 ms buffer-full retry. |
| Demux and probing | Up to 64 reads per tick, with no meaningful bound on blocking time. Probing can additionally decode packets. `playback_core.hpp:108–113`, `demuxer.cpp:385–466`. |
| HTTP refill | `range_avio.cpp:28,222–260` uses 256 KiB windows and creates a fresh curl handle per transfer. At 100 Mbit/s that means approximately 48 refills per second and roughly 21 ms per window. Connection setup and latency can dominate playback. |
| Packet memory | Two current 16 MiB core queues plus a future 16 MiB handoff could retain 48 MiB before pending packets, conversion buffers and decoder allocations. `packet_queue.hpp:33–36`, `playback_core.hpp:111–113`, `media_io_worker.hpp:43–48`. |
| Hot-path allocations | Pipeline statistics copy callback history. Production builds JSON, serializes it and walks the UI tree repeatedly. `pipeline_adapter.cpp:81–96`, `main.cpp:1193–1232`, `shell_runtime.cpp:279–292`. |
| State retention | W retains up to 256 results containing immutable model references. Repeated mutations create distinct model copies. Near the document limit, retained versions can approach a gigabyte of serialized-equivalent data. Actual heap use is unmeasured. `state_worker.hpp:64–86`, `state_worker.cpp:194–195,404–442`. |
| Overlay uploads | A full 1920×1080 RGBA image is 7.91 MiB. Uploading one every 60 Hz frame costs approximately 475 MiB/s before CPU copies. Inspect `surface.cpp:429–449,545–552` before extending the existing overlay mechanism. |
| Screenshots | Several full-frame buffers coexist during capture and PNG construction. `gles_shell.cpp:101–112`, `frame_png.cpp:41–77`. Measure this separately from ordinary playback. |

### Required design changes

1. Use scheduler deadlines and actual input readiness to drive wakeups.
2. Keep media I/O, probing, conversion, storage synchronization and artwork decoding off the frame thread.
3. Establish one aggregate media byte budget with explicit ownership transfers.
4. Reuse a connection-capable HTTP transport and benchmark larger bounded windows.
5. Separate cheap live counters from expensive diagnostic serialization. Serialize on demand or at a bounded sampling cadence.
6. Retain lightweight command receipts and a small number of immutable model generations.
7. Update overlay textures only when content changes. Reuse allocations.

There is no production artwork cache to qualify yet. When Ether artwork lands, require scaled decoding, deduplication, separate CPU/GPU byte budgets, eviction and bounded uploads per frame.

## Next measurements

These are proposed acceptance targets, not observed TV results.

| Measurement | Acceptance target |
|---|---|
| Physical Back to visible acknowledgement | p99 below 100 ms, including stalled HTTP |
| Interactive frame time | p99 within the selected display refresh budget |
| Playback work | Observe the existing 2 ms scheduler budget independently from other frame costs |
| Cancellation | Record request, transfer interruption, demux closure and final reclamation separately |
| Media pressure | Per-stream lead, feed gaps, full responses, queue bytes and packet high-water marks |
| Memory stability | No sustained growth across 30 open/seek/stop cycles and a two-hour playback run |
| Idle worker | No sustained CPU after failure, cancellation or close |
| Artwork | Decoded bytes, GPU bytes, evictions, upload duration and peak RSS |

Run these on the actual two-core device with high-bitrate 4K HDR material, adverse network latency and the remote in active use.

# 6. TEST STRATEGY

The existing suite is useful, but it heavily rewards isolated component behavior. It does not sufficiently exercise the transitions between components.

One particularly concerning example is `tests/unit/test_player_session.cpp:157–169`, which accepts refusal of resume during the paused-seek sequence. The test should establish a usable eventual outcome.

## 6.1 Promote these specific regressions into the gate

| Test file | Required test cases |
|---|---|
| `test_media_io_worker.cpp` | `CloseDuringStalledOpenThenReplaceAcknowledgesBoth`, `NoPacketAfterClosed`, `SeekAdvancesSegmentUnderFullLane`, `SelectInvalidatesOldRevision`, `CancelAfterFailedOpenSleeps`, `ConversionFailureBalancesAccounting` |
| `test_io_handoff.cpp` | `ClosePurgesPacketsAndOrdinaryEvidence`, `OldEofCannotCompleteNewSegment`, `SaturatedControlsCannotLoseRequiredCompletion` |
| `test_playback_core.cpp` | `DeferredHdrRejectedBeforeFirstFeed`, `DuplicateLoadCompletedReservesOnePlay`, `FailedTimeToDecodePreventsFeed`, `ShortSeekCannotLandOnUnchangedPts` |
| `test_player_session.cpp` | `PausedSeekCanResumeAndLand`, `RepeatedStopPreservesFailedCleanup`, `ChoosingAudioSurvivesApplicationOpen` |
| `test_load_payload.cpp` | `DefaultLosslessTrackNeverYieldsToAc3`, `AudioDescriptionRequiresExplicitChoice` |
| `test_demuxer.cpp` | `MalformedDoviSideDataIsDeclaredButUnusable` |
| `test_state_worker.cpp` | `MutationBeforeLoadPreservesExistingStore`, `FlushBeforeLoadCannotEraseCorruptStore`, `UncertainRenameBlocksNextMutation`, `ClockRollbackCannotDiscardNewerRevision` |
| `test_library_store.cpp` | `RejectWriteLargerThanReadLimit`, `FirstCompletionCreatesWatchedEntry` |
| `test_ether_playback.cpp` | `UnboundOfferIsQuarantined`, `DeniedCapabilitiesCannotStart`, `PlayableRequires201`, `AttemptKeyMustMatchPlan`, `TimelineMustMatchRequest`, `TrackIdentityMustBeConsistent` |
| `test_range_avio.cpp` | `NewValidatorCannotAuthorizeChangedPath`, `RejectHttpsDowngrade`, `ChangedQueryCannotSubstituteUnverifiedResource` |
| `test_application.cpp` | `PhysicalEnterBackNeverStartsAttempt`, `PhysicalBackCancelsEditor`, `FailedSaveDoesNotMutateVisibleSources`, `SignedUrlAbsentFromStateLogsAndHistory`, `TerminalRecordSurvivesNextFrame` |

Use deterministic synchronization barriers for worker races. Timing-only sleeps are unsuitable as the final regression mechanism.

## 6.2 `tests/qa/` assessment

The premise that adversarial QA tests already exist does not match this checkout.

`tests/qa/qa_smoke.cpp:1–4` contains:

```cpp
TEST_CASE("qa harness is wired") { CHECK(true); }
```

The remaining tracked files are `README.md` and `FINDINGS.md`. There is no substantive adversarial implementation to assess.

Furthermore, the optional QA target at `CMakeLists.txt:198–234` omits important new worker and application dependencies.

Keep adversarial QA outside the regular gate as intended. Give it access to the actual production libraries and prioritize practical viewer failures:

- Expiring signed URL during a refill.
- Back during DNS, connection, initial fetch, probe and first-frame wait.
- Rapid seek followed immediately by Stop and reopen.
- Disk full while saving the first source.
- Lossless programme plus compatibility and commentary tracks.
- Ether Auto resolving to a different release.
- Repeated playback with subtitle overlays and screenshots.

A confirmed practical finding receives a permanent regression test alongside its fix.

## 6.3 Qualification requirements

The next integration gate must include the qualified host configuration, cross-build, sanitizer coverage for concurrent workers, headless production application tests, Mesa overlay checks and packaged-executable verification.

The headless implementation at `src/platform/headless_shell.cpp:14–48` currently exercises the shell fixture. It cannot certify the production standalone workflow.

The existing inventory checker should additionally verify required packet manifests and production target membership. Counting files already present cannot detect an omitted implementation.

# 7. NEXT WAVES

Exactly three waves. The previous Wave 4 integration plan is revised because its prerequisites failed direct examination.

## Wave 4 — Repair the contracts before consumption

| Packets | Exclusive file ownership | Acceptance |
|---|---|---|
| I1, I2, N, D, B, T2 | `src/player/media_io*`, `io_handoff.*`, `range_avio.*`, `demuxer.*`, `bitstream.*`, scripted media support | Reliable attempt replacement, interruptible saturation, new segment/revision identity, complete accounting, no post-close packets, no cancellation spin, redirect continuity. |
| C1, A, L, EV | `src/player/playback_core.*`, `pipeline_adapter.*`, `starfish_pipeline.*`, `load_payload.*`, `src/media/player_session.*`, `src/platform/playback_evidence.*` | Deferred HDR failure prevents Feed, single Play reservation, explicit audio eligibility, usable paused seek, immutable failed cleanup, truthful nullable evidence. |
| S, W | `src/media/state_directory.*`, `state_worker.*`, `json_store.*`, `library_store.*`, `sources_model.*` | Initialization barrier, safe corrupt-store handling, serialization symmetry, watched upsert, uncertainty reconciliation, bounded result retention. |
| EC, ET, EA, ER (Ether resolver) | `src/ether/*`, `docs/ether/api.md`, Ether fixtures and tests | Unbound offers quarantined, request-aware plan validation, capability denial enforced, DELETE body preserved, explicit authenticated redirect policy. |
| G0 | `CMakeLists.txt`, `tools/check_test_inventory.py`, qualification infrastructure | Required packet inventory and production membership verified. Every reproduced diagnostic has a permanent regression. |

**Exit gate:** All reproduced P0 contract failures corrected, qualified host and cross builds green, worker concurrency tests clean, and ledger reconciled against actual commit IDs.

**Must NOT build:** Catalogue screens, artwork infrastructure, production Ether playback, a second scheduler, new media protocols or an additional persistence abstraction.

## Wave 5 — Integrate one real standalone application

| Packets | Exclusive file ownership | Acceptance |
|---|---|---|
| C2, T2 | `src/player/playback_core.*`, `src/media/player_session.*`, `tests/unit/test_async_session.cpp` | I2 drives the real session. No synchronous frame-thread media operations. No obsolete packet reaches Load or Feed. Bounded tick work. |
| Q2, H, X2 | `src/platform/application.*`, `shell_runtime.*`, `debug_server.*`, `headless_shell.*`, `src/main.cpp` | One application and command order for physical, debug and headless operation. Back cancels every opening stage. Durable results determine command completion. |
| Y, U, J/ADD, F3, ER (recovery UI) | `src/ui/navigation.*`, `text_entry.*`, `sources_screen.*`, `add_source_screen.*`, `home_screen.*`, `recovery_menu.*` | Remote-only HTTP add, edit, remove, retry, resume and recovery. Stable focus and scroll restoration. Explicit unavailable and storage states. |
| E2, QA | Application integration tests, headless runner and adversarial harness | Complete HTTP workflow against real loopback range servers, including stalls, malformed responses, credential redaction and restart. |

**Exit gate:** A viewer can enter a signed HTTP link with the remote, save it truthfully, play, cancel, reopen and resume through the same application exercised by the host. Complete an initial installed-TV asynchronous transport batch.

**Must NOT build:** Ether catalogue, general local library browsing, background discovery, duplicate headless playback services or permanent compatibility paths around I2/W.

## Wave 6 — Close standalone playback and qualify the engine

| Packets | Exclusive file ownership | Acceptance |
|---|---|---|
| SW, I3, C3, M | `src/player/track_switch.*`, media worker track integration, session integration, `src/ui/track_menu.*` | Explicit pre-Load choice, supported switching without unnecessary reload, revision-correct packets and observed selection evidence. |
| Z, ZR, V2, P | `src/player/subtitle_timeline.*`, `subtitle_decoder.*`, `src/platform/subtitle_renderer.*`, `surface.*`, `gles_shell.*`, `src/ui/player_hud.*` | Embedded subtitle selection and reset, transparent composition, remote timeline, pause, seek and technical sheet with unknown fields preserved. |
| FX, E1, QA, PK, X3, X4 | Immutable fixtures, TV runner, packaging, `src/main.cpp`, application composition and comparison harness | Production-session qualification against the historical M1 reference, packaged binary identity, repeated playback and memory measurements. |
| EC/ET/EA/ER qualification | Ether contract tests and isolated integration fixtures | Demonstrate exact-only server selection, authenticated range delivery, renewal and termination, or retain an explicit unavailable result. |

**Exit gate:** Installed-device M3 remote-only acceptance, fidelity matrix, lifecycle matrix, resource-pressure measurements and reproducible evidence for every supported route.

**Must NOT build:** X5 deletion before reference parity, production Ether catalogue before exact identity is established, speculative DV compatibility, automatic alternate tracks, software quality demotion or unsupported protocol fallback.

# 8. THE SINGLE HIGHEST RISK

**The player can certify a successful playback attempt against evidence that belongs to a different resource, segment, track or pipeline state.** This is now demonstrable at multiple boundaries. Ether accepts an unbound release, I2 permits old-segment packets to survive a seek, deferred HDR rejection permits feeding, and the application reports Playing before verified presentation. Each component can pass its own tests while the viewer receives the wrong experience. The release invariant must be an unbroken chain connecting the requested concrete resource, selected tracks, admitted metadata, submitted packets, observed presentation and terminal outcome for the same attempt. Until the production executable establishes that chain, I will not sign off the merge.
