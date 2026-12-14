# Ruling: make diagnostics a first-class application subsystem

**Build an always-on, bounded flight recorder, not a more sophisticated collection of print statements.**

The standard I would set for Silo is that an owner-reported problem should normally be diagnosable from **one retrieval of evidence already collected before the problem occurred**, without a reproduction, a special build, or another installation.

That requires four complementary forms of evidence:

| Evidence | Question it answers |
|---|---|
| Structured events | What happened, in what order, and why? |
| Historical measurements | What was happening immediately before and during it? |
| Current and retained state | What is true now, and how did the last attempt finish? |
| Visual evidence | What did the application actually draw? |

The first three should be automatic. The fourth should remain on demand initially.

This ruling is against **HEAD `081e4ad`**. There are local modifications, including untracked diagnostics files, in the working tree. I have deliberately based the findings and line references on the committed revision, not that work in progress.

---

## 1. What I would correct in the current architecture

There are several important findings that change the priority of this work.

### A. The existing playback evidence is the right foundation

Do not replace it with a parallel representation of playback truth.

- `src/main.cpp:825-830` already allocates playback attempt IDs.
- `src/main.cpp:781-805` captures the final adapter and session evidence before destruction.
- `src/platform/playback_evidence.cpp:401-409` prevents stale attempts from replacing newer or frozen evidence.
- `src/platform/playback_evidence.cpp:322-346` already exports typed pipeline event history, generation, callback counts and errors.
- `src/player/subtitle_service.hpp:109-126` already distinguishes subtitle packets read, pushed, decoded, active cues, composition attempts and empty compositions.

The missing piece is **historical continuity across these observations**, not another player schema.

### B. Diagnostics are already doing too much frame-thread work

This is the most immediate architectural problem.

At HEAD:

- `src/main.cpp:761-778` constructs playback evidence JSON.
- `src/main.cpp:1414-1425` invokes that path every active playback frame.
- `src/platform/playback_evidence.cpp:360-361` parses subtitle JSON while constructing the outer JSON.
- `src/platform/playback_evidence.cpp:396-398` serializes the result.
- `src/main.cpp:1453` publishes state before presentation.
- `src/main.cpp:2339` publishes state again at the bottom of the loop.
- `src/platform/debug_server.cpp:415-426` uses a mutex shared between frame publication and HTTP snapshot copying.

This is not a suitable foundation for adding thousands of historical events.

**Rule:** diagnostics producers publish facts; diagnostics consumers format them. JSON belongs on the consumer side.

This also follows the existing product requirement in `docs/superpowers/specs/2026-12-13-revised-product-direction.md:484-488`.

### C. A freeze can prevent the application from recording its own explanation

Consider the owner's example: *“It froze when I pressed Back.”*

There is a concrete synchronous path worth instrumenting:

- `src/platform/application.cpp:421-425` calls `player_.stop()`.
- `src/main.cpp:946-948` enters `endSession()`.
- `src/main.cpp:789` calls `session->stop()`.
- `src/media/player_session.cpp:601-610` stops the subtitle worker and core.
- `src/player/playback_core.cpp:1297-1311` waits for media closure with a 1,500 ms budget and invokes pipeline unload with another 1,500 ms budget.

That is a potential multi-second interruption, not proof that this particular symptom has occurred.

A diagnostics implementation that only collects information at the end of a successful frame could miss precisely the interval we need to investigate.

**Record operation entry before the potentially blocking call, not just its result afterward.** An independent observer must also be able to report that frame progress has stopped.

### D. Some requested measurements are not actually available yet

At HEAD, several playback evidence fields are explicitly unknown:

- Video queue packets, bytes and feed gap: `src/platform/playback_evidence.cpp:280-285`.
- Audio accepted stream identity, queue, buffer and independent presentation clock: `src/platform/playback_evidence.cpp:306-319`.

I also do not find a serialized `player.io` group at this revision, although the underlying worker has useful accounting at `src/player/media_io_worker.hpp:78-96` and `src/player/io_handoff.hpp:105-115`.

Expose those existing measurements from their owners. Do not populate the schema from guesses or M1 spike observations.

---

## 2. Decisions on the eight proposals

| Proposal | Ruling | Priority |
|---|---|---|
| Structured event ring | **Yes.** Fixed-size typed records, stable event codes. | P0 |
| Correlation IDs | **Yes.** Reuse existing identities and add a per-process boot ID. | P0 |
| Continuous historical trace | **Yes.** Independent one-second samples plus immediate transition events. | P0 |
| Diagnostics API | **Yes.** Snapshot and incremental retrieval. Desktop-side collection instead of device push. | P0 |
| Automatic failure screenshots | **No, not by default.** Preserve diagnostic evidence automatically instead. | P1, opt-in |
| Runtime levels | **Yes.** Keep essential evidence independent of verbosity. | P1 |
| Privacy and honesty | **Mandatory at the producer boundary.** | P0 |
| Measured performance cost | **A release requirement, not a future optimization.** | P0 |
| Crash/restart survival | **Yes.** Bounded private persistence or continuous desktop collection. | P0 for unattended diagnosis |

P0 means necessary for the intended support experience. It does not mean all of it must precede the first useful device run.

---

## 3. Recorder architecture

### Ownership

I would introduce a platform-owned diagnostics recorder, independent of the HTTP server and independent of any individual playback session.

Proposed location:

```text
src/platform/
    diagnostics.hpp
    diagnostics.cpp
    frame_metrics.hpp
    frame_metrics.cpp
```

It starts before the application begins accepting commands and outlives the player, shell and their workers.

```text
 Frame/application ── fixed-size event queue ──┐
 Playback workers ─── fixed-size event queues ─┤
 Pipeline callbacks ─ counters / event records ─┤
 Input admission ──── bounded event handoff ───┤
                                              ▼
                                    Diagnostics reporter
                                      │      │      │
                                events    samples   incident
                                 ring      ring     records
                                      │      │      │
                                      ▼      ▼      ▼
                                  Immutable snapshots
                                           │
                          ┌────────────────┴───────────────┐
                          ▼                                ▼
                  HTTP debug workers              Private checkpoint
                  JSON serialization              bounded, optional
```

### Threading ruling

**Use a dedicated, low-duty-cycle reporter thread.** Not a general logging framework and not another busy polling loop.

The rationale is not log throughput. It is the ability to retain and serve evidence while the frame thread is stuck.

- The frame thread writes compact records into a preallocated single-producer/single-consumer queue.
- Known worker threads can have their own SPSC queues.
- HTTP admission and potentially concurrent callback producers need a bounded multi-producer-safe handoff, or publication through their existing synchronized owner.
- Frequent callbacks update counters. They do not create an event per packet or frame.
- The reporter drains records in bounded batches, assigns publication sequence numbers, maintains the histories and prepares snapshots.
- HTTP workers serialize copies of published data. They never inspect live application or player objects.
- The reporter wakes periodically, for example every 100 ms, and performs the one-second aggregation.

Never assume firmware callbacks are single-producer unless the adapter contract establishes it. Preserve the callback lifetime and generation protections already present in `src/player/pipeline_adapter.hpp:344-421`.

On the TV, verify the actual lock-free implementation of chosen atomics. In particular, do not silently assume every 64-bit atomic is lock-free on the target.

### Memory budget

Initial proposed limits:

| Storage | Capacity |
|---|---:|
| Structured events | 4,096 records |
| One-second samples | 180 records |
| Reserved critical-event history | 128 records |
| Individual event record | Maximum 128 bytes |
| Individual sample | Maximum 512 bytes |
| Total resident recorder storage, including handoffs | Target ≤1 MiB, measured |
| Persistent diagnostic data | Hard cap 4 MiB |

The event ring alone would occupy 512 KiB at 128 bytes per record.

**The sample history must be independent of the event ring.** Otherwise a burst of errors, navigation commands or trace logging can erase the very 60 seconds we want to investigate.

A 4,096-event ring only preserves a minute if the sustained recorded rate stays below approximately 68 events per second. That is a capacity calculation, not a retention guarantee.

Use event coalescing, rate limits and reserved critical capacity. Publish actual coverage and losses.

### Failure behaviour

If a producer queue is full:

1. Do not wait.
2. Increment the relevant loss counter.
3. Preserve critical capacity where possible.
4. Report the loss on the next successful publication.

Diagnostics failure must never become playback failure.

**Acceptance checks**

- A disconnected, slow or stalled HTTP client cannot block frame publication.
- A diagnostics thread that stops consuming cannot block a producer.
- Saturating trace traffic does not erase the independent sample history.
- Missing records are explicitly detectable.
- No producer performs JSON construction, filesystem access, network I/O or string formatting.

---

## 4. Event contract

### Envelope

The JSON representation should look like this. The values are illustrative, not device observations.

```json
{
  "seq": 18423,
  "bootId": "b9d08ce237fa419a",
  "monoNs": 742139200000,
  "utcMs": 1797248139139,
  "level": "info",
  "subsystem": "session",
  "code": "session.stop.started",
  "producer": "frame",
  "frame": 44512,
  "attempt": 17,
  "segment": 3,
  "pipelineGeneration": 5,
  "commandId": 281,
  "routeGeneration": 12,
  "trackIndex": null,
  "subtitleRevision": null,
  "evidence": "observed",
  "data": {
    "reason": "userStop"
  }
}
```

Store numeric enums and fixed-size typed payloads internally. Expand names into readable strings only during export.

I would not use a `map<string, variant>` or a JSON object as the internal event representation. Use an event-code enum with a bounded payload appropriate to each code.

### Field semantics

| Field | Contract |
|---|---|
| `seq` | Monotonically increasing publication cursor within a boot. |
| `bootId` | Random opaque identifier generated once per app process. |
| `monoNs` | Time of occurrence on the common monotonic clock. |
| `utcMs` | Wall-clock mapping, or `null` if unavailable. |
| `level` | Severity, not a statement of certainty. |
| `subsystem` | Stable owner of the event. |
| `code` | Stable machine-readable event identifier. |
| `producer` | Logical execution context, not an OS thread ID. |
| `frame` | Associated application frame, if known. |
| `attempt` | Existing playback attempt identity. |
| `segment` | Existing media continuity identity. |
| `pipelineGeneration` | Firmware pipeline/load generation, distinct from segment. |
| `commandId` | Originating command, propagated to its asynchronous consequences. |
| `routeGeneration` | Route generation relevant to the event. |
| `trackIndex` | Actual media stream index, not menu row number. |
| `subtitleRevision` | Existing subtitle selection revision. |
| `evidence` | `observed`, `derived` or `inferred`. |
| `data` | Small, code-specific, allowlisted typed fields. |

Irrelevant fields are `null`, not zero. Correlation is explicit, never inferred from “the most recent command.”

`seq` orders publication, not necessarily occurrence across different producers. Use `monoNs` for the timeline, retaining `seq` as the stable incremental retrieval cursor.

For JSON consumers that cannot represent arbitrary 64-bit integers exactly, encode nanosecond values and potentially large identifiers as decimal strings consistently in the new schema, or document and enforce a safe numeric range. Do not silently lose precision.

### Timing

Use one application-wide monotonic clock for all durations and ordering.

The reporter periodically records pairs:

```json
{
  "monoNs": 742000000000,
  "utcMs": 1797248139000,
  "uncertaintyMs": 2
}
```

Capture an anchor at startup and approximately every 30 seconds. Derive event wall time from the corresponding anchor, not by calling a wall clock for every event.

When a clock correction is detected:

```text
app.clock.adjusted
```

Start a new mapping interval; do not rewrite historical timestamps.

The desktop collector should also store its own request/response times and the device clock offset estimate. An owner's timestamp is only useful if we can state how accurately it maps into the device's timeline.

### Severity

| Level | Meaning | Example |
|---|---|---|
| `trace` | Detailed, temporary investigation | Individual scheduler decision |
| `debug` | Additional diagnostic context | Route candidate rejected |
| `info` | Normal significant transition | Seek landed |
| `warn` | Degradation, unusual delay or recoverable fault | Repeated buffer pressure |
| `error` | Requested operation failed or playback failed | Selected track could not start |
| `fatal` | Application cannot safely continue | Unrecoverable initialization failure |

A normal refusal of an unsupported operation does not automatically warrant `error`. A user pressing Back is not a warning. A dropped frame does not need an individual log entry.

Keep lifecycle transitions, command outcomes, error evidence, measurement samples and recorder-loss information in a **mandatory recording channel**. Changing verbosity controls additional detail; it must not destroy the baseline diagnostic history.

---

## 5. What must be recorded tonight

This is the smallest event inventory I would approve for the first device pass.

### A. Playback and lifecycle

| Event family | Required facts |
|---|---|
| `session.open.requested` | Attempt, initiating command, source category |
| `session.phase.changed` | Previous phase, new phase, reason |
| `session.route.selected` | Codec, video route, audio route, conversion, HDR decision |
| `pipeline.load.requested` / `.completed` | Generation, result, duration |
| `pipeline.play.accepted` / `.observed` | Call acceptance separately from callback observation |
| `session.first_frame` | Elapsed time, verified presentation identity |
| `session.pause.*` / `session.resume.*` | Requested, accepted, observed, failed |
| `session.seek.*` | Requested target, new segment, landing, failure |
| `session.audio_switch.*` | Requested index, prior index, selection result, first accepted target packet if measured |
| `subtitle.selection.*` | Index, revision, backend, result |
| `subtitle.first_visible` | Revision, render serial, cue timing |
| `core.stall.*` | Detector reason, threshold, last known progress |
| `pipeline.eos.*` | Request identity, generation, settled result |
| `session.stop.started` | Reason and originating command |
| `session.stop.completed` | Duration, outcome, cleanup result |
| `session.terminal` | Final outcome and typed failure reason |

These should come from the actual transitions, not from parsing error strings or diffing `/state` after the fact.

In particular, preserve the distinction already present in the playback architecture:

- Requested is not admitted.
- Admitted is not applied.
- Applied is not accepted by firmware.
- Accepted is not observed presentation.
- A selected subtitle track is not a visible subtitle.
- EOS requested is not EOS settled.

### B. Blocking-operation spans

These are unusually valuable on this TV.

```text
subtitle.stop.started
subtitle.stop.completed
io.close.started
io.close.completed
pipeline.unload.started
pipeline.unload.completed
pipeline.reload.started
pipeline.reload.completed
```

Include `durationUs`, result and applicable timeout on completion. Record a compact current-frame phase marker independently:

```text
input
sessionTick
commandApply
subtitleStop
mediaClose
pipelineUnload
render
capture
swap
```

The reporter observes a heartbeat updated by the frame thread. If an active foreground frame stops advancing for a proposed 250 ms:

```json
{
  "code": "app.frame_progress.late",
  "level": "warn",
  "evidence": "observed",
  "data": {
    "lastPhase": "pipelineUnload",
    "ageMs": 327
  }
}
```

Emit one start and one recovery event, not a warning every reporter tick.

This says that progress was not observed. It does not claim the cause was deadlock, firmware or CPU starvation.

Avoid false alarms while suspended, backgrounded or intentionally waiting for lifecycle events.

### C. UI and navigation

Capture the command lifecycle from the existing common admission path.

`src/platform/shell_runtime.cpp:218-245` already assigns command IDs and captures route generation. `src/platform/shell_runtime.cpp:313-315` handles invalidated route work. `src/platform/shell_runtime.cpp:412-425` drains the bounded FIFO.

Use these locations rather than logging only `/input`.

Record:

```text
input.received
command.admitted
command.rejected
command.apply.started
command.completed
ui.route.changed
ui.focus.changed
ui.overlay.changed
ui.action.dispatched
ui.open.pending
ui.open.cancelled
ui.open.timed_out
```

The essential payload is:

```json
{
  "origin": "physical",
  "key": "back",
  "routeBefore": "player",
  "routeAfter": "sources",
  "focusBefore": "hud.audio",
  "focusAfter": "sources.row.2",
  "overlayBefore": "none",
  "overlayAfter": "none",
  "admittedGeneration": 12,
  "appliedGeneration": 13,
  "queueDelayUs": 2300,
  "applyDurationUs": 1642000,
  "result": "applied"
}
```

Only publish stable, safe element identifiers. Never dynamically embed source URLs, typed text, account identifiers or media titles in event identifiers.

**Important:** record physical input arrival separately from semantic command admission. Otherwise, we cannot distinguish:

1. The TV never delivered the key.
2. The input translator ignored it.
3. Admission refused it.
4. It was cancelled because the route changed.
5. It was applied but the action blocked.
6. It was applied and state changed, but the screen did not present.

These distinctions are the difference between useful diagnostics and another set of strings.

### D. Continuous one-second samples

One sample per second while active, retaining at least 180 seconds.

```json
{
  "monoNs": 742000000000,
  "intervalMs": 1000,
  "attempt": 17,
  "segment": 3,
  "pipelineGeneration": 5,
  "phase": "playing",
  "route": "player",
  "focus": "hud.audio",
  "frame": {
    "presented": 60,
    "presentErrors": 0,
    "workP95Us": 3120,
    "workP99Us": 4600,
    "workMaxUs": 5200,
    "swapP95Us": 12800,
    "maxPresentGapUs": 17100,
    "missedRefreshes": 0
  },
  "playback": {
    "positionNs": 128900000000,
    "positionVerified": true,
    "presentationDeltaNs": 1001000000,
    "activeDeltaNs": 1000000000,
    "frameReadyDelta": 24,
    "maxCallbackGapMs": 47,
    "feedOkDelta": 70,
    "feedBufferFullDelta": 2,
    "videoAcceptedDelta": 24,
    "audioAcceptedDelta": 46
  },
  "queues": {
    "videoPackets": 12,
    "audioPackets": 23,
    "videoBytes": 1842000,
    "audioBytes": 42800,
    "ioPacketsReadDelta": 74,
    "ioBytesPushedDelta": 1970000
  },
  "subtitles": {
    "selected": 4,
    "revision": 2,
    "packetsReadDelta": 1,
    "decodedDelta": 1,
    "activeCues": 1,
    "composeEmptyDelta": 0,
    "visible": true,
    "renderSerial": 195
  }
}
```

Again, this is a proposed schema, not a statement that these values are currently available.

Requirements:

- Distinguish interval deltas from cumulative counters.
- Distinguish sampled queue depth from interval peak.
- Reset baselines on attempt, segment or generation changes as appropriate.
- Never subtract counters across unrelated identities.
- Measure **interval maximum** callback and presentation gaps. The lifetime maximum cannot identify when a recent stutter occurred.
- Include sample age and missing intervals.
- If the frame thread is frozen, do not fabricate another playback observation by copying its last sample into the current second.

The existing Starfish adapter already distinguishes successful feed replies from pressure at `src/player/starfish_pipeline.cpp:393-418`. Reuse that accounting instead of inventing another interpretation of “fed.”

### Why samples and events are both necessary

A one-second sample can completely miss a 300 ms picture interruption if playback catches up before the sample boundary.

Therefore, also retain:

- Maximum presentation interval.
- Maximum callback interval.
- Maximum frame work duration.
- Number of missed refresh opportunities.
- Start/recovery of significant progress gaps.
- Seek, reload and switch operation spans.

Do not label a 300 ms presentation gap a terminal playback stall. The production watchdog has different semantics and much longer budgets at `src/player/playback_core.cpp:791-834` and `src/player/playback_core.hpp:125-128`.

---

## 6. Exact diagnostics API

Preserve the five existing endpoints and their contracts. Do not make `/state` return 4,096 events.

All new endpoints inherit the existing authentication and LAN gating in `src/platform/debug_server.hpp:34-61` and `src/platform/debug_server.cpp:153-176`.

### P0 endpoints

| Endpoint | Purpose |
|---|---|
| `GET /diagnostics` | Combined current evidence and bounded historical snapshot |
| `GET /events` | Incremental event retrieval |
| `POST /metrics/start` | Begin an explicit measurement window |
| `POST /metrics/stop` | Freeze and return a measurement window through command completion |

### `GET /diagnostics`

```http
GET /diagnostics?seconds=60
Authorization: Bearer <token>
```

Default `seconds=60`, maximum `180`.

```json
{
  "schemaVersion": 1,
  "bootId": "b9d08ce237fa419a",
  "build": {
    "version": "0.x",
    "commit": "081e4ad",
    "dirty": false,
    "mode": "production",
    "features": ["ffmpeg", "libass"]
  },
  "capture": {
    "monoNs": 742139200000,
    "utcMs": 1797248139139,
    "stateAgeMs": 12,
    "frameHeartbeatAgeMs": 7,
    "lastFramePhase": "swap",
    "throughSeq": 18423,
    "requestedSeconds": 60,
    "sampleCoverageMs": 60000,
    "eventCoverageMs": 60000,
    "complete": true
  },
  "state": {},
  "events": [],
  "samples": [],
  "metrics": {},
  "recorder": {
    "capacity": 4096,
    "oldestSeq": 14328,
    "latestSeq": 18423,
    "overwritten": 14327,
    "producerDrops": 0,
    "suppressed": 0,
    "sampleGaps": 0,
    "maxReporterLagMs": 102,
    "storageBytes": 812032,
    "persistence": "private"
  },
  "clockAnchors": [],
  "incidents": []
}
```

`state` is the existing evidence model projected through a safe export policy. It is not an indiscriminate dump of internal state.

`complete` describes the requested history, not whether the application is healthy. If the application started 20 seconds ago, it cannot answer a request for the last 60 seconds completely.

The response must have a defined snapshot cutoff. Do not pretend that state copied at a previous frame and an event arriving during serialization are an atomic observation. Publish individual observation times and the event high-water mark.

**Cap serialized output**, initially at 2 MiB. If necessary, support continuation through `/events`, and explicitly indicate truncation. Never silently return an apparently complete partial report.

### `GET /events`

```http
GET /events?bootId=b9d08ce237fa419a&since=18300&limit=256
```

`since` is exclusive. Default `limit=256`, maximum `1024`.

```json
{
  "schemaVersion": 1,
  "bootId": "b9d08ce237fa419a",
  "oldestSeq": 14328,
  "latestSeq": 18423,
  "nextSince": 18423,
  "hasMore": false,
  "gap": null,
  "producerDrops": 0,
  "events": []
}
```

The example omits the actual event records for brevity.

Cursor rules:

- No cursor: read from the oldest retained event.
- No new events: return an empty array and preserve the cursor.
- Cursor behind retention: return available events and an explicit gap.
- Different boot: return `409` with `boot_changed` and the current boot identity.
- Invalid cursor, limit or bounded query: `400`.
- Missing or wrong credentials: `401`.
- Temporarily unavailable published snapshot: `503`.

Example gap:

```json
{
  "reason": "overwritten",
  "fromSeq": 12001,
  "toSeq": 14327
}
```

A wrapped ring is normal. Concealing its consequences is not.

Use `Cache-Control: no-store` for diagnostic responses.

### Measurement control

The proposed `/metrics/start` and `/metrics/stop` endpoints already appear in the repository's night guidance at `docs/superpowers/audits/2026-12-14-astra-night-plan.md:1081-1094`.

They should use frame-owned command admission:

```json
{
  "queued": true,
  "id": 282
}
```

Return `202`; obtain the applied result through `GET /commands/282`.

For a completed stop command, extend the result additively:

```json
{
  "id": 283,
  "state": "applied",
  "result": {
    "windowId": 7,
    "frames": 3684,
    "elapsedMs": 61412,
    "metrics": {}
  }
}
```

Start and stop are for expensive or explicitly scoped performance measurement. They do **not** enable and disable baseline historical recording.

### P1 endpoints

```http
POST /diagnostics/level
```

```json
{
  "level": "debug",
  "subsystems": {
    "subtitle": "trace",
    "pipeline": "debug"
  },
  "ttlSeconds": 300
}
```

- Default `info`.
- Maximum temporary override 30 minutes.
- Revert automatically on expiry or process restart.
- Report effective levels and compiled capabilities in `/diagnostics`.
- Reject unsupported levels explicitly.
- Emit `diagnostics.level.changed`.

Compile inexpensive baseline instrumentation into every supported diagnostic build. Compile out genuinely expensive trace payloads only. A runtime setting cannot resurrect code excluded at compile time.

For retained incidents:

```http
GET /diagnostics/incidents/{incidentId}
```

The incident IDs must be opaque recorder-generated identifiers, not arbitrary filesystem paths.

### What I would not build

- No SSE tonight.
- No device-side HTTP POST destination.
- No WebSocket server.
- No second bug-report JSON endpoint that duplicates `/diagnostics`.
- No direct seek, track-select or application manipulation bypasses.

The owner's desktop already has LAN access. A small incremental collector there is cheaper, easier to inspect, survives app restarts and avoids tying up TV resources.

---

## 7. Crash survival and remote collection

**An in-memory ring alone does not meet the owner's requirement.**

It cannot explain a process killed before the report arrives, an app restart, or an incident reported several minutes later.

I would implement two complementary retention modes.

### First: continuous desktop collection

This is the fastest route to useful unattended support.

An opt-in collector running on the owner's desktop:

- Polls `/events` every one or two seconds.
- Collects historical samples periodically, using their monotonic timestamps to deduplicate.
- Takes a full diagnostic snapshot on a significant error, new boot, or detected disappearance/reappearance of the app.
- Writes rotating local JSONL files.
- Records HTTP failures, connection loss and collection gaps.
- Keeps, for example, seven days or 100 MiB, whichever limit comes first.

Collectors should have a cheap way to obtain new sample records. Initially they may use a short `/diagnostics?seconds=5` window; if that proves expensive, extend incremental retrieval with a sample cursor rather than adding streaming infrastructure.

This is particularly suitable for the existing SSH-to-desktop workflow.

### Second: bounded private persistence

The application should eventually maintain a small restart-surviving record even when the collector is absent.

Use the existing verified state directory mechanism. It explicitly allows session-only operation at `src/media/state_directory.cpp:114-119`.

Proposed policy:

- Persist compact recent events and samples in small batches, initially every 10 seconds during active playback.
- Request an early checkpoint for terminal failures or prolonged frame-progress loss.
- Preserve the previous boot's last valid record.
- Use checksummed, versioned records with atomic replacement or a bounded recoverable journal.
- Mark clean shutdown when it actually completes.
- Enforce a byte ceiling and retention count.
- No filesystem calls from the frame thread.
- Do not let diagnostic writes delay resume and source persistence.

After restart, report:

```json
{
  "previousBoot": {
    "bootId": "8ef0458b73f0415c",
    "termination": "unclean",
    "lastPersistedUtcMs": 1797248132112,
    "coverageMs": 120000
  }
}
```

An unclean shutdown is not proof of a crash. It could be a kill, power interruption or OS termination.

There is always a possible loss interval between successful durable writes. Report the checkpoint age; do not promise recovery of the final instruction or even the final ten seconds under storage failure.

Do not attempt to serialize JSON, acquire locks or flush complex state from a fatal signal handler.

**Acceptance:** terminate the process during active playback and during a checkpoint. On restart, either the last complete record is readable or its unavailability is reported explicitly. Application startup must never depend on a healthy diagnostics file.

---

## 8. Screenshots: useful, but not automatic by default

I would reject the proposed automatic screenshot-on-every-failure policy.

There are three reasons.

### 1. The capture itself is expensive

`src/platform/gles_shell.cpp:101-112` performs `glReadPixels`, image rearrangement and PNG encoding.

`src/platform/debug_server.cpp:352-358` invokes the capture provider on the frame thread.

A single 1920×1080 RGBA buffer is approximately 7.9 MiB before additional buffers or encoding. The current capture path is not comparable to appending a diagnostic event.

Automatic capture can introduce the next stutter while investigating the previous one.

### 2. It may not contain the actual playback picture

The playback path explicitly renders a transparent overlay above a separately exported video plane at `src/main.cpp:1437-1445`.

`src/platform/surface.cpp:656-667` captures the application framebuffer.

That is excellent evidence for the shell, HUD, menus and subtitle overlay. It is not reliable proof that the underlying video plane was advancing.

### 3. Screenshots are sensitive

Even perfectly redacted event logs do not redact pixels containing a title, URL, account name, search entry or subtitle text.

### Ruling

Keep `GET /screenshot` on demand.

P1 may add opt-in, one-shot incident capture with:

- Explicit consent.
- At most one pending capture.
- Rate limiting.
- A strict storage limit.
- Off-thread PNG encoding after the necessary EGL-affine readback.
- No capture during sensitive screens.
- Associated boot, attempt, frame and timestamp.
- An explicit capture result, including timeout.

Never return an older image as evidence for a newer incident. Existing tests already protect this principle at `tests/unit/test_debugapi_gating.cpp:313`.

For automatic failure handling, **freeze the diagnostic history first**, not the framebuffer.

---

## 9. Performance-budget protocol

The performance requirement already exists in `docs/superpowers/specs/2026-12-14-product-direction-part2.md:81-88`: 16.6 ms, no steady-state allocation, no blocking I/O, and measured claims.

Logging must have its own narrower budget.

### Proposed diagnostics-specific gates

These are engineering acceptance targets, not measured results.

| Measurement | Acceptance target |
|---|---:|
| Frame-thread diagnostics allocations after warm-up | 0 |
| Frame-thread diagnostics allocated bytes | 0 |
| Frame-thread diagnostic I/O | 0 |
| Blocking waits introduced by diagnostics | 0 |
| Diagnostics frame-work p95 | ≤50 µs |
| Diagnostics frame-work p99 | ≤100 µs |
| Diagnostics frame-work maximum during baseline run | ≤250 µs |
| Mean reporter CPU | ≤1% of one core |
| Resident recorder memory | ≤1 MiB initial target |
| Baseline producer drops | 0 |
| Additional missed refreshes attributable to diagnostics | No measurable regression |
| Recorder memory growth with session length | None beyond fixed capacities |

100 µs is approximately **0.6% of a 16.67 ms frame**.

Measure total diagnostics work per frame, including rejected and filtered events, aggregate updates and snapshot handoff. Do not quote the benchmark of a single successful ring append as the total observability cost.

### Required instrumentation

Use fixed integer histogram buckets and counters, not a vector of frame durations.

`src/platform/rolling_timing.hpp:21-41` currently has a 120-sample window and creates and sorts a vector when taking a snapshot. Keep it where appropriate for existing diagnostics, but do not use it as the basis for long-window performance approval.

Record:

| Group | Counters |
|---|---|
| Frame | Count, work p50/p95/p99/max, work overruns |
| Presentation | Successful swaps, errors, swap duration, present intervals, missed refreshes |
| Allocation | C++ and C allocation counts, bytes, maximum/frame, hook coverage |
| Recorder | Events attempted, published, suppressed, coalesced, dropped, overwritten |
| Handoffs | Queue high-water marks, drops, reporter lag |
| Reporter | CPU time, wake count, drain time, checkpoint duration and bytes |
| HTTP | Requests, response bytes, serialization time, concurrent requests |
| Playback | Verified presentation delta, active elapsed time, callback gaps, queue pressure |
| Capture | Readback duration, encoding duration, request failures |

The existing `evidenceDiag.loopMs` interval ends before screenshot servicing and presentation at `src/main.cpp:1453-1461`. It cannot establish overall frame cadence by itself.

`src/platform/surface.cpp:561-568` is the appropriate existing location to anchor successful swap measurement.

Measure frame work separately from intentional wait and swap. Call elapsed work time `workUs`; call it CPU time only if thread CPU time was actually measured.

### Device experiment

Use one build with a benchmark-only baseline toggle so that a comparison does not require separate installations.

Run four modes:

| Mode | Purpose |
|---|---|
| A. Recorder disabled | Establish comparable baseline |
| B. Default recording, no HTTP consumer | Cost of collection |
| C. Default recording, desktop polling | Normal support cost |
| D. Targeted trace enabled and polling | Worst supported investigation mode |

For each mode, exercise:

1. Playback, HUD hidden.
2. Playback, HUD visible.
3. Repeated real remote menu navigation.
4. Styled animated subtitles.

Use the same fixture, output configuration, route and warmed UI inventory.

- Warm up for at least 10 seconds.
- Measure at least 3,600 successful presented frames per scenario.
- Alternate baseline and enabled runs to reduce thermal/order bias.
- Repeat questionable comparisons.
- Run one sustained session long enough to wrap the ring and perform repeated checkpoints.

These align with the existing proposed device protocol in `docs/superpowers/audits/2026-12-14-astra-night-plan.md:1098-1148`.

In addition to the recorder-specific budget, the whole application should show:

- Frame work p99 ≤16.6 ms.
- Zero presentation errors.
- Missed refreshes ≤0.1% against measured display cadence.
- Zero covered warmed frame-thread allocations.
- Verified playback speed ratio between 0.99 and 1.01 over uninterrupted active playback.
- No unexplained stalls or route fallback.

Measure the observer overhead itself, including the cost of the clock and allocation hooks. Use aggregate windows or sampled timing when measuring every event would materially alter the result.

**Do not declare success if the recorder allocates zero times but the surrounding evidence publication still constructs JSON every frame.** Report the recorder result and overall application result separately.

---

## 10. Anti-patterns I would forbid

| Forbidden | Required replacement |
|---|---|
| New scattered `std::cout`, `std::cerr`, `printf`, `logLine` for production runtime events | Typed event at the owning transition |
| `"seek=" + std::to_string(...)` in a hot path | Numeric payload |
| Passing arbitrary strings through a generic logger | Stable code and allowlisted fields |
| JSON construction on a frame or firmware callback thread | Fixed records and worker-side export |
| Per-frame, per-packet, per-cue-detail logging by default | Counters, interval aggregates and transitions |
| Waiting for log capacity | Drop with accounting |
| Holding a player lock while logging or serializing | Copy primitive facts under existing ownership |
| Inferring state changes solely by polling `/state` | Record transitions at their source |
| Logging only operation completion | Record start and final result |
| One global mutex protecting the entire logging path | Bounded producer handoffs |
| Unbounded disk logs or unlimited screenshots | Explicit retention limits |
| Using the latest attempt to label an asynchronous callback | Propagated attempt, segment and generation |
| Treating a missing counter as zero | `null` with availability information |
| Counting a queued command as successful execution | Command completion and consequence evidence |
| Logging diagnostics requests into the normal event ring | Separate aggregate HTTP counters |
| Treating all M1 spike messages as production evidence | Separate mode and event namespace |

For `src/main.cpp`, migrate the production lifecycle, persistence and error sites first. Do not spend tonight mechanically converting every spike print into a structured event.

The spike-specific path contains extensive experimental logging, including `src/main.cpp:1492`, `src/main.cpp:1921-1933` and `src/main.cpp:2328-2331`. Quarantine it. Retain its utility without allowing it to pollute production history.

The existing 50-line log at `src/platform/debug_server.cpp:145-148` may remain temporarily for compatibility. It should cease to be the canonical source of evidence.

---

## 11. Privacy and evidence integrity

This is not optional just because the API is authenticated.

### Mandatory privacy policy

The new recorder must never retain:

- Debug tokens, authorization headers or cookies.
- Signed URLs or URL query strings.
- Raw source URLs, credentials or userinfo.
- Request or response bodies.
- Source registry contents.
- Resume identity material.
- Arbitrary library error text.
- Raw firmware payloads.
- User-entered text.
- Media names, search terms or subtitle text.
- Raw filesystem paths that identify accounts or content.

Prefer source categories and per-boot opaque source references. If a source must be correlated across attempts, use a random per-boot mapping rather than exporting a reversible or stable identifier.

The recorder should not accept arbitrary raw URL strings in the first place.

Existing redaction is useful, including `src/platform/debug_server.cpp:67-70` and `src/platform/playback_evidence.cpp:322-331`, but export-time redaction alone is insufficient. Once a credential has entered the ring or checkpoint, the privacy boundary has already failed.

### Current state is not automatically safe for a report

`src/platform/debug_server.cpp:429-446` exports element text, player JSON and existing log strings.

Consequently, **do not make the bug-report bundle a raw concatenation of `/state` and `/events`**. Construct an explicit safe projection:

- Keep route, element structure, geometry, safe identifiers and visibility.
- Exclude dynamic text by default.
- Keep typed playback facts.
- Replace free-form errors with stable codes and safe categories.
- Exclude existing plain-string logs unless individually sanitized.

Also address the desktop tool: `tools/device_probe.py:19-27` contains a hard-coded token and attaches it to HTTP requests. Move the token to protected local configuration or an environment variable, and rotate it if it is used on a real device.

The existing token gate is access control, not encryption. Keep the device on a trusted network and the existing loopback-by-default policy. Do not expose port 9999 publicly.

### Evidence language

Use these distinctions consistently:

| Classification | Meaning |
|---|---|
| `observed` | A component directly reported or measured it. |
| `derived` | Deterministic calculation from observed inputs. |
| `inferred` | A possible explanation, with supporting evidence. |
| `null` | Not measured, unavailable or not applicable. |

For example:

```text
Observed: no new presentation PTS for 640 ms.
Observed: successful audio feeds continued.
Observed: video queue was empty at two samples.
Inferred: source or video delivery starvation is a candidate.
Unknown: whether firmware was independently stalled.
```

That is a useful diagnostic conclusion. “Network caused the freeze” would be an unsupported claim.

---

## 12. One-command bug-report bundle

Put the capture command on the owner's desktop, extending the existing probe rather than introducing another device service.

Proposed command:

```powershell
py -3 tools/device_probe.py report `
  --at "2026-12-14T21:43:12+05:30" `
  --note "Pressed Back and it froze for a few seconds"
```

Output:

```text
silo-report-20261214T214312Z-<bootId>.zip
```

The timestamp in the filename should be normalized to UTC.

Contents:

```text
manifest.json
report.json
timeline.jsonl
samples.jsonl
state.json
metrics.json
incidents.json
summary.txt
```

Optional, explicitly requested:

```text
screenshot.png
```

### Manifest

Include:

- Application version, exact Git commit, dirty-build status.
- Production/spike mode and relevant build features.
- Schema version.
- Boot ID.
- Device model and firmware version if genuinely available.
- Display resolution and measured cadence.
- Owner-reported timestamp and timezone.
- Device clock anchors and desktop offset estimate.
- Capture time and actual historical coverage.
- Missing ranges, dropped records and collector outages.
- Whether the data was retrieved live, from desktop history or from a previous boot.

### Timeline

Aim to include at least 60 seconds preceding the reported time and 10–15 seconds following it, when available.

If the owner reports the problem after that window has left device memory, use the desktop archive or retained incident.

If neither exists, state:

```text
Requested evidence unavailable:
incident predates oldest retained observation by 4m 12s.
```

Never substitute the currently playing attempt for the one that was reported.

### Human-readable summary

The report should include an automatically generated factual timeline, for example:

```text
Owner report: Pressed Back and it froze for a few seconds.

21:43:11.994  Physical Back received
21:43:11.995  Command 281 admitted, routeGeneration 12
21:43:12.003  Command 281 application started
21:43:12.004  Attempt 17 stop started
21:43:12.011  Media close completed (7 ms)
21:43:12.012  Pipeline unload started
21:43:12.303  Frame progress late; last phase pipelineUnload
21:43:13.516  Pipeline unload timed out (1504 ms)
21:43:13.524  Stop completed; cleanup failed
21:43:13.537  Sources route presented

Observed interruption: 1.53 seconds.
Longest measured operation: pipeline unload.
Evidence completeness: complete for reported interval.
```

This is the experience to optimize for. The example is hypothetical.

That report would immediately tell the developer whether to investigate remote delivery, command queuing, playback teardown or rendering.

The bundle generator must sanitize the owner's supplied note too, or require confirmation before including potentially sensitive free text.

---

## 13. QA and `tools/device_probe.py`

**Yes, assert on events — in addition to state, not instead of it.**

The convention should be:

> **Command proves admission and completion. Events prove the path. State proves the resulting condition. Metrics prove its cost.**

The current probe already has a useful JSONL convention, but several points need improvement:

- `tools/device_probe.py:101-104` discards the `/input` response and command ID.
- `tools/device_probe.py:169-183` does poll command completion for source changes. Apply that pattern to keys.
- `tools/device_probe.py:186-197` polls snapshots every 500 ms, so transient transitions may disappear.
- `tools/device_probe.py:337-343` samples subtitle visibility after a fixed wait.
- `tools/device_probe.py:348-362` calls proposed measurement endpoints but returns an empty result list after successful retrieval. That does not constitute a passing measurement gate.

### Scenario convention

Every scenario should:

1. Capture `bootId`, event high-water cursor, initial attempt and state.
2. Submit the real command through the ordinary remote workflow.
3. Record the returned command ID.
4. Wait for the corresponding terminal command outcome.
5. Fetch incremental events from the initial cursor.
6. Assert required events and relationships.
7. Assert final state and measured consequences.
8. Reject stale evidence from previous attempts or generations.
9. Report evidence gaps explicitly.
10. Save a bundle automatically for failures.

Use `time.monotonic()` for local timeout deadlines rather than wall-clock time.

### Example: audio switch

A successful test should establish:

```text
command.admitted
  → command.apply.started
  → session.audio_switch.requested
  → session.audio_switch.accepted
  → session.audio_switch.applied
```

Then assert:

- Correct requested and active track identities.
- Correct attempt and resulting pipeline generation.
- No silent selection fallback.
- Target packet acceptance if instrumented.
- Verified presentation resumes.
- Presentation interruption measured against the agreed budget.
- No terminal failure.

Do not require globally adjacent events. An unrelated UI or worker event may legally occur between them.

Do not assume an audio switch succeeded merely because the HUD selected another row.

### Example: subtitles

Assert the chain:

```text
selection requested
    → selection applied
    → packet delivered
    → packet decoded
    → active cue
    → non-empty composition
    → overlay submitted
    → successful frame presentation
```

The subtitle worker already has much of the accounting at `src/player/subtitle_service.hpp:113-126`.

The actual surface submission is separate: `src/platform/surface.cpp:592-625` records the frame and decides whether an upload is needed.

A cue that became visible between two polls is still valid evidence. A cue that was decoded but never composed is not.

### Test output format

Keep JSON lines:

```json
{"kind":"step","name":"audio-switch","commandId":281,"attempt":17}
{"kind":"event","seq":18423,"code":"session.audio_switch.requested"}
{"kind":"assert","name":"requested track applied","status":"pass"}
{"kind":"assert","name":"presentation resumed","status":"pass"}
{"kind":"metric","name":"presentationGapMs","value":184}
{"kind":"verdict","status":"pass","passed":2,"failed":0,"unknown":0}
```

Use three verdicts:

- `pass`: required evidence positively observed.
- `fail`: contradictory evidence or a violated threshold.
- `inconclusive`: unavailable measurement, lost history, boot change or collector failure.

A release gate must not treat `inconclusive` or zero executed assertions as a pass.

### Required host tests

Build on the existing coverage rather than inventing a new test suite architecture.

| Test area | Existing foundation |
|---|---|
| API authentication, screenshot timeout and races | `tests/unit/test_debugapi_gating.cpp:129-372` |
| Command identity, retention and credential protection | `tests/unit/test_debug_commands.cpp:37-336` |
| Terminal evidence and stale attempt rejection | `tests/unit/test_playback_evidence.cpp:187-499` |
| Error redaction | `tests/unit/test_playback_evidence.cpp:541` |
| Resume and track-selection honesty | `tests/unit/test_playback_evidence.cpp:575-602` |

Add specific acceptance tests for:

- Ring wrap and pagination without duplicate or skipped retained records.
- Producer overflow reporting.
- Concurrent writers and readers.
- Reporter inactivity while frame publication continues.
- Frame inactivity while the reporter and HTTP server remain responsive.
- Monotonic ordering across wall-clock corrections.
- Command correlation across route changes.
- Terminal evidence surviving teardown and subsequent attempts.
- A secret canary inserted into every untrusted input path, absent from every exported and persisted diagnostic artifact.
- Corrupt and interrupted checkpoints.
- Fixed memory consumption during prolonged traffic.
- Zero allocation in warmed event recording.

---

## 14. Tonight's implementation priority

Given the 15-minute device cycle, I would organize the work around one useful deployment rather than separate installations for each logging feature.

### Tonight — mandatory before the first diagnostic build

| Order | Deliverable | Why |
|---:|---|---|
| 1 | Fixed typed recorder, identities, monotonic clock, loss accounting | Shared foundation |
| 2 | `/events` and `/diagnostics` with existing authentication | Remote retrieval |
| 3 | Command admission/application/completion, route and focus transitions | Explains navigation |
| 4 | Playback phase, switch, seek, subtitle, EOS and terminal events | Explains playback |
| 5 | Blocking-operation entry/exit and independent frame heartbeat | Explains freezes |
| 6 | Independent one-second sample history | Explains preceding conditions |
| 7 | Remove redundant production state publication and frame-side diagnostic JSON work | Avoid observer-induced slowdown |
| 8 | Explicit metrics windows and recorder cost counters | Makes the performance claim testable |
| 9 | Desktop incremental collector and report command | Preserves evidence without another TV build |

Do the host-side tests before installing.

### Smallest acceptable playback diagnostic set

If time forces a narrower first pass, do not deploy without these:

- Boot, attempt, segment and pipeline generation.
- Open, phase, seek, switch, pause/resume, stop and terminal transitions.
- One-second verified position, presentation progress, callback gaps and accepted audio/video counts.
- Buffer pressure and available queue/I/O accounting.
- Subtitle selection and the decode-to-visible chain.
- Immediate operation entry before potentially blocking teardown and reload.
- Historical retrieval with explicit coverage and loss.

This is enough to distinguish many source delivery, scheduling, firmware progress, track-selection and teardown problems without rebuilding.

### Smallest acceptable UI diagnostic set

- Physical versus injected input origin.
- Command ID and admission outcome.
- Queue delay and application start/completion.
- Route generation before and after.
- Focus and overlay changes.
- Action dispatched.
- Frame heartbeat, work duration, present interval and present errors.
- Existing state tree and on-demand screenshot.

This is enough to trace a key from arrival through the action to the next presented frame.

### Next priority after the first useful device run

1. Restart-surviving private checkpoints and incident retention.
2. Runtime subsystem verbosity overrides.
3. Additional typed decision evidence for source delivery, route negotiation, Ether and persistence.
4. Opt-in incident screenshots with off-thread encoding.
5. More sophisticated automatic incident summaries.

If the desktop collector cannot remain active during ordinary owner use, move private checkpoints into tonight's mandatory deployment. Otherwise we have built excellent live diagnostics, not unattended postmortem diagnostics.

---

## Final acceptance ruling

I would consider observability first-class when a developer can take the following owner statements and answer them from retained evidence:

| Owner statement | Required answer |
|---|---|
| “It froze when I pressed Back.” | Was the key received? Which command? What action? Which operation consumed the time? When did presentation recover? |
| “The sound switched but the picture stuttered.” | Which tracks and generations changed? Was target audio accepted? How long did verified picture progress stop? What happened to feeding and queues? |
| “Subtitles never showed.” | Was the track selected? Did packets arrive and decode? Was a cue active? Did composition produce pixels? Did the surface submit them? |
| “It went back to the list.” | Which attempt ended? User action, cancellation, error or natural EOS? Was teardown successful? |
| “It worked yesterday but not today.” | Which build, runtime configuration, source category, route and firmware facts differ? |
| “The app disappeared.” | Was shutdown clean? What was its last recorded activity? What evidence survived, and how much was lost? |

If an answer is unknowable because webOS or Starfish does not expose the necessary fact, the report must identify that boundary precisely.

**The target is not that every bug can be conclusively diagnosed from logs. It is that every bug report immediately supplies the strongest available evidence, identifies the last known successful stage, and makes any missing evidence explicit.**

That is worth considerably more than adding hundreds of additional log statements.

---

*Read-only ruling against `081e4ad`; no files changed. I did not run the application, tests or a TV benchmark. The proposed capacities and performance thresholds are acceptance targets requiring device validation, not measured results.*
