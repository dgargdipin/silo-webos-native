# Overnight engineering decisions

**Recommendation: keep building. Parallelize host-verifiable implementation, serialize integration, and reserve hardware qualification for the next desktop session.**

I checked `26276bb`, `ba25379`, the current worktree bases at `6095952`, and the M2 plan. The owner-confirmed DTS:X recovery materially improves the outlook. It closes the immediate starvation diagnosis for that tested route. AAC and end-of-playback quality remain independent qualification items.

## 1. Integration — merge gates → audio → scheduler

Use a dedicated integration branch based on `6095952`. Keep each lane independently revertible.

| Order | Lane | Required re-verification |
|---|---|---|
| 1 | P0.1/P0.2 — gates and evidence | Full host suite, ASan/UBSan/LSan, Valgrind, ARM build, snapshot consistency, runner failure cases |
| 2 | P0.3/P0.5 — audio and AAC | Full host suite, ARM build, single-track invariants, codec payload tests, AAC packet traces, transcode tests |
| 3 | P0.4/P0.6 — scheduler and drain | Full host suite, ARM build, fake-clock scheduling, asymmetric backpressure, reordered PTS, EOF and callback races |
| Final | Integrated tree | Clean full host suite, complete leak gate, clean ARM build, package inspection, integrated regression tests |

**Conflict resolution in `src/main.cpp`**

Assign one integration owner. Resolve semantically using these boundaries:

- **Gates lane** owns snapshot publication, run identity, errors and terminal outcomes.
- **Audio lane** owns stream selection, route declaration, codec options and packet eligibility.
- **Scheduler lane** owns queue consumption, pacing, backpressure, clock handling and drain.
- **Integration owner** owns orchestration and lifecycle transitions.

Preserve `ba25379`'s multi-packet throughput as a regression invariant. Its 32-packet burst is a working baseline, although stopping both streams on the first refusal still needs improvement.

Never resolve `main.cpp` with whole-file `ours` or `theirs`. Review the combined diff against `6095952`.

**Stop rule:** a failed merge gate blocks the next integration merge. Independent worktrees may continue.

## 2. Device-only work — implement everything testable now

| Advance overnight | Explicitly defer |
|---|---|
| AAC ASC parsing, priming traces and experimental negative-PTS policy | Whether Starfish requires that policy |
| Generate matched AV1/VP9/H.264 AAC and E-AC3 fixtures | Actual native AAC audibility |
| Independent FFmpeg decoding and audio-content validation | Physical sink routing and firmware negotiation |
| Fake-clock playback with 93.75 DTS packets/s | Actual BUFFERLOW recovery across the media matrix |
| Synthetic delayed callbacks, BufferFull, EOF and inline EOS | Firmware-specific drain behavior |
| Reordered HEVC traces and tail-duration assertions | Visible end stutter and display cadence |
| TV runner, manifest, assertions and artifact capture | Actual device run results |
| ARM build and IPK inspection | Installation, remote behavior and panel appearance |

Add scheduler regressions at simulated 8, 16, 25 and 50 ms loop intervals. Include one stream refusing while the other remains writable.

Keep experimental AAC and EOS behaviors independently selectable. Preserve the known-working default until evidence supports changing it.

Record outcomes as **HOST PASS / TV PENDING / OUTPUT UNVERIFIED**. Historical device success belongs to the revision that produced it.

## 3. M2 continuation — proceed in parallel

**Do not freeze M2 pending all P1 work.** The M2 plan explicitly permits shell development while M1 device gates remain held.

Enforce this sequence:

1. Finish P0.2 snapshot ownership and freeze the debug contract.
2. Complete M2 Task 4 — Wayland keyboard, focus-loss reset, actual shell routing, `--headless`, concurrent publication.
3. Task 5 — shared paint model, software renderer, GLES shell painter, frame PNG capture.
4. Task 6 — deterministic rect and RGBA goldens, including deliberately failing comparison tests.
5. Task 7 — Mesa/llvmpipe experiment, time-boxed to two hours as planned.
6. Task 8 — initialize OpenWiki with architecture, commands, evidence status and known limitations.
7. Task 9 — rehearse scripted QA against headless mode and prepare deferred TV acceptance.

Start isolated renderer, golden and documentation work immediately. Serialize changes to `main.cpp`, `surface.cpp`, `debug_server.cpp` and shared CMake wiring behind the relevant P0 merges.

After M2 implementation readiness, advance M3's host-testable API models, recorded fixtures, mock server and screen scaffolding. Keep product behavior anchored to the existing web application.

**Gate:** M2 can become implementation-ready overnight. Milestone closure still requires the specified device and owner disposition.

## 4. Dolby Vision — native-first, preserve every available layer

**Recommendation: retain native DV as the primary route. Defer libdovi integration.**

| Input | Preferred route | Fallback policy |
|---|---|---|
| P5 | Native single-layer DV | Explicit unsupported if rejected |
| P7 MEL, embedded EL | Native dual-layer DV | Conversion only by explicit disposition |
| P7 FEL, embedded EL | Native dual-layer DV with all EL/RPU bytes retained | Never silently discard FEL |
| P7 separate BL/EL tracks | Implement and verify synchronized layer handling | Explicit hold until supported |
| P8.1 | Native DV with HDR10-compatible base | HDR10 only through explicit user choice |
| P8.4 | Native DV with HLG-compatible base | HLG only through explicit user choice |
| P10 AV1 | Native AV1 DV, preserve Dolby OBUs | Profile/compatibility-specific explicit disposition |
| Unknown or inconsistent DV metadata | Reject with diagnostic reason | No guessed route |

The new P5/P7/P8.1/P8.4/P10 results justify retaining these native candidates.

**The P7 result does not yet prove FEL reconstruction.** Accepted EL bytes, advancing callbacks and even DV display activation cannot independently establish enhancement-layer contribution. Qualify MEL and FEL separately using appropriate reference clips.

Kodi K:950–985 requests P7 conversion under its applicable conditions. Kodi B:962–1003 and 1320–1348 implement relevant conversion and layer-removal behavior. That is a useful compatibility reference, but the owner's fidelity requirement takes precedence over blindly reproducing Kodi's conversion policy.

Introduce libdovi when a reproducible native incompatibility requires an evaluated P7→P8.1 alternative, or when a concrete metadata-validation requirement justifies it.

P7→P8.1 conversion is potentially lossy, particularly for FEL. **Native rejection alone does not authorize automatic conversion.**

## 5. Observability — freeze `player.schemaVersion = 1`

Preserve existing flat fields for compatibility with current scripts. Add one canonical typed snapshot with the following groups.

| Group | Minimum fields |
|---|---|
| `run` | `id`, `gitSha`, `binarySha256`, `fixtureSha256`, `mode`, `firmware`, `elapsedMs`, `snapshotSeq` |
| `session` | `generation`, `segmentId`, `stage`, `outcome`, `loaded`, `playAccepted`, `playingObserved`, `demuxEof`, `eosRequested`, `eosCompleted`, `unloadCompleted` |
| `clock` | `presentationPtsNs`, `presentationAgeMs`, `frameReadyCount`, `playbackRate`, `maxCallbackGapMs`, `droppedFrames` |
| `video` and `audio` | `streamIndex`, `sourceCodec`, `wireCodec`, `profile`, `fedPackets`, `fedBytes`, `lastFedPtsNs`, `maxFedEndNs`, `leadMs`, `minLeadMs`, `queuePackets`, `queueBytes`, `feedFullCount`, `maxFeedGapMs` |
| `audio` additions | `sampleRateHz`, `channels`, `layout`, `framing`, `route`, `trackSelected`, `bufferUsedBytes`, `bufferTotalBytes`, `presentedPtsNs` |
| `video` additions | `width`, `height`, `fpsRate`, `fpsScale`, `hdrType`, `dvProfile`, `dvCompatibilityId`, `elPresent`, `rpuPresent`, `exportedReady` |
| `pipeline` | `bufferLowCount`, `bufferFullCount`, `feedErrors`, `errors`, `firstError`, `lastError`, `recentEvents` |
| `timing` | `loopMs`, `renderMs`, `swapMs`, `demuxMs`, `feedMs` each containing `n`, `avg`, `p95`, `max` |

Contract rules:

- Media timestamps in signed nanoseconds. Durations and wall-clock measurements in milliseconds using `steady_clock`.
- `leadMs = (maxFedEndNs - presentationPtsNs) / 1e6`.
- Unknown values are `null`. Preserve legitimate negative timestamps.
- Pipeline-level BUFFERLOW stays pipeline-level unless firmware identifies the stream.
- Independent audio presentation remains `null` until genuinely observable.
- Events contain sequence, monotonic timestamp, generation, type, numeric value and bounded sanitized text.
- Freeze terminal measurements before idle rendering overwrites them.
- Publish one immutable snapshot. HTTP threads never inspect live player containers.

Keep raw diagnostic traces outside the permanent schema. Require a regression test for every new permanent field.

## 6. Overnight prohibitions and owner checkpoint

**Do not:**

1. Reintroduce one-packet-per-loop scheduling.
2. Promote host simulations or historical counters to current TV passes.
3. Silently disable audio, convert lossless audio, discard DV enhancement layers, strip additional metadata or reduce resolution.
4. Change persistent TV settings, product defaults or the approved playback architecture.
5. Suppress sanitizer findings, skip required fixtures or bless unreviewed goldens.
6. Delete crash evidence or commit credentials, debug flags or downloaded owner media.
7. Expand into speculative infrastructure while concrete player defects remain.
8. Close milestones, cut over from the web application or release an unqualified IPK.

### The one owner checkpoint

**Stop at the first decision that would permanently trade away fidelity, change owner-visible product behavior, waive a failed acceptance criterion, or authorize milestone closure.**

Prepare a single consolidated decision packet containing the evidence, available alternatives, quality impact and recommendation. Leave the existing behavior intact pending the owner's decision.

Everything reversible and within the approved design can continue overnight, including implementation, integration, host verification, documentation, fixture preparation and packaging rehearsal.

**Target by morning:** integrated P0 recovery with green host and cross gates, M2 as close to implementation-ready as possible, and one reproducible device qualification batch ready to execute when the desktop returns.
