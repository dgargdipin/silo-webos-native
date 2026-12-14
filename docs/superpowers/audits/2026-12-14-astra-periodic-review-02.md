# Periodic Astra review - 2026-12-14T10:00:55+05:30

Reviewed range: `c60a540..HEAD` (21 commits), tip `ded70ee`.

# 1. VERDICT — STOP-AND-FIX

The branch has improved materially since `c60a540`. I accept the pre-Load HDR declaration repair, independent HDR evidence fields, the old-audio-queue fence, and the narrower HTTP continuity fixes. I also accept the new application rehearsal as useful coverage. **I withdraw none of the remaining integration holds.** Production still cannot offer the required audio choice, subtitle selection is disconnected, resource identity remains ambiguous, teardown blocks the frame thread, and the device runner can certify an operation that never happened. The new subtitle presentation code introduces additional correctness defects.

**Review scope:** `c60a540..ded70ee`, 21 commits, 49 files, 4,641 insertions and 244 deletions. I read the requested audit, plan, specification and ledger history before examining the changes.

| Verification | Result |
|---|---|
| `git diff --check` | PASS |
| Test inventory | PASS — 61 source files and 58 unit-test files registered |
| Player QA script self-test | PASS |
| Application compiler check with `-Wswitch` | Five unhandled track-menu outcomes |
| Chapter probe against an unchanging player | **False PASS — 5/5, exit 0** |
| Player checker against a failed attempt with zero frames | **Accepted** |
| Committed adversarial QA inventory | 21 cases, including smoke |
| Fresh qualified host build, ARM build, sanitizers, Mesa and TV | Unverified in this pass |

The review worktree lacks the qualified FFmpeg installation. The sibling development tree has uncommitted changes, including additional QA cases. I have excluded its execution results from HEAD qualification. No repository files were modified.

# 2. REGRESSIONS AND LEDGER RECONCILIATION

## 2.1 Claims that do not survive inspection

| Claim | Finding at `ded70ee` |
|---|---|
| The HUD offers audio controls. `docs/superpowers/audits/2026-12-14-morning-handoff.md:94–96` | **False in production.** `src/main.cpp:956–967` supplies no track inventory. `src/platform/application.hpp:75–110` exposes no selection operations. `src/platform/application.cpp:161–210` ignores all five track-menu outcomes. |
| Subtitles reach the screen. `progress.md:1086–1087` | A sink and GLES path exist. The viewer cannot activate them, and `src/platform/surface.cpp:646–652` draws the texture **before** uploading the new pixels. |
| A signed locator cannot substitute another movie. `progress.md:1090–1092` | The particular `?id=A` to `?id=B` case is repaired. `src/player/range_avio.cpp:237–252,258–286` still guesses which parameters identify content and sorts them. Equal-length replacements remain possible. |
| Duplicate Feed keys are errors. Morning handoff, line 15 | Ordinary duplicates are rejected. `src/player/pipeline_adapter.hpp:1102–1117` parses the document, then counts literal key spellings. Equivalent escaped JSON keys can evade that check. |
| Adding a source focuses its new row. Commit `697e576` | `src/platform/shell_runtime.cpp:82–83` moves `next` and reads its size in separate arguments of the same call. Argument evaluation order can leave the size observation operating on the moved-from model. The new test at `tests/unit/test_shell_debug.cpp:838–855` starts with an empty list, which hides the wrong-row case. |
| Ether settings route was merged. `progress.md:979–983,1004–1005` | The screen implementation exists. The production executable's source lists at `CMakeLists.txt:45–58,86–102` omit the Ether client and settings screen. `src/platform/shell_runtime.cpp:285–375` contains no Ether navigation destination. |
| The corrected ledger identifies the landed work. `progress.md:1047–1059,1075–1098` | The old rewritten hashes remain. The correction itself reverses the QA identifiers. `tests/qa/FINDINGS.md:50,105` identifies **F006 as redaction** and **F013 as chapters**. The surviving commits are `7ec6c25` and `b51b772`, respectively. |
| The mixed fixture contains ASS, and `spike-subs` lasts two seconds. `progress.md:1061–1063`, morning handoff, lines 57–61 | I inspected the committed fixtures with FFprobe. `long-mixed.mkv` contains SubRip, duration 120.021 s. `spike-subs.mkv` contains ASS, duration 6.023 s. `tools/make-device-fixtures.sh:59–64` explicitly encodes SRT. |
| 17 of 37 adversarial cases fail. Morning handoff, lines 108–123 | Only 21 cases are committed. The larger suite exists in the sibling development tree. Its currently available log reports a different inventory again. These figures cannot qualify this commit. |

There is a further ledger gap. `progress.md` ends with P0.4 still being fixed. The audio fence, final HDR repair, scheme changes, snapshot redaction, navigation changes, device tooling and final `ded70ee` identity changes need a commit-addressable reconciliation.

The previously corrected WK integration claim at `progress.md:988–992` remains a genuine recovery. I found no evidence that the worker implementation was subsequently removed.

## 2.2 New regressions introduced in this range

1. **Scheme normalization can corrupt the source store.** `src/media/sources_model.cpp:128–153` compares the original spelling before `SourceResolver::probe()` normalizes it at `src/media/source_resolver.cpp:89–92`. Add `http://host/movie`, then `HTTP://host/movie`. Both stored entries can become identical. Reload rejects duplicate URIs at `src/media/sources_model.cpp:50–54`. Removal also compares the unnormalized argument at lines 157–160.

2. **Subtitle selection now reports application before initialization.** The worker owns decoder opening, which is the correct architectural change. However, `src/player/subtitle_service.cpp:105–133` immediately commits `selected` and returns it as applied. The decoder can subsequently fail at lines 318–325, after the old compositor has already been flushed at line 299.

3. **The overlay can show another cue or another movie's subtitle.** The GL upload follows the draw, the compositor resets its serial at `src/player/subtitle_compositor.cpp:85,91–92`, and `Surface` retains its uploaded serial across attempts. `src/main.cpp:779–813` never withdraws the subtitle surface on teardown.

4. **Back now creates a navigation cycle.** Sources → Back → shell → Back → Sources at `src/platform/shell_runtime.cpp:317–321,359–363`. The old trap was real. Restoring a permanent route to the M2 demonstration screen is the wrong product resolution.

## 2.3 Repairs I accept

- `src/player/playback_core.cpp:344–367` now supplies the declaration through `LoadSpec`, and `src/player/starfish_pipeline.cpp:177–185` installs the pending requirement before Load.
- `src/player/load_payload.cpp:364–383` retains independently known HLG/VUI fields without requiring mastering SEI.
- `src/player/playback_core.cpp:410–420,861–870,1110–1132` fences superseded queues and distinguishes an in-flight audio route from the committed one.
- `src/player/range_avio.cpp:487–527` closes the previously demonstrated same-path selector change and rejects date-only authorization for changed paths. `key` is now retained as a selector.
- `src/player/subtitle_service.cpp:36–47,496–531` introduces an actual join and captures the composition identity before rendering.
- `tests/unit/test_application_e2e.cpp:655–767` exercises substantially more of the viewing lifecycle than the previous recording stub.
- The night plan and midnight review are now committed.

These are valuable changes. Keep them.

# 3. REMAINING DEFECTS

## P0 — Integration and release blockers

### P0.1 — Resource identity still permits silent substitution

`src/player/range_avio.cpp:237–286,292–297,466–527`

There are four remaining failures.

- A service can use `?token=A` and `?token=B` to select different objects. Both are discarded from the content key. Even names containing the substring `token` are discarded.
- Sorting query components equates repeated parameters whose order can change server interpretation.
- A strong ETag is scoped to a resource. Identical ETag strings on two different paths do not independently establish that their content is the same.
- The same path and size with no strong content validator still produces a durable identity.

There is also a protocol defect. Curl follows HTTP and HTTPS redirects at lines 331–341. `secure` is initialized from the first **effective** origin at lines 476–482. An initial HTTPS request redirected to HTTP can therefore succeed. An intermediate downgrade can occur before the final URL is examined.

`src/main.cpp:896–902,945–952` then returns the identity computed for the current attempt as the identity of the stored facts. `src/platform/application.cpp:257–261` compares those values.

**Ruling:** Preserve the original transport policy across every redirect. Treat arbitrary query material as content-selecting unless a specific trusted contract proves otherwise. Separate locator continuity, representation validation and durable media identity. Weak evidence may support an explicitly identified uncertain resume offer under the owner's link policy. It must never become verified identity or authorize substitution.

### P0.2 — The selected audio programme can change without permission

`src/media/player_session.cpp:279–292,351–366`  
`src/player/playback_core.cpp:185–200,320–339`

Open a film with an explicitly chosen French audio stream and request a pre-start resume decision. `continueOpen(startNs)` retains the earlier plan for its playability check, but passes its default `audioIndex = -1` into `startCore()`. The core replans and can prepare English.

A second issue concerns commentary. The demuxer reads the title at `src/player/demuxer.cpp:375–376`, but only disposition flags establish the role at lines 377–384. A high-ranked commentary stream identified by title alone can outrank the default programme.

A third issue concerns the unavailable preferred track. `AudioChoiceRequired` reaches `AwaitingStartDecision`, but the application only decides resume. It attempts to start, receives a refusal and cancels the attempt at `src/platform/application.cpp:270–276`.

**Ruling:** Freeze one selected route across the resume decision. If the programme role or supported track is ambiguous, ask the viewer. Keep the existing probe alive. Never reinterpret an omitted selection as permission to choose again.

### P0.3 — Audio switching still has incorrect transaction identity

`src/player/playback_core.cpp:922–987,992–1007,1089–1133`

The old-queue crash is substantially addressed. Three failure scenarios remain.

- Request track B, then request C before B settles. The second call clears and rewrites `audioSel_` before discovering that a switch is active. The first transaction can then complete against the second request's evidence.
- `PlayerSession` updates its key immediately after selection admission at `src/media/player_session.cpp:487–490`. Subsequent core reprime and rollback steps advance it again. The session does not continuously adopt the resulting key. A subsequent subtitle operation can target an obsolete segment.
- An audio packet without either timestamp becomes PTS zero at `src/player/packet_queue.hpp:29`. That value can satisfy the near-zero switch proof at `src/player/playback_core.cpp:596–597` and `src/player/pipeline_adapter.hpp:1028–1049`.

The producer can also fail asynchronously during the target seek. `src/player/media_io_worker.cpp:414–423` publishes Failed, and `src/player/playback_core.cpp:548–551` immediately fails the entire attempt. The rollback machinery primarily handles synchronous refusal and timeout.

**Ruling:** Every switch needs an immutable request identity, independent refusal evidence for subsequent requests, valid timestamp provenance, and a tested recovery path for asynchronous producer failures. Keep live switching unavailable until these cases pass.

### P0.4 — A rejected Feed can still be counted as accepted

`src/player/pipeline_adapter.hpp:1092–1121`

The following well-formed response has two logically identical keys:

```json
{"return\u0056alue":"Error","returnValue":"Ok"}
```

The parsed object can retain the final success value while the raw search sees exactly one literal `"returnValue"`.

`src/player/starfish_pipeline.cpp:383–418` subsequently counts the packet as accepted. The scheduler retires it.

Use a bounded parser that counts decoded object members during parsing, rejects duplicate decoded keys and requires the complete documented shape. Preserve bare-token compatibility only where supported by evidence.

### P0.5 — Stop and cancellation can freeze the remote UI

`src/main.cpp:779–801,933–935`  
`src/media/player_session.cpp:587–611`  
`src/player/playback_core.cpp:255–262,1263–1277`

Back enters synchronous teardown from the frame-owned controller. It now joins the subtitle thread, waits up to 1,500 ms for media close, then invokes a pipeline unload with another 1,500 ms budget.

Those waits already permit approximately three seconds without servicing the frame loop, excluding the join and any blocking ABI invocation.

A separate ownership defect remains at `src/player/media_io_worker.cpp:656–675,840–855`. Reclaiming A clears shared reading and subtitle-lane state even when B owns the demuxer. Cancelling an obsolete key also clears the shared subtitle queue.

A replacement seek advances the attempt at lines 135–163, while the active read is only interrupted at a later packet boundary, lines 498–505. Curl's transfer timeout is 60 seconds at `src/player/range_avio.cpp:334–335`.

**Ruling:** Back initiates asynchronous, attempt-owned cleanup. The frame loop remains responsive throughout. Only the owning attempt may mutate its producer, retained cues, callback registration or cleanup outcome.

### P0.6 — Signed-link privacy remains incomplete

`src/platform/shell_runtime.cpp:419–427` improves ordinary element redaction. It does not settle the problem.

- `src/media/redact.cpp:16–20` treats an apostrophe as a delimiter. A legitimate title containing an apostrophe can leave the remaining signed query outside the redacted substring.
- Lines 33–36 preserve query components without `=`.
- Lines 65–76 retain the entire path and fragment. Both can carry capabilities.
- `src/main.cpp:731,739,856,960` uses these utilities in state, logs and UI.
- `src/media/sources_model.cpp:107–112` persists complete locators.

An editable capability should never enter the diagnostic element model. Do not rely on reconstructing secrets from arbitrary prose after the fact. Maintain separate transport, display, diagnostic and storage representations. Require protected storage for saved capabilities, with an explicit session-only alternative.

### P0.7 — State transactions and command results remain dishonest

`src/media/json_store.cpp:205–214` can successfully rename a replacement and subsequently report failure. `src/media/sources_model.cpp:112–116` collapses this into an ordinary failed save, and `src/platform/shell_runtime.cpp:103–108` retains the old model.

A subsequent save from that model can erase the change already committed to disk.

Additional failures:

- `src/platform/shell_runtime.cpp:265–269` produces Applied with `durable=false`. `src/main.cpp:1294–1309` discards the durability flag. The API can certify a session-only addition as durable.
- A consumed player key automatically becomes Applied at `src/platform/shell_runtime.cpp:295–297`, including refused or ineffective actions.
- Resume can display “Playing” immediately after admission at `src/platform/application.cpp:162–169`, while the core correctly awaits fresh transport evidence at `src/player/playback_core.cpp:1160–1181`.
- Back overwrites a genuine unload failure with “Stopped” at `src/platform/application.cpp:202–206`.
- The production binding returns successful stop unconditionally at `src/main.cpp:933–935`.

These violate the owner's observation rule directly.

### P0.8 — Device qualification can pass a completely ineffective workflow

**Reproduced in this review.** I supplied `tools/device_probe.py` with an immutable player snapshot, rejected source registration, unchanged chapter zero, unchanged attempt and segment, and ineffective remote commands.

The chapter scenario issued 22 input calls and returned:

```text
passed: 5
failed: []
exit: 0
```

The causes are visible at `tools/device_probe.py:101–150,200–213,269–284`.

- The probe reads `player.hud`, while `src/platform/debug_server.cpp:471–472` publishes `ui.hud`.
- It reconstructs a control order from missing track fields.
- It tries Up to reveal hidden chrome, while `src/ui/player_hud.cpp:453–459` requires Enter.
- `open_uri(uri)` never establishes that the focused row identifies the requested URI.
- Chapter success requires only continued Playing.

I also supplied `tools/tv_assert_player.py:209–264` an opening attempt followed by a failed terminal attempt with zero frames. `open_and_settle()` accepted it.

The new playable URI in `tools/device-batch.sh:16–19` therefore does not establish a successful playback gate. Installation and launch additionally lose command failure status through their `tail` pipelines at lines 53–57.

**No positive device verdict from these tools is acceptable until the negative controls fail.**

## P1 — Required before a daily-driver candidate

### P1.1 — Kodi-parity chapters remain incomplete

The checked timestamp conversion and ordinary seek integration are genuine progress.

| §2.9 requirement | Current disposition |
|---|---|
| Container names and timestamps | Present. `src/player/demuxer.cpp:332–346` |
| No invented chapters | Fails when the first real chapter starts later than zero. `demuxer.cpp:170–173` synthesizes a leading entry. |
| Clamping and deduplication | Equal starts collapse. Explicit zero-length intervals and entries clamped onto the exact end remain selectable. `src/player/chapter_navigation.cpp:34–54` |
| Current chapter name | Production does not populate `chapterName`. The HUD substitutes a timestamp even when a name exists. `src/main.cpp:956–967`, `src/ui/player_hud.cpp:112–116` |
| Next chapter and time remaining | Missing from the HUD model and update. `src/platform/application.cpp:395–405` |
| Next/previous with remote | Focusable controls exist. Dedicated remote actions are absent. |
| Named menu and timestamps | Present, with focus and allocation defects. `src/ui/chapter_menu.cpp:32–38,63–94,111–120` |
| Ordinary seek path | Correct. `src/media/player_session.cpp:372–376` |
| Honest pending navigation | Fails. `src/platform/application.cpp:190–196` treats an unknown position as zero. |
| Requested chapter evidence | Menu selection does not update `requestedChapter_` at `application.cpp:172–178`. |

The second Next during a pending seek can rewind. The first jump removes the verified position. The next command computes its target from zero.

There is also a timeline focus regression. A pending seek removes position-dependent geometry and rebuilds the HUD at `src/ui/player_hud.cpp:243–252,320–330`. The timeline can lose focus before landing, so the next Right moves focus instead of performing another seek.

`tests/qa/qa_remote.cpp:80–110` contains two practical reproductions. Promote both.

### P1.2 — Long audio tails and queue fairness remain broken

`src/player/playback_core.cpp:438–466,871–894`  
`src/player/io_handoff.cpp:103–110,132–141`

The short music-tail fixture can drain. A sufficiently long one can deadlock:

1. Video reaches its last picture.
2. Audio fills the accepted-media horizon.
3. The application audio queue fills.
4. The producer's remaining packets prevent EndOfInput from becoming visible.
5. The scheduler's audio-tail exemption requires EndOfInput.

The watchdog eventually terminates a valid movie.

Additionally, a blocked pending packet or either full lane stops both lanes, and the consumer polls video first. Make lane availability and exhausted-video evidence independent. Preserve the final sequence watermark for natural EOS.

### P1.3 — Decoder setup is insufficiently fenced after seek

`src/player/starfish_pipeline.cpp:355–364,496–525,662,885–916`

Load initializes the video setup gate. Flush clears setup failure and increments generation, but leaves the previous `videoSetup` value available. The deferred seek sequence does not replace an earlier Applied value with Pending.

Audio can consequently become eligible while the new segment is still awaiting video decode-time and segment setup.

Reset the gate before flush and make every setup decision generation-specific.

### P1.4 — Subtitle ownership and presentation remain unsafe

The worker's new lifetime contract is a worthwhile repair. Several independent problems remain.

| Failure | Evidence |
|---|---|
| Production supplies no default subtitle font path | `src/main.cpp:823–831`, `src/media/player_session.hpp:71`, `src/player/subtitle_service.cpp:54–56,356–369` |
| A failed new selection loses the previous working one | `subtitle_service.cpp:105–133,299–325` |
| Cue-count data race persists | `subtitle_service.cpp:245,300,425,472,482,575` |
| A replacement selection can arrive between checking identity and publishing backend state | `subtitle_service.cpp:328–334,388–391,398–401` |
| Read-ahead permanently discards upcoming cues before selection | `src/player/media_io_worker.cpp:401–411,519–529` |
| Seek and Off do not synchronously withdraw displayed pixels | `src/media/player_session.cpp:401–417,457–465` |
| Bitmap position is scaled but extent and pixels are not | `src/player/subtitle_compositor.cpp:346–353` |
| The first draw uses the previous texture, with serial collisions across attempts | `src/platform/surface.cpp:594–653` |
| Worker visibility is reported without a corresponding successful GL presentation | `src/player/subtitle_service.cpp:631–652`, `src/platform/playback_evidence.cpp:343–349` |

A selected ASS track can therefore have a plausible backend, clock and visible rectangle while the viewer sees no subtitle or a stale cue.

Keep libass, FFmpeg bitmap decoding and the single compositor. Fix the contracts before adding more formatting features.

### P1.5 — Resume and source recovery require another pass

- Unknown-duration replay remains watched because clearing the watched flag requires a positive duration. `src/media/library_store.cpp:207–210,240–247`.
- The periodic checkpoint condition at `src/main.cpp:749–755` measures forward position delta. After a large backward seek, valid playback may continue for a long time without a periodic checkpoint.
- State-worker failures are printed at `src/main.cpp:694–700`. Resume decisions cannot distinguish a pending load, failed load, uncertain store and genuinely absent checkpoint.
- Expired HTTP sources remain syntactically available at `src/media/source_resolver.cpp:99–104`. The remote recovery actions at `src/ui/sources_screen.cpp:243–255` are only offered for unavailable rows. A viewer can repeatedly open a dead signed link without reaching a useful renew, edit or remove action.

### P1.6 — Ether remains deliberately quarantined and disconnected

The quarantine at `src/ether/playback.cpp:366–382` is correct. Keep it.

`docs/ether/api.md:286–306,337–358,467–488` describes source offers, session streams and declared original delivery. The current evidence cannot establish an immutable release binding.

The actual client also has unresolved defects:

- **F012:** `src/ether/http_client.cpp:160–165` attaches a body only for POST. DELETE loses the required installation and stop IDs constructed at `src/ether/playback.cpp:101–110`.
- **F018:** `src/ether/contract.cpp:535–551` ignores the accepted sample of a stopped response, although the contract permits one at `docs/ether/api.md:398–413`.
- `src/ether/playback.cpp:120–127` confirms cleanup without checking that the returned stop ID matches the request.
- Start returns Expired for HTTP 401 at `src/ether/playback.cpp:205–212`, while the resolver retains a const session. The shared authenticated state can survive that refusal.
- The production executable lacks the Ether implementation, client identity, authenticated range transport and catalog route.

The exact-release guarantee is a cross-project dependency. Until Ether provides it, display the affected release as unavailable with the reason. Do not convert an offer ID into a claimed immutable release ID.

### P1.7 — Media inventory and fidelity qualification

`src/player/demuxer.cpp:352–356` classifies attached artwork as video. `src/player/playback_core.cpp:59–68` rejects a second video stream. An ordinary MP4 containing cover art can therefore fail playback.

For HDR/DV:

- The new evidence separation is correct in direction. Keep `encodedMetadataRetained` and panel mode unknown at `src/platform/playback_evidence.cpp:252–262` until measured.
- `declarationSubmitted` currently means the adapter has a pending declaration, including cases before the firmware call. `playback_evidence.cpp:101–106` and `tests/unit/test_playback_evidence.cpp:310–322` encode that meaning. Distinguish declaration attached to Load from actual ABI submission using the adapter's call evidence.
- The production route preserves declared dimensions, frame rate and Dolby profile at `src/player/playback_core.cpp:344–357`. I found no new production downgrade in this range.
- P7 enhancement-layer processing, dynamic-metadata preservation through conversion, actual panel mode and receiver passthrough remain unqualified.

Do not turn those unknowns into compatibility claims.

## P2 — Maintenance and product-scope debt

- Remove local paths from production Add Source at `src/ui/add_source_screen.cpp:13–35`. Retain local fixture support exclusively for QA.
- Stop classifying SMB, DLNA, NFS and FTP as Ether at `src/media/source_resolver.cpp:67–70`.
- Replace the temporary display redactor at `src/ui/sources_screen.cpp:31–50` with the shared safe display representation.
- Correct the remaining instantaneous accounting claim at `src/player/media_io_worker.cpp:515–518`. Separate atomic samples at lines 888–904 do not form a coherent ledger.
- Consolidate the redundant pending-state translation at `src/platform/debug_server.cpp:298–305`.
- Remove the M2 demonstration shell from normal navigation.
- Reconcile the evidence ledger and adversarial inventory against the exact integrated source tree.

# 4. ARCHITECTURE AND DIRECTION

**Keep the decomposition. Stop multiplying implementations of the same responsibility.**

The Ether-originals-plus-links scope substantially simplifies the architecture.

```text
Ether catalog / exact release       Saved HTTP(S) link
             │                              │
             └──── verified playback request ┘
                              │
                         Application
                              │
                        PlayerSession
                              │
                ┌──────── PlaybackCore ────────┐
                │                              │
          MediaIoWorker                  PipelineAdapter
       FFmpeg + RangeAvio             Starfish BUFFERSTREAM
                │                              │
         SubtitleService              observed presentation
                │                              │
                └───────── Surface / HUD ───────┘

        StateWorker owns durable mutations and recovery
```

### Decisions

| Area | Ruling |
|---|---|
| `Application` | Own navigation, remote intents, pending decisions and presentation of outcomes. |
| `PlayerSession` | Own one attempt, immutable inventory, selected tracks and terminal accounting. |
| `PlaybackCore` | Own scheduling, seek transactions, route changes and interpretation of pipeline evidence. |
| `MediaIoWorker` | Own demux, ranges, conversion and attempt-specific cancellation. |
| `StateWorker` | Become the exclusive production persistence writer. |
| `Surface` | Own GLES resources, composition ordering and presentation evidence. |
| Ether | Supply catalog metadata, exact-release authorization and session management to the existing playback path. |

### Delete or consolidate

**1. Extract the production binding from `main.cpp` immediately.**

`src/main.cpp:681–972,1335–1384` implements one binding. `tests/unit/test_application_e2e.cpp:177–211,382–556` implements another substantial copy. The latter is already different in resume observation and teardown reporting.

Extract a platform-neutral production controller used by both the installed application and rehearsal. Inject the clock, media producer, pipeline factory, store and overlay sink.

**2. Retire the parallel playback harness.**

`src/main.cpp:1411–2209` still carries an independent scheduling, seek, audio-switching, subtitle and EOS implementation. It also retains explicit transcoding and DV stripping experiments at lines 1630–1636 and 1682–1690.

These are QA-specific paths today. Remove them from the shipping executable after the necessary diagnostics are available through the production core. Retain any genuinely useful destructive comparison experiments in a separate laboratory target.

**3. Eliminate redundant identity decisions.**

Scheme normalization now exists in the source resolver, application binding, media worker and demuxer. Query identity is independently reconstructed in RangeAvio, and display redaction is independently implemented in Sources.

One parsed playback locator should supply the approved transport, safe display identity and credential classification. Representation continuity remains the transport's responsibility.

**4. Eliminate duplicate transport observations.**

`src/main.cpp:923–931,1367–1371` reconstructs a resume baseline independently from `src/player/playback_core.cpp:1160–1178`. Those observations can disagree across an inline callback. Publish the core's transaction evidence directly.

**5. Unify production and QA build ownership.**

The opt-in QA target duplicates a partial application source list at `CMakeLists.txt:210–243`. Tests compensate by including implementation files directly. The latest committed set still lacks several required implementation objects.

Use shared production libraries or object targets. The installed player, rehearsal, unit tests and adversarial tests should link the same relevant implementations.

There is no justification for a protocol framework, a second browser model, a separate Ether player, software video decoding, an independent subtitle clock or another rendering engine.

# 5. PERFORMANCE — TWO-CORE ARM TV

**The current implementation fails §2.10 by inspection. Actual device frame-time performance remains unknown.**

The previous review measured 14 allocations in a warmed HUD frame and 276 allocations in an application step, including snapshot publication, at `docs/superpowers/audits/2026-12-14-astra-periodic-review-02.md:287–288`. Those are historical host measurements. This range has added more work to the same paths.

## 5.1 Concrete costs

| Path | Risk |
|---|---|
| Frame pacing | `src/main.cpp:289,1330` supplies a 16 ms timeout to `Surface::dispatchEvents()`. `src/platform/surface.cpp:711–717` polls with that timeout. Production does not consume the core's scheduler wake deadline. |
| Timing evidence | `src/main.cpp:1401–1409` records loop time before screenshot service and presentation. A slow swap escapes the measurement. |
| Per-frame JSON | `src/main.cpp:761–774,1362–1373` serializes playback evidence every live frame. Subtitle evidence is serialized and parsed again at `src/platform/playback_evidence.cpp:343–349`. |
| Snapshot copying | `src/platform/application.cpp:409–415` reconstructs the underlying shell snapshot even during playback. `src/media/player_session.cpp:55–65` repeatedly copies candidate information. |
| Overlay allocation | `src/platform/application.cpp:66–106` creates a fresh frame and assigns rectangle and glyph vectors on every call. |
| Focus movement | `src/ui/sources_screen.cpp:220–240` and `src/ui/chapter_menu.cpp:105–119` rebuild element trees during navigation. |
| Feed | `src/player/starfish_pipeline.cpp:383–386` constructs JSON, enters the ABI and now parses a JSON DOM for each structured response. |
| Text | `src/platform/gles_text.cpp:67–89` uploads the entire glyph sheet whenever its revision changes. |
| Subtitles | `src/player/subtitle_compositor.cpp:306–336,378`, `subtitle_service.cpp:207–211`, `src/platform/surface.cpp:594–625` allocate, compose and copy potentially large RGBA buffers. |
| Network | `src/player/range_avio.cpp:29,309,346–347` uses a 256 KiB range window and creates and destroys a curl easy handle per transfer. Connection reuse and sustained high-bitrate throughput need measurement. |

The frame thread also performs source persistence, including filesystem synchronization, and blocking teardown. Either can dominate all paint optimizations.

## 5.2 Memory and queue budgets

These are configuration limits and arithmetic, not measured resident-memory figures.

- `src/player/packet_queue.hpp:33–36` permits 256 packets and 16 MiB per queue.
- The core has independent video and audio queues at `src/player/playback_core.hpp:144–146`.
- The producer handoff has another shared 16 MiB budget at `src/player/io_handoff.hpp:40–42`.
- That permits **48 MiB of configured queued packet capacity** before pending packets, FFmpeg, conversion buffers, pipeline retention, subtitles, artwork or the rest of the application.
- `src/player/subtitle_compositor.hpp:62–64` permits 256 retained bitmap cues. A count limit alone is insufficient. A single full-HD RGBA image requires approximately 7.9 MiB. A 4K image requires approximately 31.6 MiB.
- The producer subtitle limit at `src/player/media_io_worker.hpp:58–61` constrains compressed input. It does not constrain decoded image history.

Introduce aggregate byte ceilings for compressed packets, decoded subtitle surfaces, retained bitmap history, attachments and artwork. Expire obsolete subtitle surfaces by presentation time. Reject an unsupported resource explicitly when its safe budget cannot be honored.

The scheduler's 16-attempt, 2 ms work limit at `src/player/packet_queue.hpp:89–96` remains useful. It cannot interrupt a single blocking Feed call.

## 5.3 Visual acceptance

FreeType is correctly selected at `src/main.cpp:208–213`. Keep it.

The UI still falls short of the owner's Apple Silo reference:

- `src/ui/theme.hpp:15–46` is a partial token collection. Production sets the text engine to one body size.
- Screen geometry remains embedded at `src/ui/sources_screen.cpp:103–105`, `src/ui/add_source_screen.cpp:124–125`, `src/ui/chapter_menu.cpp:63`, `src/ui/track_menu.cpp:208` and `src/ui/player_hud.cpp:20–36`.
- `src/main.cpp:1395` supplies the old demonstration clear color.
- `src/ui/shell_paint.cpp:221–253` accumulates rectangles and glyphs separately. `src/platform/surface.cpp:504–516` paints all the glyphs after the rectangles. Underlying HUD text can bleed through an opaque modal.
- A chapter menu copies the entire chapter list on opening at `src/ui/chapter_menu.cpp:32–33`.

**Every subsequent UI packet must satisfy the same acceptance contract:** shared theme data, a real type hierarchy, safe margins, one visibly lifted focus, approximately 120 ms focus motion, 150 ms hero settle where applicable, overlay transitions within 200 ms, transform/opacity animation, and no layout reconstruction during animation.

## 5.4 Measurements required next

Instrument and publish the following from the actual installed executable.

| Metric | Acceptance |
|---|---|
| Full frame including presentation | 1080p60, ≤16.6 ms budget. Publish p50/p95/p99/max and every overrun. |
| Warm focus and paint | Zero heap allocations and zero glyph rasterizations. |
| Remote responsiveness | Event-to-present latency, repeated-key behavior, dropped input and missed presentations. |
| Rendering | Quad counts, atlas misses and evictions, dirty upload bytes, subtitle upload bytes, artwork uploads per frame. |
| Playback | Per-lane queue bytes, accepted timestamp lead, starvation intervals, Feed duration, BufferFull duration and observed presentation advancement. |
| Resource ownership | Back-to-responsive-screen, cancel-to-close, unload duration and unreclaimed registrations. |
| Memory | RSS peak and plateau over a feature-length session, repeated opens, large subtitles and artwork churn. |

Artwork must decode off-thread, use a byte-bounded cache and have a fixed per-frame upload allowance. Establish that allowance experimentally on the TV before expanding Home.

# 6. TEST STRATEGY

## 6.1 What the existing suite still lets through

The primary problem is separation between component tests and the application that ships.

- The HUD can pass track-menu tests without production supplying a single row.
- A subtitle service can compose a valid frame while GLES draws stale pixels.
- The core can require a fresh PLAYING callback while the UI announces successful resume immediately.
- A test can prove checkpoint behavior against a copied binding while the installed application's binding behaves differently.
- The test inventory checker proves CMake registration. It cannot establish that the shipping target contains Ether or that a particular qualified configuration actually ran.

The inventory checker itself states this limitation at `tools/check_test_inventory.py:9–15`.

## 6.2 Adversarial QA disposition

The separate QA effort is valuable. The loopback HTTP tests, scripted pipelines, real media fixtures and remote-input reproductions are practical.

The current committed target is structurally incomplete. `tests/qa/qa_remote.cpp:12–13`, `qa_reopen.cpp:13–14` and `qa_session_support.cpp:4–6` include implementation files directly. `CMakeLists.txt:213–243` omits `ShellRuntime`, `TrackMenu`, `ResumePrompt` and other required objects. I would expect unresolved linkage from this checkout until the target is repaired. I have not claimed a fresh linker run.

| QA category | Decision |
|---|---|
| F001–F004, F006–F011, F013–F015 | Retain and promote the confirmed behavioral regressions into the normal gate. Preserve the repaired cases. |
| F005 HTTP 401 | Keep the Home case and extend it to playback start, progress and stop. |
| F012 and F018 Ether stop | Promote immediately. Real HTTP body verification and accepted-sample parsing are inexpensive and decisive. |
| F016 MP4 artwork | Promote immediately using the real demux fixture. |
| F017 replay of unknown duration | Promote immediately. |
| `qa_remote.cpp` | Promote both timeline and repeated-chapter cases. |
| Additional uncommitted adversarial cases | Recover as individually reviewed, reproducible tests against an identified commit. |
| `qa_smoke.cpp` | Keep as wiring evidence only. |

Do not treat every QA failure as a product requirement. For example, an unplayable chapter at the exact end should be removed or disabled visibly according to the agreed normalization rule. The test should assert that the viewer cannot jump beyond playable media.

## 6.3 Specific tests to add

| Test name | Required failure or observation |
|---|---|
| `Range_FirstHttpsRedirectCannotDowngrade` | An initial downgrade receives no authorized HTTP request. |
| `Range_OpaqueTokenCannotChangeRepresentation` | Equal-length token-selected A/B resources cannot be spliced. |
| `Range_ReorderedDuplicateSelectorIsNotEquivalent` | Query normalization cannot change server selection. |
| `Range_StrongETagCannotBindUnrelatedPaths` | Matching opaque validators on different resources do not authorize substitution. |
| `Sources_NormalizedDuplicateSurvivesRestart` | Mixed-case duplicate is rejected without damaging the existing store. |
| `Sources_AddSecondRowFocusesExactNewIdentity` | Enter after adding B opens B on both host and ARM. |
| `Feed_EscapedDuplicateReturnValueRejected` | Contradictory decoded keys never retire a packet. |
| `Seek_DeferredSetupBlocksAudioInNewGeneration` | Previous Applied setup cannot authorize new audio. |
| `Playback_LongAudioTailExceedsBothQueues` | All original audio drains and the exact EOS settles. |
| `Resume_ExplicitFrenchTrackSurvivesContinueOpen` | One open, chosen index retained through prepare. |
| `AudioSelection_SecondRequestCannotRewritePendingResult` | Separate outcomes for the two requests. |
| `AudioSelection_MissingTimestampCannotProveReprime` | Missing timing remains unknown. |
| `AudioSelection_AsyncSeekFailureRestoresOriginal` | The original working stream is proven restored or failure is explicit. |
| `Worker_LateCancelAndCloseCannotClearSuccessor` | B continues reading and retains its cues. |
| `Application_BackDuringBlockedCloseKeepsPainting` | Cleanup remains pending while the remote and frames continue. |
| `Application_EnterBackWhileAwaitingPlaneCannotReopen` | A queued retry cannot survive cancellation. |
| `Application_FailedUnloadSurvivesReturnToSources` | Exactly one unload and the actual failure remain visible. |
| `Commands_SessionOnlyAndRefusedAreNeverApplied` | Verify physical and HTTP paths through the production serializer. |
| `Store_PostRenameFailureBlocksStaleMutation` | Uncertain durability prevents overwrite until reconciliation. |
| `Chapters_InvalidIntervalsAndClampedEndAreNotPlayable` | No invented entry, duplicate target or zero-length destination. |
| `Chapters_NextNextPreviousUsesObservedLandings` | 60 → 120 → 60 seconds, correct indices and chapter evidence. |
| `Hud_TimelineFocusSurvivesUnknownPosition` | Right remains a seek after landing. |
| `Subtitle_FailedInstallRetainsPreviousSelection` | Worker failure cannot become a successful selection. |
| `Subtitle_SelectDuringReadAheadKeepsUpcomingCue` | The first relevant cue survives demux read-ahead. |
| `Subtitle_MesaFirstDrawAndAttemptSerialReuse` | Read back actual pixels on first draw, replacement, Off and reopen. |
| `Subtitle_BitmapScalePreservesFinalWord` | Position, extent and pixel samples scale together. |
| `Ether_StopBodyAndMatchingAckRoundTrip` | Only matching stop evidence confirms cleanup. |
| `DeviceProbe_FrozenPlayerFailsEveryScenario` | An unchanging snapshot must produce a failing exit. |
| `DeviceProbe_FailedFixtureCannotPassPositiveBatch` | Failure-only acceptance is restricted to explicit negative scenarios. |
| `Ui_WarmedFocusAndPaintAllocateZero` | Allocation counter covers the full production paint and focus path. |

Run ownership tests under ThreadSanitizer where supported, and codec, parsing, lifetime and arithmetic tests under ASan/UBSan. Use Mesa for actual GL composition tests. Synthetic rectangle assertions cannot establish successful texture rendering.

## 6.4 Installed-device gate

Freeze one IPK and verify its running build identity before testing. Preserve complete output on every failure.

The first batch must establish:

1. `spike-clear.mkv` reaches verified presentation, proven natural EOS and successful cleanup.
2. `chapter-fixture.mkv` produces advancing presentation and a transparent HUD.
3. Pause → seek while paused → resume produces a fresh PLAYING callback and a verified new-segment landing.
4. Chapter Next → Next → Previous lands at 60 → 120 → 60 seconds with matching observed chapter indices.
5. Back restores source focus. Reopening offers the committed checkpoint. Resume and Start over land at their respective positions.
6. `spike-subs.mkv` shows the authored ASS placement and clearing through actual screenshot evidence.
7. `long-mixed.mkv` exercises two audio choices, SubRip, chapter navigation and subtitle invalidation.
8. Both the short audio tail and a new tail longer than the queue capacity finish naturally.

Stop the batch on the first foundational failure. Do not spend the remaining device window collecting unrelated format results against a broken controller.

# 7. NEXT WAVES

I am retaining the previous Wave 12–14 numbering. Wave 12 has partially landed and remains open.

## Wave 12 — Restore trustworthy playback, state and qualification

| Packet | Exclusive file ownership | Acceptance criteria |
|---|---|---|
| **N12** | `src/player/range_avio.*`, `src/media/{source_resolver,redact,media_source}.*` | Enforce transport policy on every hop. Preserve opaque selectors. Separate weak and verified identity. No locator secrets in diagnostic representations. |
| **A12** | `src/player/{pipeline_adapter,starfish_pipeline,load_payload}.*` | Decoded-key-exact Feed validation, generation-local setup gate, timestamp provenance, explicit HDR submission and acceptance evidence. |
| **C12** | `src/player/{playback_core,packet_queue}.*` | Immutable audio transactions, recovery from asynchronous failure, invalid timestamps cannot prove a switch, fair queues, long-tail EOS. Retain the successful pre-Load declaration and queue fence. |
| **WK12** | `src/player/{media_io_worker,io_handoff,demuxer}.*` | Replacement seek interrupts obsolete I/O, reclamation is attempt-owned, coherent accounting, attached-picture exclusion. |
| **W12** | `src/media/{state_worker,json_store,sources_model,library_store}.*` | One writer, normalized source uniqueness, explicit uncertainty, honest session-only state, replay recovery and safe checkpoint cadence. |
| **Q12** | `src/main.cpp`, `src/platform/{application,shell_runtime,headless_shell,debug_server,playback_evidence}.*`, `src/media/player_session.*` | Extract the shared production binding. Preserve chosen audio through resume. Nonblocking stop. Exact command outcomes. Correct source focus and cancellation. Retain terminal evidence. |
| **ET12** | `src/ether/{http_client,contract,session,playback}.*` | DELETE body, matching stop ID, accepted final sample, shared authentication expiry. Preserve exact-release quarantine. |
| **G12** | `CMakeLists.txt`, `tests/qa/`, `tools/{device_probe.py,tv_assert_player.py,device-batch.sh,qa-run.sh}` | Shared production linkage. Reproducible QA inventory. Frozen-player and failed-fixture negative controls fail. Install status and running build identity are verified. |

**Wave gate:** Fresh qualified host build and ARM cross-build, registered unit and QA inventories, all confirmed P0 regressions promoted and passing, ownership sanitizer coverage, one trustworthy installed transport batch, and ledger reconciliation against the integrated commit.

**Must not build:** Home rails, artwork fetching, new protocols, automatic fallback routes, further HDR expansion, viewer-facing live switching before transaction safety is established, or another test-only playback implementation.

## Wave 13 — Complete the standalone remote viewing experience

| Packet | Exclusive file ownership | Acceptance criteria |
|---|---|---|
| **CH13** | `src/player/{chapter_navigation,demuxer}.*`, `src/ui/chapter_menu.*` | One normalized immutable chapter inventory. Correct missing names, unknown duration, invalid intervals, duplicate starts, end clamps and empty files. Menu shows names and timestamps. |
| **T13** | `src/ui/{player_hud,track_menu,resume_prompt}.*`, `src/platform/remote_input.*` | Current and next chapter names, countdown, dedicated navigation, stable timeline focus, complete language/codec/layout/forced/hearing-impaired rows, one active modal focus. |
| **Q13** | Shared production binding, `src/platform/application.*`, `src/media/player_session.*`, `src/main.cpp` | Explicit pre-start audio decisions, ordinary chapter seeks, accepted audio/subtitle selections, refusal and rollback, persisted proven choices, remote-only source recovery and resume. |
| **S13** | `src/player/{subtitle_service,subtitle_decoder,subtitle_compositor,subtitle_sidecar}.*`, subtitle handoff in `media_io_worker.*` | Worker-owned rendering and publication, safe cue history, correct ASS/SSA/SRT/bitmap rendering, forced-only behavior, pause/seek invalidation, bounded memory and same-source external subtitle support where available. |
| **Y13** | `src/ui/{theme,text_engine,glyph_atlas,shell_paint,sources_screen,add_source_screen}.*`, `src/platform/{surface,gles_text,gles_shell}.*` | Data-driven theme, production FreeType, proper typography and ellipsis, ordered modal composition, upload before draw, attempt-aware clearing, transform-only focus motion, zero warmed focus/paint allocations. |
| **D13** | Device scenarios, fixture generation, application rehearsal and GLES goldens | Physical-remote workflow proves exact source, focus, command outcome, chapter landings, subtitle pixels, resume and clean return. Frame measurements cover every delivered UI packet. |

**Wave gate:** Using only the physical remote, a viewer can add a plain HTTP(S) link, select a required original track, watch, seek, navigate chapters, change subtitles, pause, stop, reopen and resume. The same flow must handle unsupported media, expired credentials and teardown failure honestly. All screens must satisfy §2.10.

**Must not build:** A separate chapter seek mechanism, synthetic chapters, guessed remote keycodes, silent subtitle simplification, alternative audio substitution, hardcoded screen styling, or a new bitmap-font interface.

## Wave 14 — Integrate proven Ether originals and qualify the product

| Packet | Exclusive file ownership | Acceptance criteria |
|---|---|---|
| **E14** | `src/ether/*`, `docs/ether/api.md`, Ether integration tests | Server-backed immutable release binding, original progressive delivery, authenticated ranges, exact selected audio mapping, safe credential renewal, cancellation, progress and idempotent cleanup. Unverified releases remain unavailable. |
| **B14** | `src/ui/{home_screen,ether_settings_screen}.*`, detail, search and version-picker screens, application navigation | Real catalog and saved links, Continue Watching, Recently Added, exact versions, observed metadata, remote search, chapter detail, predictable Back and restored rail focus. |
| **P14** | Frame loop, GLES resource management, artwork cache and performance telemetry | Full-frame measurement including swap, bounded image decoding and upload, pinned atlas resources, no steady-state allocation, measured sustained 1080p60 responsiveness and stable memory. |
| **V14** | Build qualification, packaging, media matrix, installed-device automation and evidence bundles | Fresh host and ARM builds, sanitizer and Mesa gates, installed IPK identity, SDR/HDR10/HLG/DV and supported lossless-audio qualification, feature-length playback and repeated lifecycle tests. |
| **R14** | Legacy spike entry points, redundant bindings, build targets and release ledger | Retire redundant production implementations after equivalent diagnostics exist. Publish supported, refused and unverified capabilities against exact artifacts and firmware observations. |

**Wave gate:** The installed application establishes that the chosen original is the resource consumed, preserves the supported encoded fidelity, reports unsupported combinations explicitly, and meets the measured visual and performance requirements. Ether release qualification remains conditional on the server contract.

**Must not build:** Transcoding, quality ladders, automatic replacement releases, protocol fallback, SMB/USB/DLNA/NFS/WebDAV, fabricated catalog fields, a separate Ether playback engine or speculative server integrations.

Across all three waves, assign one writer per shared file, serialize integration, and preserve complete evidence at the integrated HEAD. A component's isolated green build does not close its production packet.

# 8. THE SINGLE HIGHEST RISK

**The project can still certify a successful viewing experience that the viewer never received.** A credential-bearing locator can select different bytes without changing its computed identity, an explicit audio choice can disappear during resume, a subtitle can be reported visible while stale pixels are drawn, and a chapter test can return 5/5 while every remote command is ineffective. The last case is now independently reproduced against the committed runner. Until the production executable and its qualification tools establish one continuous chain connecting the requested resource, selected tracks, admitted metadata, submitted packets, observed presentation, visible UI and terminal outcome for the same attempt, further feature integration will increase the number of convincing but unreliable success reports. I will not sign off the merge.
