# Lead ruling — fix startup before integrating the HUD

**The production player has introduced a circular startup dependency that the signed-off M1 player did not have.** Restore the M1 feed-admission contract while preserving the stricter production evidence contract.

I would authorize that repair immediately. I would hold the HUD and FreeType integration until the playback and evidence regressions below are addressed.

I reviewed the recovery history, subsequent Astra reviews, revised product direction, progress ledger, and current implementation. I also ran focused host reproductions using the production `PlaybackCore`, `PlayerSession`, callback dispatch and scripted media doubles.

One important provenance issue first. This worktree is at `b556b93`. Committed `df42d6c` still passed `PipelineStats{}` into production evidence at `main.cpp:729,1239`. The real stats accessor and publication landed in `987b8ad`. Your IPK may have included uncommitted changes or an earlier configure-time version stamp. Treat the device observations as useful evidence, but establish the actual executable identity in the next batch.

---

# 1. Startup and first-feed contract

## What M1 actually did

I checked the signed-off recovery baseline, `36d7c7d`, against the current tree.

| Operation | Exact behavior |
|---|---|
| `LOADCOMPLETED` | Sets `loaded=true` and reserves initial Play. `src/player/pipeline_adapter.cpp:119–141` |
| Initial Play | Adapter invokes `api->Play()` after HDR admission. `starfish_pipeline.cpp:834–858` |
| Successful Play return | Sets `playOk=true`, `playAccepted=true` **and `playing=true`**. `pipeline_adapter.cpp:217–233` |
| `PLAYING` callback | Independently latches `playingObserved=true`. `pipeline_adapter.cpp:166–176` |
| M1 feed admission | `st.loaded && st.playing`. `src/main.cpp:1894–1902` |
| Starfish feed admission | `playOk_ && stats_.playing`. `starfish_pipeline.cpp:290–298` |
| Production transition | `st.loaded && st.playAccepted && st.playingObserved`. `playback_core.cpp:677–701` |
| Production feed admission | Returns immediately unless `CoreState::Playing`. `playback_core.cpp:761–777` |

The historical implementation is unambiguous. At `36d7c7d`, the corresponding lines are `main.cpp:1489`, `pipeline_adapter.cpp:195–210`, and `starfish_pipeline.cpp:288`.

**M1 could feed immediately after successful Play return, without a PLAYING callback.**

The separation of Play acceptance from actual observation was introduced to correct misleading diagnostics. The production extraction subsequently turned that observation into a prerequisite for providing decoder input. The regression is even recorded in `progress.md:709–712`.

### What we know about the firmware

Your trace establishes that this attempt did not deliver `PLAYING` within the startup deadline while receiving zero elementary data.

It does **not** establish that the firmware universally emits `PLAYING` only after Feed. The callback may arrive inline, after preroll, or potentially never on a particular route.

The correct implementation must tolerate all three orderings. We have sufficient evidence to change the admission contract now without guessing which ordering the firmware guarantees.

## Host reproduction

I made a temporary, out-of-tree experiment that separated feed eligibility from the Playing phase. The probe supplied a queued video packet and used the repository's scripted callback dispatcher.

| Scripted firmware behavior | Current core | Experimental admission |
|---|---|---|
| Play accepted, no PLAYING | Zero feeds, startup failure | One feed, remains Starting, startup failure |
| PLAYING inline during Play | One feed, Playing | One feed, Playing |
| PLAYING delivered only after accepted Feed | Zero feeds, startup failure | One feed, then Playing |

All three used exactly one initial Play.

This establishes the software dependency and demonstrates the proposed correction against scripted behavior. It is not device qualification.

## Packet A9/C9 — exact implementation specification

### Adapter owns transport readiness

Introduce an explicitly named `feedReady` fact in `PipelineStats`, backed by the adapter's current transport state.

The logical predicate is:

```cpp
const bool hdrReady =
    hdrState == HdrSignalling::NotRequested ||
    hdrState == HdrSignalling::Accepted;

feedReady =
    currentLoad &&
    loaded &&
    initialPlayAccepted &&
    transportAllowsFeed &&
    hdrReady &&
    !startupFailed &&
    !setupFailed &&
    !unloading;
```

`transportAllowsFeed` becomes true on accepted initial Play, remains independent of `playingObserved`, and closes on pause, teardown, failure or replacement. Resume must reopen it through an accepted resume operation.

For the immediate repair, the existing `playOk_ && stats_.playing` provides the underlying readiness latch. Rename or explicitly expose its semantics so nobody mistakes it for callback evidence again.

Keep these facts separate:

| Fact | Meaning |
|---|---|
| `playAccepted` | The relevant Play ABI call succeeded |
| `feedReady` | The current pipeline admits elementary data |
| `playingObserved` | A genuine PLAYING callback occurred |
| `firstFrameSeen` | An unfenced FRAMEREADY occurred |
| `positionVerified` | Presentation belongs to the qualified current segment |

Do not set `playingObserved` from Play return, packet acceptance, elapsed time or a successful segment event.

### PlaybackCore owns scheduling and lifecycle

Change `PlaybackCore::tick()` around `playback_core.cpp:769–787`.

The core should use the following logic, with one coherent adapter sample and the existing failure precedence:

```cpp
const bool eligiblePhase =
    snap_.state == CoreState::Loading ||
    snap_.state == CoreState::Playing;

const bool mayPump =
    eligiblePhase &&
    st.generation == snap_.segment &&
    st.loaded &&
    st.playAccepted &&
    st.feedReady &&
    producerSetupAcknowledged &&
    !st.startupFailed &&
    !hdrSignallingBlocks(st.hdrState) &&
    !hdrSignallingFailed(st.hdrState);
```

`producerSetupAcknowledged` means the matching `Prepared` or `SeekCompleted` has been consumed. The existing `landingGateOpen_` is already set from these events at `playback_core.cpp:493–499`. Make its broader purpose explicit or introduce a distinct preparation latch.

When `mayPump` is true:

1. Drain the existing bounded media handoff.
2. Run the existing scheduler.
3. Preserve packet identity across refusals.
4. Remain in Starting until actual transport observation.
5. Permit the ordinary EOS transition only after transport readiness has been observed and any outstanding landing has qualified.

No second pump, bootstrap packet copy, additional Play, or special H.264 path.

The existing `CoreState::Loading` already projects to `SessionPhase::Starting` once loaded, at `player_session.cpp:89–91`. Another public lifecycle phase is unnecessary.

### Preserve these invariants

- **Exactly one initial Play per Load.** Keep the reservation under the callback mutex, the duplicate counter, context rechecks and unlocked ABI invocation.
- **No early feed.** A PLAYING callback arriving inside Play cannot authorize Feed before Play returns successfully.
- **HDR declaration first.** Pending blocks admission. Failed terminates the attempt. Required signalling must explicitly reach Accepted.
- **First video setup exactly once.** Preserve `setTimeToDecode → sendSegmentEvent → Feed` at `starfish_pipeline.cpp:299–332,745–769`.
- **No dependent audio before video setup succeeds.** The scheduler prioritizes eligible initial video, but currently can choose audio if video is absent or backed off (`packet_queue.cpp:142–155`). Add an explicit setup barrier covering both streams.
- **Bounded preroll.** Retain the existing 1.6-second horizon, 16 attempts and 2 ms work budget per wake (`packet_queue.hpp:80–100`). `BufferFull` retains the identical head and uses the existing backoff.

One additional HDR defect deserves correction in this packet. `PlaybackCore::start()` currently calls `load()` before declaring its required HDR payload (`playback_core.cpp:346–370`). A synchronous `LOADCOMPLETED` can therefore admit Play before the adapter knows HDR is required. Carry the required declaration into the load transaction and establish Pending before entering the Load ABI. Resolve it before the sole initial Play. Ensure a deferred resolution cannot permanently consume the Play reservation without dispatching it.

### Failure handling

Keep the current independent deadlines.

| Condition | Required result |
|---|---|
| No LOADCOMPLETED | Fail after the existing 15-second load budget |
| Play refused | Immediate startup failure |
| HDR refused | Immediate failure, zero submitted packets |
| Decode-time or segment setup refused | Immediate failure with the specific cause |
| Play accepted, no PLAYING | Continue bounded preroll, fail at the existing 10-second Starting deadline |
| PLAYING observed, no frame | Existing absolute 20-second first-frame watchdog |
| Frames advance without PLAYING | Record the frames and presentation, retain transport observation as false, fail the current transport qualification |
| EOF during preroll | Do not let Draining bypass the unresolved startup deadline |

Accepted packets must never reset startup, first-frame or presentation-progress deadlines.

If the TV proves advancing presentation without ever issuing PLAYING, return that evidence for a separate transport-contract decision. Do not silently introduce a timer-based or frame-based substitute.

### Required regression tests

Use `tests/support/scripted_pipeline.hpp`, `scripted_media_io.hpp`, the virtual clock and packet ledger. Extend the scripted pipeline to exercise the actual HDR admission and setup decisions, which it currently simplifies.

| File | Test names to add |
|---|---|
| `test_playback_core.cpp` | `accepted_play_prerolls_before_playing_callback`, `playing_callback_after_first_feed_starts_playback`, `missing_playing_after_feed_times_out`, `preroll_eof_cannot_bypass_startup` |
| `test_pipeline_contract.cpp` | `inline_playing_does_not_authorize_unaccepted_play`, `duplicate_loadcompleted_dispatches_one_initial_play`, `inline_load_cannot_outrun_required_hdr`, `deferred_video_setup_blocks_audio` |
| `test_async_session.cpp` | `session_starts_when_playing_depends_on_feed`, `starting_feed_retains_refused_head`, `stale_generation_cannot_bootstrap_playback` |
| `test_player_session.cpp` | `pause_resume_requires_current_transport_evidence`, `reopen_uses_fresh_worker_attempt` |

The existing core double defaults both acceptance and observation to true (`test_playback_core.cpp:26–29,62–63`). That is why the suite missed this ordering.

---

# 2. First three device measurements if PLAYING still never arrives

Instrument these before the single TV batch. Each measurement should carry attempt ID, pipeline generation, monotonic timestamp and ordered event sequence.

### 1. Prove what actually crossed the Feed ABI

Record:

- `playRequests`, actual Play ABI call count, return value and timestamp.
- First Feed attempt and first accepted Feed timestamp.
- `video.fedPackets`, `audio.fedPackets`, bytes, first and last accepted PTS.
- Per-stream refusals, `feedErrors`, first raw Feed response.
- Worker `packetsRead`, `packetsConverted`, `packetsPushed`, `packetsFailed`, queue occupancy.

**What this proves:** Whether the startup repair reaches firmware, whether the producer supplies data, whether the adapter refuses it, and whether both declared streams receive data.

Use the typed production fields `player.video.fedPackets` and `player.audio.fedPackets`. The flat `fedVideoPackets` field belongs to the older serializer.

### 2. Prove decoder setup and elementary-stream correctness

Record the ordered sequence:

```text
LOADCOMPLETED
Play return
HDR state
first selected video packet
setTimeToDecode outcome
sendSegmentEvent outcome
first video Feed response
first audio Feed response
```

Include `startSegmentAccepted`, actual source dimensions and frame rate, selected stream indices, AAC framing, first video keyframe flag and bounded Annex-B framing diagnostics.

**What this proves:** Whether the decoder received a usable initial segment and correctly framed original elementary data.

`progress.md:196` already records that AVCC submission produced zero frames on this TV while Annex-B worked. The `4096×2304 @ 60` diagnostic is also consistent with the resolution-cap query path at `starfish_pipeline.cpp:190–207`. Do not interpret that line as the file's actual resolution without checking the demux inventory.

### 3. Prove callback ordering and presentation independently

Capture the complete bounded startup trace with raw numeric callback type, mapped name, timestamp, numeric value and sanitized text.

Include:

- `PLAYING`, `FRAMEREADY`, `PAUSED`, `INT_ERROR`, `STR_ERROR`.
- `frameReadyCount`, successive `presentationPtsNs`, `fencedFrames`, `staleCallbacks`.
- `bufferFullEvents`, first/last error, exported-window readiness.

The mapper currently collapses unknown event types to `OTHER` (`starfish_pipeline.cpp:31–60`). The typed event record loses their numeric type.

**What this proves:** Whether PLAYING is absent, incorrectly mapped, delayed behind preroll, or unnecessary for actual presentation on this firmware.

If accepted data and advancing FRAMEREADY are present, this becomes a transport-observation issue. If data is accepted and presentation remains absent, investigate setup, framing and decoder starvation before changing any route.

Do not change codecs, suppress audio, strip Dolby Vision or reduce resolution during these tests.

---

# 3. `/state` evidence review

**Verdict — the live evidence is materially improved, but the terminal evidence is currently incorrect.** There are also several remaining instances of inferred or misattributed information.

## P0 — Terminal publication loses real adapter evidence

This is the most serious defect after startup.

`src/main.cpp:718–730` effectively does:

```cpp
const auto terminal = session->snapshot();
session->stop(stopError);
evidence.observe(terminal, session->route(), session->pipelineStats());
```

However:

- `PlayerSession::stop()` destroys `core_` at `player_session.cpp:394–398`.
- `pipelineStats()` returns default-constructed stats when `core_` is absent at `player_session.cpp:351–353`.
- The saved snapshot precedes the final cleanup result and, on user stop, precedes the terminal outcome itself.
- `PlaybackEvidence::observe()` freezes only a terminal snapshot whose cleanup is resolved (`playback_evidence.cpp:261–271`).

I reproduced this directly.

```text
Adapter unloadCompleted       1
Published unloadCompleted     0
Published generation          0
Evidence retained/frozen      false
```

The latest `buildState()` change retains a JSON string after teardown. That string can still contain the wrong lifecycle state and fabricated zero counters.

**Fix:** Retain the pre-stop snapshot for progress persistence. After stop, publish the final session snapshot and final adapter statistics before destroying the session. Obtain stats directly from the still-owned adapter, or cache a terminal stats snapshot inside `PlayerSession`. Preserve both playback outcome and cleanup outcome independently.

Include synchronous open refusal, cancellation, user stop, natural end, decoder failure and failed unload in the same terminal-publication path.

## P0 — Attempt identity repeats across playback sessions

This will likely become your next device blocker.

- `main.cpp:636` constructs one long-lived `MediaIoWorker`.
- `main.cpp:1178–1179` constructs a new `PlayerSession` for every open.
- `player_session.cpp:167,198–201` derives the attempt from that object's previous snapshot. Each new object starts at attempt 1.
- `media_io_worker.cpp:574–580` explicitly rejects a previously opened or closed session ID.
- `playback_evidence.cpp:266` rejects attempts less than or equal to an already frozen terminal attempt.

The second open can therefore be rejected by the worker. Correctly freezing attempt 1 would also prevent another attempt 1 from replacing its evidence.

Allocate attempt IDs from the application or worker lifetime. Pass the allocated identity into the session and use it consistently for commands, packets, callbacks and evidence.

## Other evidence corrections

| Location | Finding and required change |
|---|---|
| `main.cpp:1190–1196` | An admitted open immediately displays and logs “Playing”. Display Opening until the observed phase changes. Rename `sessionPlaying` to reflect ownership of the player surface. |
| `playback_evidence.cpp:120–122` | Live `loaded`, `playAccepted`, `playingObserved` are correctly sourced when adapter stats exist. Distinguish an unavailable adapter sample from measured false or zero. Preserve historical load completion separately from current loaded state after unload. |
| `playback_evidence.cpp:131–138` | Requested, observed and verified positions are appropriately separated. Preserve that distinction. An old observed sample can remain after a seek, so expose its segment or invalidate it for current-segment consumers. |
| `playback_evidence.cpp:186,217` | Both streams receive the same aggregate `feedBufferFull`. Publish the aggregate once, expose actual scheduler per-stream refusals, or leave unavailable stream counters null. This was already identified in periodic review 02. |
| `playback_evidence.cpp:209–213` | `passthrough` overstates what a native wire route establishes. Report native elementary submission and distinguish planned selection from accepted-track evidence. Receiver passthrough remains unknown. |
| `playback_evidence.cpp:174–181` | Absent DV configuration should produce null EL/RPU evidence. A constructed HDR payload alone does not establish end-to-end metadata preservation. Keep declaration, signalling, decoding and panel output independent. |
| `player_session.hpp:65–69` | Default disposition is Playable before inventory exists. Publish an undecided disposition during Opening. |
| `playback_core.cpp:803–821` | Resume immediately returns to Playing after Play acceptance. Historical PLAYING is insufficient for current transport observation. Model resume as pending until fresh transport evidence. |
| `main.cpp:1243–1247` | Diagnostics never populate production elapsed time, sequence or timing samples. Populate them from real measurements. |
| `playback_evidence.cpp:229–245` | Preserve raw event IDs and redact credential-bearing error/event text. UTF-8 sanitization alone is insufficient. |

The correct choices already present are nullable independent audio PTS, nullable panel output confirmation, genuine presentation-derived observed position and exact EOS request/generation validation.

Keep those.

### Fix the consumer too

`tools/tv_assert_player.py:91–127` is incompatible with the installed production workflow. It requires `applied` when the TV reports `session-only`, then looks for flat `state`, `position`, `firstFrame` and `outcome` fields.

Update it to consume the typed v1 schema, handle explicitly requested session-only operation, poll command completion, verify the attempt being inspected, and require terminal cleanup evidence. A stale record must never pass the next attempt's assertions.

---

# 4. FreeType and HUD review against §2.10

## FreeType — retain the engine, hold the production rendering path

The engine has useful foundations: explicit font selection, deterministic load flags, actual glyph advances, UTF-8 handling, grayscale coverage and missing-glyph accounting.

The proposed paint path is unsuitable for the TV hot loop.

`src/ui/text_engine.cpp:170–245` constructs line vectors, loads glyphs, allocates a coverage surface and rasterizes text on each render. `shell_paint.cpp:30–58` subsequently copies that coverage and scans it into thresholded opaque rectangles.

That is a useful host reference renderer. It would be expensive and visually inferior as the normal GLES text renderer.

Required changes:

1. **One theme object.** Centralize typeface, font sizes, weights, spacing, palette, corner radii, focus transforms and motion curves. Publish active token values and a theme revision in debug state.
2. **Persistent glyph atlas.** Key glyphs by face, size and rasterization parameters. Cache measured text runs. Upload missing glyph coverage once with bounded per-frame work.
3. **Actual grayscale blending.** Draw textured quads using coverage alpha. Preserve the thresholded rectangle path only for the existing deterministic reference tests.
4. **No frame-thread font I/O.** Provision and verify the packaged font, initialize it outside interaction, and explicitly report missing glyphs or a missing face.
5. **Bounded text layout.** Apply measured clipping and ellipsis to chapter names, titles and signed-link display labels.

The current `ShellRuntime::paint()` at `src/platform/shell_runtime.cpp:134–145` still calls the bitmap-oriented wrappers. Merely linking FreeType does not switch production rendering.

## HUD and chapter menu — retain interaction logic, revise presentation

There is a good starting interaction model here. Unknown timeline values are handled explicitly, the chapter list has an eight-row window, and menu Back has priority.

The current implementation violates several owner requirements.

| Finding | Required change |
|---|---|
| `player_hud.cpp:13–37` hardcodes geometry and colors, including 120 px margins | Derive geometry from the shared 1920×1080 grid and 88 px safe-area tokens. |
| `chapter_menu.cpp:10–16,62–70` hardcodes another independent visual design | Consume the same typography, panel, spacing and row tokens. |
| `player_hud.cpp:239–253` calls `build()` on every update | Retain the element tree and focus graph. Update only changed values. |
| `player_hud.cpp:106–203` rebuilds vectors, strings, graph and layout | Recompute structural layout only when controls, inventory, theme or viewport change. |
| `chapter_menu.cpp:31–36,103–117` copies the inventory and rebuilds on movement | Share immutable inventory. Reuse eight row slots and update the window only when necessary. |
| `focus.cpp:66–98` constructs strings and mutates a transition map | Use stable element handles and preallocated transition storage. Preserve the existing 120 ms cubic-out motion. |
| `player_hud.cpp:253,277–310` toggles visibility instantly | Add token-driven opacity/translation enter and leave transitions, at most 200 ms, with immediate input handling. |
| `player_hud.cpp:94–99` trusts externally supplied chapter text | Derive the displayed chapter from the verified position and immutable inventory. Add remaining time to next chapter. |

I measured **58 heap allocations in a warmed, unchanged HUD update** on the host, using a two-chapter model and moving an already-prepared replacement model into `update()`. This excludes the separate paint pass. The exact count is host-specific, but the zero-allocation requirement is already demonstrably unmet.

### There is also a rendering correctness defect

The HUD assigns panel and progress-fill backgrounds. However, `shell_paint.cpp:77–102` skips backgrounds for non-focusable elements and substitutes global button colors for focusable elements.

Consequently, a correct element-tree test does not guarantee that the panel or timeline fill actually appears.

Unify background painting and text painting. Test rendered pixels, including transparent pixels outside the HUD.

Use `Surface::renderFramePlayback(...)` at `surface.cpp:475–495`, preserve the transparent video plane and establish explicit subtitle/HUD/modal layer ordering. Do not pass an opaque shell clear rectangle into playback.

### Smoothness gate

Before declaring this ready:

- Zero allocations in warmed focus movement and unchanged paint.
- No repeated text rasterization or upload for unchanged strings.
- Input processed before sampling and painting.
- One active visible focus, including during chapter-menu transitions.
- No full-frame texture upload for ordinary HUD updates.
- No synchronous storage or diagnostic JSON work on the frame thread.
- Actual TV frame timing measured against 16.6 ms, including p95, p99, maximum and missed frames.

Production currently serializes evidence every frame, constructs another shell snapshot, and publishes state at both `main.cpp:1260` and `2143`. `gles_shell.cpp:65–66` also allocates a vertex vector on each draw.

Remove those costs before adding more animation. I recommend a 5 Hz diagnostic publication cadence plus immediate lifecycle transitions, with serialization on a worker consuming immutable snapshots. Keep the lightweight playback control sample at scheduler cadence.

---

# 5. Chapters — minimal production wiring

The media worker already transports chapters correctly at the inventory boundary.

```text
Demuxer::chapters()
    → OpenedMedia::chapters
    → MediaIoWorker::Opened
    → PlayerSession inventory
```

See `demuxer.cpp:290–305`, `media_io.hpp:38–42`, and `media_io_worker.cpp:240–248`.

No new chapter reader or demux operation is needed.

## P0 chapter defect discovered during review

`demuxer.cpp:142–143` converts chapter timestamps using:

```cpp
(c.start * (int64_t)c.timeBaseNum * 1000000000LL) / den
```

The intermediate product can overflow before division.

I reproduced this with UBSan using a chapter at 60 seconds with a `1/1000000000` time base.

```text
Expected startNs     60000000000
Observed startNs      4659767778
UBSan                 signed integer overflow
```

Use FFmpeg's checked rational rescaling, with valid time-base checks and explicit handling of invalid timestamps. Preserve sorted, clamped and deduplicated chapter starts. Avoid manufacturing a chapter at zero for a container whose first real chapter begins later if the HUD is meant to report only container chapters.

Fix this before trusting chapter integration tests.

## Ownership

**PlayerSession owns the immutable chapter navigation model for the playback attempt.**

| Component | Responsibility |
|---|---|
| Demuxer / worker | Extract and publish container inventory once |
| `PlayerSession` | Construct one `ChapterNavigation`, expose it through the immutable snapshot, validate actions |
| `PlaybackCore` | Ordinary seek, flush, generation fencing and landing verification |
| HUD / chapter menu | Display observed state and return interaction intents |
| Application controller | Dispatch those intents to the owning session |
| `main.cpp` | Composition and lifecycle only |

A suitable snapshot extension is:

```cpp
std::shared_ptr<const player::ChapterNavigation> chapters;
bool seekPending = false;
std::optional<int> currentChapter;
std::optional<int64_t> remainingToNextChapterNs;
```

Create the navigation object once when `Opened` is consumed. Reset it on a new attempt. Preserve the same immutable object across seeks.

### Previous, next and list selection

Use the existing navigation semantics in `chapter_navigation.cpp:58–85`.

```cpp
const auto& nav = *snapshot.chapters;
const int index = next
    ? nav.nextIndex(snapshot.positionNs)
    : nav.prevIndex(snapshot.positionNs);

if (index >= 0)
    session.seekToNs(nav.jumpTarget(index));
```

Require a verified current-segment position for relative chapter navigation. Reject unavailable or stale commands explicitly.

- **Next** seeks to the first start strictly after the observed position.
- **Previous** seeks to the last start strictly before the observed position. Inside a chapter, this restarts it. At its exact start, it goes to the preceding chapter.
- **List selection** resolves a valid index in the current attempt and seeks to that exact normalized start.
- No wraparound, reload, second player, independent chapter clock or optimistic chapter change.

The current HUD's `chapterIndex() > 0` Previous rule at `player_hud.cpp:213` conflicts with the existing navigation mathematics. Use `prevIndex()` consistently and adjust the HUD edge test.

Add dedicated semantic `NextChapter` and `PreviousChapter` actions in `ui/input.hpp` and `platform/remote_input.cpp`. Map physical keys after observing the actual remote codes. Keep both actions reachable through ordinary D-pad controls.

### Landing honesty

Use the following display rule:

```cpp
if (snapshot.chapters &&
    snapshot.hasPosition &&
    snapshot.positionVerified &&
    !snapshot.seekPending) {
    const auto p = snapshot.positionNs;
    const auto current = snapshot.chapters->currentIndex(p);
    const auto next = snapshot.chapters->nextIndex(p);
}
```

The current chapter label comes from `entries()[current].label`. Remaining time is `entries()[next].startNs - p` when a next entry exists.

While seeking, show the target separately as pending. Do not mark the selected row as current. On landing, recompute from the actual presentation position.

**Delete `ChapterNavigation::isCurrent()` as a current-marker predicate.** Its ten-second tolerance can make two chapters current simultaneously. The existing test explicitly demonstrates that at `test_chapter_navigation.cpp:194–198`.

For example, a jump to 10:00 that lands on 9:58 must continue displaying the preceding chapter until presentation crosses 10:00.

One more seek regression needs attention. `PlaybackCore::seek()` calls `discardHandedOff()` after posting the new seek (`playback_core.cpp:841–856`). That helper drains even packets carrying the newly advanced key. The worker already invalidates previous-segment lanes in `io_handoff.cpp:78–87`. Remove the indiscriminate second drain or make it incapable of discarding fresh packets.

---

# 6. Next three work waves — six hours, three agents, one TV batch

Use three exclusive implementation lanes. The coordinator owns CMake, integration, gates and the progress ledger. Serialize builds under the existing build lock with at most two compile jobs total. Three agents can inspect and implement concurrently without running three competing builds.

These are proposed packet IDs continuing the recovery ledger.

## Wave 9 — unblock first presentation and restore evidence

**00:00–01:45**

| Agent | Packet | Exclusive ownership | Acceptance |
|---|---|---|---|
| 1 | **A9** | `pipeline_adapter.*`, `starfish_pipeline.cpp`, `load_payload.*`, `test_pipeline_contract.cpp` | Explicit feed readiness, single initial Play, inline/deferred HDR ordering, video setup barrier, timestamped startup trace. |
| 2 | **C9/T9** | `playback_core.*`, `player_session.*`, scripted doubles, core/session tests | Starting preroll, callback-dependent startup regression passes, bounded failure, fresh attempt IDs, terminal adapter sample retained. |
| 3 | **EV9/X9** | `main.cpp`, `playback_evidence.*`, `test_playback_evidence.cpp`, `tools/tv_assert_player.py` | Correct final snapshot after teardown, v1 nullable evidence, truthful Opening status, session-only QA workflow and fresh-attempt assertions. |

Freeze the readiness fields and attempt-ID interface at the beginning of the wave. Merge A9 → C9 → EV9.

**Exit gate:** The reported failure is reproduced against the old implementation by a permanent regression, the new implementation passes all three callback orderings, and two consecutive opens through one worker retain distinct terminal evidence.

Do not start production HUD composition before this gate.

## Wave 10 — chapter correctness and rendering foundations

**01:45–03:30**

| Agent | Packet | Exclusive ownership | Acceptance |
|---|---|---|---|
| 1 | **D10/CH10** | `demuxer.*`, `chapter_navigation.*`, `player_session.*`, `playback_core.*`, chapter/session tests | Overflow-safe timestamps, immutable chapter inventory, ordinary seek actions, fresh packets survive seek, verified early-keyframe landing. |
| 2 | **Y10/P10** | `ui/theme.*`, `focus.*`, `player_hud.*`, `chapter_menu.*`, `input.hpp`, corresponding tests | Shared observable tokens, 88 px safe area, retained HUD, bounded menu, countdown, one focus, no optimistic markers. |
| 3 | **FT10/V10** | `text_engine.*`, `text_layout.*`, `shell_paint.*`, `paint.*`, `gles_shell.*`, `surface.*` | Reusable glyph cache and paint buffers, alpha coverage, transparent overlay, visible backgrounds and progress fill, warmed allocation measurements. |

**Exit gate:** Chapter and HUD integration tests include a real timestamp time base, an earlier keyframe, a pending seek, no chapters and a replaced attempt. Software reference goldens remain green. Mesa proves composition and transparent untouched pixels.

If the atlas work overruns, retain the last qualified renderer for the playback qualification build and explicitly leave the new presentation lane unqualified.

## Wave 11 — application integration and one device qualification batch

**03:30–05:00 implementation and qualification preparation. 05:00–06:00 serialized TV batch.**

| Agent | Packet | Exclusive ownership | Acceptance |
|---|---|---|---|
| 1 | **Q11/X11** | `main.cpp`, `platform/application.*`, `shell_runtime.*`, `remote_input.*`, `headless_shell.*` | Physical/debug command FIFO, HUD action dispatch, modal Back priority, nonblocking player lifecycle, production scheduler wakeups. |
| 2 | **EV11/PERF11** | `playback_evidence.*`, `debug_server.*`, timing/publication support, integration tests | Single typed evidence publisher, bounded off-thread serialization, event timing, no live mutable player reads, production timing and allocation measurements. |
| 3 | **QA11/E11/PK11** | `tools/tv_assert_player.py`, `tv_run.py`, package checks, fixture generation, application scenario tests | Known ELF and fixture identities, real production-path regression rehearsal, session-only and retained-terminal validation, repeatable device script. |

Coordinator runs the qualified host suite, inventory checks, ASan/UBSan/LSan, leak gate, relevant worker concurrency checks, Mesa, ARM cross-build and packaged-executable verification. Record any incomplete gate as incomplete.

### Single TV batch, in order

| Priority | Scenario | Required evidence |
|---|---|---|
| 1 | Cold launch → Sources → same HTTP `spike-clear.mkv` | One Load, one initial Play, exact first-feed ordering, accepted original A/V, actual callbacks, advancing presentation, no unexplained errors. |
| 2 | Natural end → reopen → Back → reopen | Distinct attempt IDs, correctly matched EOS and unload evidence, successful return, no stale record or second-open refusal. |
| 3 | Longer H.264/AAC original with known chapters | Pause/resume, previous/next, menu jump, truthful earlier-keyframe position, no additional Load. |
| 4 | Original DTS control and previously qualified HDR/DV control | Exact original routes, metadata and signalling preserved, accepted streams and presentation evidence. |
| 5 | Rapid HUD/menu navigation during higher-bitrate playback | Frame distribution, missed frames, allocation/upload pressure, feed lead, callback gaps and remote responsiveness. |

Use the same identified candidate throughout the batch. Keep the historical M1 reference available under trusted QA launch for comparison if production fails.

Audio audibility, A/V sync, panel HDR/DV mode and FEL contribution remain separately qualified facts. A successful packet trace cannot close them.

---

# 7. What I would delete or consolidate

In priority order:

1. **Retire the overloaded `playing` boolean.** Replace its readiness use with `feedReady`. Keep genuine callback observation separately.
2. **Remove the duplicate evidence construction.** Production evidence, spike JSON at `main.cpp:796–1000`, and `ShellRuntime::playerSnapshotJson()` at `shell_runtime.cpp:22–49` should converge on one typed evidence model with compatibility projections for existing runners.
3. **Remove atomic player intents and the separate command-result ID range.** `main.cpp:638–653,1046–1089` currently consumes physical player input while debug player commands receive rejection. Neither path can support a trustworthy chapter/HUD workflow.
4. **Remove the duplicate open ownership and legacy `SessionState` decisions.** Drive lifecycle from `SessionPhase`, `SessionOutcome` and `CleanupResult`. A cancelled attempt must never take the natural-end persistence path.
5. **Consolidate chapter ownership.** One immutable navigation object, one qualified position, one current-index calculation. Remove duplicated chapter-name state and tolerant current markers.
6. **Consolidate rendering primitives.** One retained overlay-capable painter with background, text, focus transform and clipping support. Keep the M2 bitmap fixture isolated.
7. **Freeze the independent spike loop.** Port qualification scenarios to `PlayerSession` under QA/X4. Delete the independent orchestration only after equivalent device evidence under X5, consistent with the earlier Astra ruling.

Do not allocate these six hours to SMB, USB, scanning, catalogue expansion, software conversion experiments or automatic compatibility routes. Production acquisition remains plain HTTP/HTTPS and proven Ether originals through the same engine.

---

# 8. The single riskiest assumption

**That the historical `playing` flag represented an observed firmware transport transition.**

It did not. It represented successful Play acceptance combined with an internal readiness latch.

That semantic confusion has already produced a playback deadlock. The opposite mistake would produce an application that announces successful playback while the decoder is stalled.

The invariant I would put at the top of the next fleet brief is:

> **Play acceptance authorizes bounded decoder input. PLAYING establishes observed transport state. Advancing presentation establishes media progress. Every fact must belong to the same attempt, route and segment.**

Preserve that distinction through the adapter, scheduler, session, HUD, persistence and device runner.

**Review disposition:** Approve the startup repair specification. Hold production integration and M3 sign-off pending the Wave 9 regressions and installed-device evidence.

I left the worktree unchanged. The experimental startup modification, teardown reproduction, HUD allocation measurement and chapter overflow probe were performed outside the repository. No ARM build or TV result is claimed by this review.
