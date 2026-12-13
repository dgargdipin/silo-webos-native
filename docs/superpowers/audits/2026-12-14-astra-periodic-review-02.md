# Periodic Astra review - 2026-12-14T05:18:39+05:30

Reviewed range: `686f0e9..HEAD` (58 commits), tip `c60a540`.

# 1. VERDICT — STOP-AND-FIX

The project has crossed an important threshold since `686f0e9`. The production asynchronous playback path has played real media on the TV, the startup circular dependency has been broken, and the foundations for chapters, FreeType rendering, subtitle composition and track selection exist. My judgment has changed from **unsafe to integrate the playback engine** to **an integrated engine with several demonstrably unsafe contracts**. The most serious new finding is that a playing HTTP session can consume bytes from a different movie without detecting the substitution. I would not sign off this revision for daily use.

### Review evidence

| Item | Result |
|---|---|
| Baseline | `686f0e9` |
| Reviewed HEAD | `c60a540` |
| Changes | 58 commits, 153 files, +23,180 / −1,725 lines |
| Test inventory checker | PASS |
| Player QA script self-test | PASS |
| Focused host unit selection | 177 passed, 2,821 assertions, qualification caveat below |
| Adversarial QA cases | **13 passed, 8 failed**, 140 assertions |
| Additional focused probes | Resource substitution, HDR ordering, Feed parsing, audio switching, accounting and allocation defects reproduced |
| `git diff --check` | FAIL — `docs/fonts/DejaVuSans.LICENSE:53`, trailing blank line |
| Fresh qualified build, ARM, sanitizers, Mesa, installed TV | Unverified in this pass |
| Live Ether and TorBox | Unverified in this pass |

I read the requested review, plan, specification and ledger history before examining the requested git history and diff. I ran diagnostics with the checkout mounted read-only. The ordinary unit selection used a sibling build subsequently stamped `c60a540-dirty`, with additional working-tree changes, so I give it diagnostic weight only. The adversarial results came from a separate focused harness using the checkout's QA cases and host objects, working around the QA target's integration problems. They are not an official gate result.

**No repository files were modified. The reviewed working tree remains clean.**

# 2. REGRESSIONS

## 2.1 Ledger claims that do not survive inspection

| Claim | Finding at HEAD |
|---|---|
| Production state uses the asynchronous state worker, `progress.md:939–946,961–966` | Progress uses it. Production source loading, saving and retry still execute synchronously through `src/platform/shell_runtime.cpp:53–60,89–113`. |
| Session-only saves have their own result, `progress.md:1000–1003` | `src/platform/shell_runtime.cpp:259–263` converts them to `Applied` with `durable=false`. Both API serializers discard that flag, `src/main.cpp:1284–1299`, `src/platform/headless_shell.cpp:52–67`. This is a genuine regression in the previously added result contract. |
| Component-wise worker ownership solved, `progress.md:1006–1015` | Admission and close acknowledgements improved considerably. Reclamation and cancellation still clear shared state belonging to another attempt, `src/player/media_io_worker.cpp:648–667,832–847`. |
| Chapters handle zero-length entries, `progress.md:1016–1020` | Only equal starts collapse. End times are ignored, and the demuxer can invent a chapter at zero, `src/player/chapter_navigation.cpp:34–54`, `src/player/demuxer.cpp:169–174`. |
| Complete firmware JSON validation, `progress.md:1033–1037` | A substring search accepts malformed JSON, nested successes and contradictory duplicate values, `src/player/pipeline_adapter.hpp:1092–1115`. Reproduced. |
| Packet ledger balances at every instant, commit `c60a540` | Independent atomic loads and increments cannot provide a coherent snapshot, `src/player/media_io_worker.cpp:564–567,880–891`. I observed 29 inconsistent samples in one fixture run. This demonstrates inconsistent accounting snapshots, without establishing packet loss. |
| Audio selection is a proven transaction, commit `3dda8ce` | Old queued audio can fail the new route invariant during a switch. Reproduced against the production core. |
| Production resume identity is fixed, commit `1b8a213` | A weak locator digest is promoted into a durable identity and compared against itself. Equal-sized different resources collide. |

The old WK claim at `progress.md:953–960` was explicitly reversed at `progress.md:988–992`. The replacement work really did land in `ea0eff2`. That is a recovered false merge claim.

The night ledger itself needs reconciliation.

- `progress.md:1047–1058` references rewritten commits. The corresponding surviving commits include `ce82b78`, `41292b4`, `61cf1a6`, `ce27d48`, `b51b772` and `9b3a243`.
- The F006 and F013 descriptions are transposed. Redaction landed in `7ec6c25`, chapter rescaling in `b51b772`. `1d1747d` is the fixture replacement.
- The night plan promised at `progress.md:1041` is absent from the committed audit directory.
- The ledger ends at `34697cb`. Nine subsequent commits, including the production resume, subtitle, audio-switching and packet-accounting work, have no corresponding ledger assessment.

I accept the two short device observations at `progress.md:1021–1032` as historical observations. They establish that the async path played that fixture on that installation. They establish neither current HEAD qualification nor general firmware behavior.

## 2.2 Previous requirements still violated

The device consultation explicitly required the HDR declaration before Load, `docs/superpowers/audits/2026-12-13-astra-device-consult.md:135–145`. The adapter implements that facility. The production core still bypasses it.

The preceding periodic review also required removing synchronous teardown from the remote thread, establishing durable write outcomes, proving selected-release identity and protecting signed URLs. All four remain open to varying degrees.

## 2.3 Repairs I accept

There has been substantial real progress.

- Production attempt IDs advance, and terminal evidence is captured after cleanup, `src/main.cpp:784–801,825`.
- Accepted Play can initiate preroll without inventing a PLAYING callback. Resume uses a real callback baseline, `src/main.cpp:913–921`.
- The late-validator redirect case, cached-seek keyframe, repeat seek, checked chapter rescaling, parentheses redaction and tested two-second audio tail now pass their adversarial cases.
- Ether's unproven-release quarantine is the correct default, `src/ether/playback.cpp:366–376`.
- The FreeType engine, atlas, chapter model and menu are useful foundations worth retaining.

# 3. REMAINING DEFECTS

## P0 — Release and integration blockers

### P0.1 HTTP continuity can silently substitute the movie

**Reproduced.** A loopback server redirected the first range to `/movie?id=A` and a later range to `/movie?id=B`. Both resources had the same length and no validators. The reader returned A's bytes, then B's bytes. B opened independently also produced the same resource identity.

`src/player/range_avio.cpp:103–109` discards the query. The continuity check at `408–445` consequently accepts the change. The digest at `234–239` also excludes it. Changed paths can additionally pass with weak or insufficiently scoped validators. The redirect policy at `273–282` permits both HTTP and HTTPS.

This breaks two product rules simultaneously. It can substitute content during playback and attach the wrong watched or resume state to a different resource.

Require continuity of the complete effective resource, including content-selecting query parameters. Reject insecure protocol changes before following them. Permit signed-locator renewal only under an explicit trusted identity contract. Keep secrets out of diagnostics and stored display strings.

`src/main.cpp:880–892,935–942` also takes the identity just computed for the open attempt and returns it as the identity of the stored facts. `src/platform/application.cpp:250–261` compares those values. That comparison can succeed even without an existing library record.

Represent verified, tentative and unknown identity separately. A prompt asking the viewer whether to resume does not strengthen the underlying identity evidence.

### P0.2 HDR ordering and preservation evidence are unsafe

`src/player/starfish_pipeline.cpp:177–185` consumes `LoadSpec::hdrInfoJson` before Load. `src/player/playback_core.cpp:344–382` leaves it empty, issues Load, then constructs and submits the HDR declaration.

I reproduced an HLG load with an empty pre-Load declaration. An inline LOADCOMPLETED callback can initiate Play before the declaration arrives. The adapter test at `tests/unit/test_pipeline_contract.cpp:334–344` supplies the field directly and misses this production integration error.

There is a second independent defect. `src/player/load_payload.cpp:335–371` emits known VUI colour fields only when static SEI exists. F011 reproduced an HLG payload containing only `hdrType`. Known primaries, matrix and range disappeared from that declaration.

Finally, `src/player/playback_core.cpp:367,663–666` derives preservation from a nonempty payload and decoding from generic frame progress. `src/platform/playback_evidence.cpp:225–229` publishes both.

Separate the observations of source metadata, encoded metadata retained, declaration submitted, declaration accepted, decoding observed and output mode confirmed. Leave unavailable observations unknown. I have no evidence here of the panel's actual HLG mode or DV enhancement-layer behavior.

### P0.3 The Feed classifier can acknowledge rejected packets

These three responses all classified as successful in a focused probe.

```json
{"returnValue":"Ok",}
{"error":{"returnValue":"Ok"}}
{"returnValue":"Ok","returnValue":"Error"}
```

`src/player/pipeline_adapter.hpp:1092–1115` finds a quoted substring. `src/player/starfish_pipeline.cpp:383–418` subsequently counts successful submission, allowing the scheduler to retire the packet.

Require a bounded, complete parse with one unambiguous top-level result. Keep the observed firmware vocabulary. Unknown, contradictory or malformed replies must never advance accepted-packet accounting.

Also fix `src/player/packet_queue.hpp:29` and `src/player/starfish_pipeline.cpp:405–412`. A missing PTS can become DTS or zero for submission, then emerge as an observed PTS. Preserve the timestamp provenance.

### P0.4 Audio switching can destroy a working session

**Reproduced using the production core and the switch fixture.** I queued 21 eligible E-AC-3 packets, exceeding one scheduler wake, then requested AAC. The following tick failed with:

> route invariant: submitted stream 1 is not part of the active route

`src/player/playback_core.cpp:1022–1038` changes the active route before selection acknowledgment. `886–891` pumps media before servicing the switch. Old queues are cleared later at `960–962`. Rollback has the same exposure.

Freeze old-route admission and pumping at the transaction boundary. Fence every queued and pending packet by the full attempt key. Commit the new route only after the required evidence. Preserve the previous working route on refusal, or report a visible terminal failure if restoration itself fails.

Do not expose these controls to viewers until that test passes.

### P0.5 Signed-link privacy remains incomplete

`src/ui/add_source_screen.cpp:53–56,136` and `src/ui/text_entry.cpp:115–127,282–283` expose the editable link through the element model. `src/platform/shell_runtime.cpp:408–421` and `src/platform/debug_server.cpp:429–436` can publish that model through `/state`.

The parentheses case was repaired, but `src/media/redact.cpp:16–20,33–36,65–76` still has delimiter and locator-form gaps. Redacted locators are copied into persistent progress and diagnostics at `src/main.cpp:731,739,846`.

A TorBox URL is a capability. Keep its actual transport value in a restricted model. Produce a separate safe display value at the boundary, including while editing. Exercise apostrophes, fragments, encoded delimiters, user information and path-based secrets.

### P0.6 State transactions and command outcomes remain dishonest

`src/media/json_store.cpp:205–214` can fail after rename. The synchronous source mutation at `src/media/sources_model.cpp:112–116` cannot distinguish that outcome from a failure before replacement. A subsequent mutation based on the old model can overwrite the newly installed file.

The state worker's reconciliation at `src/media/state_worker.cpp:28–46,388–415` improves initialization, but infers the outcome by rereading. Ambiguity still needs an explicit unavailable/reconcile state. The production progress consumer at `src/main.cpp:694–700` must respect the typed outcome.

The command layer compounds this:

- Session-only writes reach the client as `applied`.
- A consumed player key is automatically completed as Applied, `src/platform/shell_runtime.cpp:289–291`, including refused operations.
- Resume can display “Playing” on admission, `src/platform/application.cpp:162–169`.
- Back can overwrite an actual cleanup failure with “Stopped”, `src/platform/application.cpp:202–206`, `src/main.cpp:805–811,923–925`.

These are user-visible and automation-visible violations of the observation rule.

### P0.7 Stop can still freeze the television UI

`src/media/player_session.cpp:547–590` performs synchronous teardown. `src/player/playback_core.cpp:1239–1244` waits up to 1,500 ms for media close and then invokes another 1,500 ms pipeline unload.

A slow network failure followed by Back can therefore occupy the application thread across two substantial waits, before any additional subtitle teardown cost.

Make stopping a driven state transition. Preserve terminal facts and keep remote input, painting and diagnostics responsive while reclamation completes. A timed-out teardown must remain a failed teardown.

## P1 — Required before a daily-driver candidate

| Area | Concrete failure |
|---|---|
| Seek cancellation | `src/player/media_io_worker.cpp:125–153,490–505` advances the key without necessarily interrupting the active range read. The curl timeout at `src/player/range_avio.cpp:270–283` can dominate latency. An obsolete failure can poison the current attempt while its event is discarded. |
| Attempt ownership | `src/player/media_io_worker.cpp:648–667,832–847` unconditionally changes shared reading and subtitle-lane state. Late reclamation or cancellation of A can disrupt B. |
| Queue fairness and tail drain | `src/player/playback_core.cpp:438–451` prefers video and stops on either full queue or a blocked pending packet. EOF waits for handoff drain, `src/player/io_handoff.cpp:103–110,132–141`. A sufficiently long one-stream tail can prevent the EOF-dependent escape at `playback_core.cpp:855–859`. The short fixture covers only one case. |
| Setup after seeks | `src/player/starfish_pipeline.cpp:496–527,885–916` needs a fresh setup gate per segment. An earlier Applied state must never authorize audio while the new video setup remains pending. Consolidate the overlapping eligibility tests at `playback_core.cpp:408–420` and `pipeline_adapter.hpp:267–271`. |
| Resume | F017 reproduces an unfinished replay at 720 seconds with unknown duration remaining watched, `src/media/library_store.cpp:207–210,240–247`. `src/main.cpp:749–755` also uses forward position deltas for checkpoint cadence. A long rewind can suppress periodic persistence until the old high-water mark is passed. |
| Evidence | `src/player/media_io_worker.cpp:880–891` lacks a coherent statistics snapshot. Raw callback distinctions and ordering are weakened at `src/player/pipeline_adapter.cpp:93–105`, `src/platform/playback_evidence.cpp:278–287`. Preserve event provenance and distinguish an event's real sequence from its displayed ordinal. |
| HTTP admission | F015 reproduces uppercase HTTP accepted by the form and routed differently by `src/player/media_io_worker.cpp:27,269–271`. Normalize once before dispatch. |
| Media inventory | F016 reproduces an MP4 cover image counted as another movie stream, `src/player/demuxer.cpp:335–339`, `src/player/playback_core.cpp:59–68`. Exclude attached pictures from playable-video cardinality. |

### P1.1 Chapter parity is unfinished

The owner requirement at `docs/superpowers/specs/2026-12-13-revised-product-direction.md:445–461` is explicit.

| Required behavior | HEAD |
|---|---|
| Container chapter names and timestamps | Present, checked rescaling repaired |
| Immutable inventory | Mostly present, unnecessarily copied at `src/main.cpp:893–894` |
| Ordinary seek path | Present, `src/media/player_session.cpp:368–372` |
| Menu with names, timestamps and scrolling | Present |
| Current chapter name | Production HUD model never supplies it, `src/main.cpp:946–957`. The fallback at `src/ui/player_hud.cpp:112–116` displays only a timestamp. |
| Next chapter and time remaining | Missing |
| Dedicated remote chapter actions | Missing from the seven-key abstraction, `src/ui/input.hpp:7`. HUD buttons alone are insufficient. |
| Missing, clamped and duplicate chapters | Partial. Synthetic zero chapter, ignored ends and EOF-only targets remain. |
| Honest pending and landed state | Incorrect under repeated navigation |

Both adversarial remote cases failed.

At 75 seconds, Next requests 120 seconds. While that seek is pending, the model can lose its verified position. `src/platform/application.cpp:187–197` substitutes zero and the second Next requests 60 seconds. **Next rewinds the movie.**

Separately, `src/ui/player_hud.cpp:213–232,243–252,320–330` removes the timeline when position becomes unavailable and loses focus. After the first jump lands, Right can cease seeking.

Define navigation against the last verified position and an explicit pending target. Preserve timeline focus across transient uncertainty. Publish the chapter request separately from its observed landing. A requested 10:00 landing at 9:58 remains 9:58.

Use observed physical key mappings for dedicated chapter actions, retaining the D-pad and menu route on remotes without those keys.

### P1.2 Track menus and subtitles are disconnected from production

`src/ui/player_hud.cpp:294–318,410–430` has track actions. `src/platform/application.hpp:70–111` and `application.cpp:156–211` do not supply the corresponding production commands.

The production binding at `src/main.cpp:899–905` invokes `continueOpen(startNs)` without an audio choice. A file requiring an explicit choice can reach a generic start refusal instead of a remote chooser.

The standalone subtitle implementation has additional integration blockers:

- No production consumer of the composed subtitle frame. The overlay hookups at `src/main.cpp:1489,1539` belong to the spike path.
- `src/player/subtitle_service.cpp:437–444` renders outside the lock and stamps the frame with the current key afterward. A seek or selection can turn old composition into apparently current output.
- `cueCount` is read and written across threads without consistent synchronization, `subtitle_service.cpp:213,393,403,491`.
- Subtitle selection revision and subsequent segment changes can diverge between session and core, `src/media/player_session.cpp:541–543`, `src/player/playback_core.cpp:929`.
- Bitmap placement needs consistent position and extent scaling, `src/player/subtitle_compositor.cpp:349–352`. Subtitle layers must respect modal ordering, `src/platform/surface.cpp:509–513`.

There is no complete per-item persistence of proven track choices.

### P1.3 Ether is still a quarantined subsystem

This remains the right safety posture. It is not a finished content path.

`CMakeLists.txt:45–49,89,137` and `src/main.cpp:642–647` show the gap between the Ether components, the Home implementation and the launched Sources application.

The current contract at `docs/ether/api.md:227,337,350–352` requires distinguishing a transient offer from the immutable selected release. Do not remove quarantine until the server supplies sufficient binding for the exact original, including authenticated range continuation under `docs/ether/api.md:377–381`.

Two adversarial cases reproduced independent lifecycle failures:

- **F012:** Ether stop intended a 47-byte JSON body. The HTTP server received zero bytes and returned 400. See `src/ether/http_client.cpp:148–165`.
- **F018:** A stopped response with accepted position 1832.25, sequence 17 and paused=true parsed as zero, zero and false. See `src/ether/contract.cpp:535–551`.

Validate the returned stop ID against the requested stop at `src/ether/playback.cpp:101–127`. Preserve the acknowledged final sample under `docs/ether/api.md:394–413`.

## P2 — Scope and maintenance debt

- Remove local-file entry from the production Add Source flow, `src/ui/add_source_screen.cpp:13–35`. Retain local fixtures behind test infrastructure.
- Simplify `src/media/source_resolver.cpp:51–68` to explicit supported source types. Unsupported schemes should receive a visible rejection.
- The filesystem-only sidecar search at `src/player/subtitle_sidecar.cpp:78–86` does not deliver same-source HTTP or Ether subtitles. Keep it fixture-only pending an authenticated source contract.
- Reconcile the ledger, QA findings and current commit identities. Add build and installation identity to future device evidence.

# 4. ARCHITECTURE AND DIRECTION

**Keep the decomposition. Reduce the number of independent owners of the same fact.**

The appropriate production architecture remains:

```text
Remote / debug commands
          ↓
      Application
          ↓
   One PlayerSession
          ↓
     PlaybackCore
       ↙       ↘
 MediaIo       PipelineAdapter
   ↓                ↓
FFmpeg + HTTP     Starfish

StateWorker ← immutable observations → UI / evidence
```

The scope actually makes this easier. There are two source admission policies, Ether and direct HTTP/HTTPS, feeding one playback implementation.

| Decision | Ruling |
|---|---|
| PlayerSession and PlaybackCore | Retain. Session owns viewer lifecycle and intent. Core owns the active playback transaction, segment and route. |
| MediaIoWorker and IoHandoff | Retain. Make all mutable attempt resources, including subtitle lanes, explicitly owned by one attempt. |
| Starfish adapter | Retain as the sole interpreter of native callbacks, setup acceptance and Feed results. Delete compatibility interpretations from higher layers as their replacements become authoritative. |
| State | Consolidate sources, progress, watched status and track choices behind one revisioned state service. Remove synchronous production writers. |
| Chapter handling | One normalized inventory and one navigation-policy implementation. HUD, menu and diagnostics read the same model. |
| Subtitles | Keep the decoder, libass and bitmap compositor. Integrate their output into the existing GLES scene and use the existing player clock. |
| UI and QA | Headless and TV must instantiate the same Application and use the same commands and snapshots. Delete duplicated command-result serialization. |
| Ether | One exact-original resolver and lifecycle client. Hand a proven transport descriptor to the existing MediaIoWorker. |
| Legacy spike | Freeze it as a reference until production parity is demonstrated. Then remove its competing lifecycle and rendering paths. |

The most visible architectural drift is in `src/main.cpp:642–965`. It is becoming another implementation of session identity, resume policy, observation, cleanup and UI state. Extract a production binding with explicit dependencies and test it directly.

There is a similar drift in chapter and track handling. The demuxer, session, navigation class, HUD and application each interpret part of the meaning of a chapter or selected track. Only the authoritative playback model should decide what is current, pending, refused or proven.

**Do not build another media browser abstraction, protocol framework, FFmpeg playback pipeline, second subtitle clock, parallel renderer or Ether-specific player.** There is no product requirement for SMB, USB, DLNA, NFS or WebDAV.

# 5. PERFORMANCE

The current UI does not meet the owner’s §2.10 acceptance criteria. FreeType and an atlas are meaningful improvements, but the frame loop remains unqualified.

## 5.1 Concrete costs

| Path | Finding |
|---|---|
| Steady-state HUD | In a warmed host probe with three chapters and 28 px DejaVu, the overlay frame performed **14 allocations**, emitted 44 glyph quads and performed zero new glyph rasterizations. |
| Application step | The same diagnostic setup counted **276 allocations** including the shell snapshot path. This is a host allocation observation, not ARM timing. |
| Playback queue capacity | Two 16 MiB elementary queues plus a shared 16 MiB handoff permit 48 MiB of configured packet storage before pending packets, FFmpeg, conversion buffers and subtitles. See `src/player/packet_queue.hpp:33–35`, `src/player/io_handoff.hpp:40–42`. |
| Feed work | Sixteen attempts and a 2 ms scheduler budget per wake, `src/player/packet_queue.hpp:88–91`. This does not bound the rest of the tick. |
| Text atlas | The alpha atlas has a bounded nominal footprint. `src/platform/gles_text.cpp:67–89` still uploads the whole texture when the revision changes. LRU reuse also needs an in-flight frame lifetime guarantee. |
| Subtitle memory | A cue-count cap does not bound decoded bitmap bytes. `src/player/subtitle_service.cpp:396–406,437–444` and `src/platform/surface.cpp:431–450` retain, copy and upload potentially expensive image data. |
| Blocking work | Synchronous source writes and teardown still run on the application path. JSON construction also remains in playback work, `src/player/load_payload.cpp:318–325`. |

The likely frame-loop offenders are visible at `src/platform/application.cpp:102–105,403–409`, `src/platform/shell_runtime.cpp:175–182,408–421`, `src/ui/focus.cpp:66–88` and `src/ui/chapter_menu.cpp:33,63,118`. Rebuilding strings, element trees, copied chapter lists and snapshots defeats dirty-update rendering.

`src/main.cpp:1320,1362,1391–1399` also needs end-to-end timing around event processing, application work, rendering and presentation. A fixed polling interval combined with swap blocking is a particularly poor fit for a two-core television.

## 5.2 Visual acceptance

The current token set at `src/ui/theme.hpp:15–48` is incomplete. Screens still contain literal colors and geometry, including `src/ui/player_hud.cpp:19–36`, `src/ui/track_menu.cpp:208`, `src/ui/resume_prompt.cpp:11–13` and `src/ui/sources_screen.cpp:11`.

The production font initialization at `src/main.cpp:208` remains too close to a single-size text system. The composition at `src/platform/surface.cpp:509–513` also needs layer-correct text drawing so underlying glyphs cannot bleed through modal surfaces.

I would reject any further screen packet that adds inline styling.

The target remains one theme data set containing the 1080p grid, 88 px safe margins, color roles, typography scale, spacing, radii, focus lift, easing and motion durations. Use approximately 120 ms focus motion, 150 ms hero settle and at most 200 ms overlay transitions. Transform and opacity are sufficient. FreeType is the production text engine throughout.

## 5.3 Measurements required next

Every serious device run must capture:

- Full-frame p50, p95, p99, maximum and counts over **16.6 ms**, including swap and presentation.
- Remote event to visible focus change, repeated-key behavior and missed presentations.
- Allocations and bytes per warmed focus, paint and playback tick. The focus/paint target is **zero**.
- Glyph rasterizations, atlas evictions, dirty upload bytes, artwork uploads and worst-frame quad counts.
- Per-lane queued bytes, accepted timestamp lead, starvation intervals, Feed duration, rejection duration and audio/video advancement.
- RSS peak and plateau over a feature-length session, repeated opens, large subtitles and artwork churn.
- Cancellation-to-close latency, Back-to-responsive-screen latency and pending teardown duration.

Decode artwork off-thread. Bound both cache bytes and uploads per frame. Pin resources referenced by an outstanding draw list. Establish the upload budget through actual TV measurements before expanding Home.

# 6. TEST STRATEGY

The ordinary suite is particularly weak at integration boundaries. A correct adapter unit test and a correct HUD unit test can coexist with a production application that supplies neither the declaration nor the command.

## 6.1 Disposition of `tests/qa/`

The adversarial cases are practical. The failures are sufficiently concrete to drive engineering decisions.

| Reproduced failure | Disposition |
|---|---|
| F011 HLG colour declaration | Promote immediately |
| F012 Ether DELETE body | Promote immediately |
| F015 uppercase HTTP | Promote immediately |
| F016 MP4 artwork | Promote immediately |
| F017 unknown-duration replay | Promote immediately |
| F018 accepted Ether stop sample | Promote immediately |
| Right stops seeking after a landed jump | Promote immediately |
| Repeated Next rewinds during pending seek | Promote immediately |

The current QA harness is a maintenance problem. `CMakeLists.txt:207–244` maintains another incomplete production source list. QA cases also carry implementation-inclusion workarounds, including `tests/qa/qa_remote.cpp:12–13`.

Build reusable production libraries once, then link unit, adversarial and integration targets against them. Keep experimental findings opt-in. Move a confirmed regression into the mandatory gate when repaired.

The historical results in `tests/qa/FINDINGS.md` should remain dated observations. Several earlier failures now pass.

## 6.2 Tests to add

| Test name | Required proof |
|---|---|
| `RangeRedirectQueryChangeRejectsBeforeDelivery` | Equal length, same path, different resource-selecting query. Zero B bytes delivered. |
| `RangeIdentityRejectsWeakCrossResourceValidation` | Matching weak tags or modification dates cannot authorize another object. |
| `ProductionResumeRequiresIndependentStoredIdentity` | No entry, weak identity, changed release and signed renewal remain distinct. |
| `CoreDeclaresHdrBeforeInlineLoadCompleted` | Production core through adapter, including inline callback ordering. |
| `HlgWithoutSeiRetainsKnownVui` | Preserve all known colour fields independently of mastering metadata. |
| `FeedReplyRejectsNestedDuplicateAndMalformedSuccess` | No accepted-packet increment and no head retirement. |
| `AudioSwitchWithQueuedOldRoutePackets` | More than one wake of old audio, new selection, explicit refusal and rollback. |
| `SeekInterruptsBlockedRangeAndIgnoresOldFailure` | A superseded read cannot poison the replacement segment. |
| `LateCloseACannotClearBSubtitleOrReadState` | Exercise both close orders with active B. |
| `LongAudioTailBeyondAllQueueBudgets` | Continuous advancement through a tail larger than all buffers. Repeat with video-only tail. |
| `PacketLedgerConcurrentSnapshotIsConsistent` | Sample during conversion, queueing, refusal, cancellation and close. |
| `UncertainRenameBlocksNextMutationUntilReconciled` | Inject failure after rename and before directory durability. |
| `SessionOnlyCompletionSurvivesBothApiBindings` | Compare identical physical, debug and headless outcomes. |
| `SignedLinkNeverAppearsInElementSnapshot` | Inspect editing, rejection, status, persistence, terminal records and logs. |
| `SubtitleSeekDuringCompositionCannotRestampOldFrame` | Pause the compositor between render and publication. Run under TSan. |
| `ChapterNavigationUsesVerifiedOrPendingTarget` | Repeated keys, missing position, boundaries, refusal, duplicate starts, zero-length and clamped chapters. |
| `ApplicationWarmedFocusAndPaintAllocateZero` | Instrument the full production application path, including modal overlays. |

## 6.3 Device automation is currently capable of passing a no-op

This deserves particular attention.

I supplied the chapter scenario with a mock that remained Playing at position zero and performed no chapter jumps. **All five chapter checks passed.**

`tools/device_probe.py:94–137` looks for the wrong HUD location, reconstructs control order and assumes navigation succeeded. `241–254` tests whether playback remains Playing. It never requires the requested chapter, a changed segment or an observed landing.

Other gaps include the URI argument at `tools/device_probe.py:187`, terminal-only end checks at `211`, and incomplete performance evidence at `301–315`.

Change the runner to consume the published focus graph, verify every command completion, bind the expected source and fresh attempt, and require actual target and landing evidence. A permanently Playing stub must fail the scenario.

`tools/device-batch.sh:49–53` also needs reliable failure propagation and installed-build identity. Preserve complete failure output. The headless shell at `src/platform/headless_shell.cpp:27` must exercise the same Application boundary as the TV.

# 7. NEXT WAVES

Exactly three waves. Each has an integration gate. A packet being implemented or passing its isolated tests does not establish that the wave has landed.

## Wave 12 — Restore trustworthy playback and state contracts

| Packet | File ownership | Acceptance |
|---|---|---|
| **N12** | `range_avio.*`, `source_resolver.*`, `redact.*`, `library_store.*` | No resource substitution or protocol downgrade. Independent durable identity. Uppercase HTTP and secret-handling cases pass. |
| **A12** | `pipeline_adapter.*`, `starfish_pipeline.*`, `load_payload.*` | Strict Feed parser, complete HDR declarations, segment-local setup gates and timestamp provenance. |
| **C12** | `playback_core.*`, `packet_queue.*` | Pre-Load HDR through the real core. Transactional switch and rollback. Fair draining, bounded work and long-tail completion. |
| **WK12** | `media_io_worker.*`, `io_handoff.*`, `demuxer.*` | Interruptible replacement seeks, attempt-owned reclamation, coherent accounting and attached-picture exclusion. |
| **W12** | `state_worker.*`, `json_store.*`, `sources_model.*` | One production writer with explicit durable, uncertain, session-only and rejected outcomes. Replay and checkpoint regression coverage. |
| **Q12** | `application.*`, `shell_runtime.*`, `headless_shell.*`, `main.cpp`, `player_session.*`, `playback_evidence.*` | Nonblocking stop, honest command completion, one attempt identity, retained cleanup evidence, no raw signed input in snapshots. |
| **ET12** | `src/ether/{http_client,contract,playback}.*` | Correct DELETE body, matching stop ID, accepted final sample and retained exact-release quarantine. |

**Wave gate:** Fresh qualified host build, ARM cross-build, inventory check, all confirmed P0 regressions promoted and passing, sanitizer coverage for ownership transitions, accurate ledger at the actual integration commit.

**Must not build:** New browsing surfaces, artwork pipelines, additional protocols, alternate decoders, speculative fallback routes or viewer-facing audio switching before transactional safety is demonstrated.

## Wave 13 — Complete the standalone remote viewing experience

| Packet | File ownership | Acceptance |
|---|---|---|
| **CH13** | `chapter_navigation.*`, `chapter_menu.*`, chapter inventory support in `demuxer.*` | One normalized container inventory. No invented chapters. Correct handling of absent titles, malformed entries, duplicate starts, duration clamps and unknown duration. |
| **T13** | `player_hud.*`, `track_menu.*`, `resume_prompt.*`, `input.*` | Named current and next chapter, countdown, menu timestamps, dedicated chapter actions where supported, stable focus during pending seeks, complete audio and subtitle rows. |
| **Q13** | `application.*`, `player_session.*`, `main.cpp`, production binding | Real opening decisions, resume/start-over, ordinary chapter seeks, explicit audio choice, same-session switching and refusal. Persist proven choices by media identity. |
| **S13** | `subtitle_service.*`, `subtitle_decoder.*`, `subtitle_compositor.*`, subtitle handoff | Safe generation ownership, styled ASS/SSA, SRT, bitmap and forced-only rendering, clock-correct pause/seek, bounded memory and visible refusal. |
| **Y13** | `theme.*`, `text_engine.*`, `glyph_atlas.*`, `gles_text.*`, `surface.*`, shell screens | FreeType across production, token-only styling, large type hierarchy, correct ellipsis, one lifted focus, bounded uploads, modal ordering and specified motion. |
| **D13** | `device_probe.py`, `tv_assert_player.py`, `device-batch.sh`, integration fixtures | Negative controls fail. Remote navigation verifies the active focus, actual target, new segment and observed landing for every supported operation. |

**Wave gate:** A viewer using only the physical remote opens a plain link, chooses required tracks, watches, seeks, operates chapters, changes subtitles, pauses, stops, reopens and resumes. Test missing chapters and unsupported tracks explicitly. Capture the full production performance counters on the installed build.

**Must not build:** Another chapter seek engine, synthetic chapter lists, guessed physical keycodes, silently selected audio, plain-text ASS substitution, a bitmap-font redesign or new literal screen styling.

## Wave 14 — Integrate proven Ether originals and qualify the product

| Packet | File ownership | Acceptance |
|---|---|---|
| **E14** | `src/ether/*`, `docs/ether/api.md`, resolver contract tests | Server-backed immutable release binding, exact-original admission, authenticated ranges, renewal continuity, cancellation, progress and idempotent stop. Denied or unproven versions remain unavailable. |
| **B14** | Home, detail, search, settings and version-picker screens under `src/ui/`, Application routing | A real Ether catalog and saved direct links. Continue Watching, item detail, actual version differences, search, stable Back and restored rail focus. Display only observed metadata. |
| **P14** | Frame loop, GLES renderer, bounded artwork cache, telemetry and performance tests | Measured §2.10 conformance on the two-core TV, zero warmed focus/paint allocations, bounded artwork and glyph work, sustained playback and memory stability. |
| **V14** | `tests/qa/`, qualified build configuration, packaging and installed-device runner | Fresh host and ARM qualification, sanitizers, Mesa rendering checks and an installed-IPK evidence matrix across SDR, HDR10, HLG, supported DV, supported lossless audio, seeking, track changes and long playback. |
| **R14** | Legacy spike entry points, duplicate bindings and release ledger | Remove redundant production implementations after demonstrated parity. Record exact build, installed artifact, device observations and remaining unknowns. |

**Wave gate:** The installed application proves the chosen original is the content played, preserves the supported encoded fidelity, reports unsupported combinations honestly, and meets the measured UI budgets. Where the server cannot prove a release, Ether playback remains unavailable and the Ether product gate remains open.

**Must not build:** Transcoding, quality ladders, automatic replacement releases, protocol fallback, unsupported storage integrations, a separate Ether playback engine or fabricated catalog data.

# 8. THE SINGLE HIGHEST RISK

**The player can currently lose the identity of what it is playing while continuing to report success.** The reproduced A-to-B HTTP range substitution is especially dangerous because the decoder may continue advancing, the UI may remain smooth, and the resulting progress may be durably associated with the wrong movie. The same architectural weakness appears when a planned route is represented as active, a constructed HDR declaration is represented as preservation, or a consumed command is represented as an applied operation. Those false successes undermine the very evidence being used to qualify the product. My first sign-off requirement is a continuous, independently verifiable chain from the viewer's selected resource through the bytes submitted to Starfish, the observed playback attempt and the state ultimately persisted. Until that chain holds, a successful-looking device run is insufficient grounds to merge.
