# Architecture review — DO NOT MERGE

**M3 remains incomplete and device qualification is blocked.** Continue development on the integration branch. Hold the release merge, the ET/EA integration, and production Ether playback.

The project has made substantial progress on individual components. The central remaining problem is that production playback still bypasses several of those components. The progress ledger consequently describes stronger guarantees than the executable provides.

The owner's Ether/HTTP-only decision simplifies the roadmap considerably. I would remove general-purpose library acquisition from the critical path immediately.

## Review evidence

I reviewed all 41 commits in `aab8d68..5c5a1bf`, covering 92 changed files, against the earlier guidance, fleet contracts, recovery audits, revised direction, roadmap and progress ledger.

I also inspected the actual Ether frontend and session broker at `5298abf`, including the existing uncommitted changes to its authentication and playback handlers.

| Validation | Result |
|---|---|
| Qualified host build | PASS |
| Existing CTest targets | 3/3 passed |
| Existing doctest cases | 290 passed, one skipped |
| Additional adversarial diagnostic cases | **12 failed, 22 failed assertions** |
| TV runner self-test | PASS, nine outcomes |
| Combined ET and EA public headers | **Compilation failed** |
| Current device qualification | Unverified |
| Cross-build, sanitizers and Mesa rerun by me | Unverified |

The skipped test is the missing PGS fixture. I did not run a real TV, live Ether service or TorBox account during this review.

I preserved the complete diagnostic output and patches.

- [Review evidence bundle](/tmp/astra-review.adJkqI/review-evidence.tar.gz)
- [Additional regression tests](/tmp/astra-review.adJkqI/review.patch)
- [Complete failing test output](/tmp/astra-review.adJkqI/extended.log)
- [ET/EA integration compiler errors](/tmp/astra-review.adJkqI/evidence/ether-join.log)

The diagnostic patch applies cleanly to the reviewed commit. It was executed in an isolated checkout. The repository under review remains unchanged.

---

# 1. Verdict by area

| Area | Correctness | Honesty | Fidelity | Threading | Tests |
|---|---|---|---|---|---|
| PlaybackCore + PlayerSession | **Fail** | **Fail** | **Fail** | **Fail** | Partial |
| Platform commands + debug | **Fail** | **Fail** | Partial | **Fail** | Partial |
| Storage | Partial | **Fail** | **Fail** | **Fail** | Partial |
| Player I/O | **Fail** | Partial | **Fail** | **Fail** | Partial |
| UI | Incomplete | Partial | Incomplete | Partial | Partial |
| Ether contract | **Fail** | **Fail** | **Fail** | Pending | Partial |

These verdicts evaluate the complete production path. There are individually useful changes in every area.

## 1.1 PlaybackCore and PlayerSession

### What genuinely improved

- One monotonic nanosecond clock.
- Separate first-frame and no-progress deadlines.
- Paused-time suspension of the seek budget.
- Exact EOS request and generation matching.
- Post-conversion packet capacity checks.
- Default preservation of HDR10+ SEI and DV NALs.
- Explicit audio-choice disposition.
- A single application teardown transition.

Keep these changes.

### P0 — The new audio route builder is bypassed

`src/player/playback_core.cpp:21–46,147–189`  
`src/player/load_payload.cpp:128–167`

Packet L implemented the right API. PlaybackCore continues to use `pipelineCodecName()`, `makeAudioRoute()` and codec-name-only ranking.

I reproduced all three failures below through the actual route planner.

| Input | Observed selection |
|---|---|
| DTS:X programme plus EAC3 commentary | Commentary |
| DTS profile 61 | `DTS` |
| Audio with zero reported channels | Playable |

The demuxer now exposes role, disposition and profile information. Production selection ignores it.

**Required change:** candidates, automatic selection, explicit selection and switching must all consume `buildNativeAudioRoute()` and the same profile-aware ranking policy. Establish programme eligibility before ranking fidelity. An unsupported preferred programme requires explicit choice.

A commentary track must never silently become the programme.

### P0 — Playing can be reported before Play acceptance

`src/player/playback_core.cpp:467–493`  
`src/player/pipeline_adapter.cpp:119–132,157–167,195–212`

The core still accepts:

```cpp
if (st.loaded && st.playingObserved)
```

I injected a loaded pipeline with a playing callback and no accepted Play. The core entered Playing and attempted Feed.

The real Starfish adapter has an additional Feed guard at `starfish_pipeline.cpp:287–290`. Therefore this test demonstrates a controller defect. It does not establish that the real firmware received a premature Feed.

Require current-attempt evidence of successful Play submission, relevant transport observation and absence of startup failure. Give Load and Starting independent deadlines.

Also prevent duplicate `LOADCOMPLETED` callbacks from issuing a second Play while the first call is outstanding.

### P0 — A seek to 15 seconds can land at zero

`src/player/playback_core.cpp:221–228,436–464,591–629`

The landing condition checks for a newer frame count and the existence of a presentation PTS. It never evaluates the distance from the requested target.

My diagnostic sought to 15 seconds, supplied a newer frame at PTS zero, and observed `hasLanding == true`.

There are additional problems:

- The landing baseline is established before the demux seek and flush.
- A successful segment setup is not required.
- The previous presentation remains eligible for checkpointing.
- The core refuses seeks during Draining.
- Landing evidence is processed while paused.

At `starfish_pipeline.cpp:292–315`, Feed can proceed after attempting setup without requiring a successful setup result.

Use a new segment generation, invalidate checkpoint eligibility, establish the flush/setup fence, and require a target-relative observation within a documented tolerance. Keep requested position, last observed position and qualified landing separate.

### P0 — Frozen media time can still defeat the watchdog

`src/player/playback_core.cpp:439–455,501–513`

I supplied 20 seconds of increasing frame callback counts with an unchanged PTS. The core remained Playing.

The existing change correctly fixes sticky `hasPresentationPts`. A frame callback alone still resets the entire progress deadline.

Track callback activity and presentation advancement separately. When valid media time is available, sustained frozen or regressing presentation requires an explicit diagnosis. Handle legitimate startup, pause, discontinuity and end-of-stream exceptions by phase.

### P0 — Decoder failure can become natural completion

`src/player/playback_core.cpp:515–530`  
`src/media/player_session.cpp:151–166`  
`src/main.cpp:666–692,1129–1136`

I reached Draining with matching EOS evidence, injected a decoder error, and observed `CoreState::Done`.

The Draining and Paused branches bypass pipeline error processing. The application subsequently interprets Stopped as natural completion and can mark the item watched after successful unload.

The improved unload ordering does not protect against a falsely classified natural end.

Make failure precedence global. Retain the playback outcome, cleanup outcome and their respective errors independently through teardown.

### P0 — HDR signalling failure is non-terminal

`src/player/playback_core.cpp:115–135,279–289`  
`src/player/starfish_pipeline.cpp:537–552,656–676`  
`src/player/demuxer.cpp:145–147,190–191,359–363`

The core ignores the result of `setHdrInfo()`. A deferred failure can update `lastError` without making the route fail.

Additional concerns:

- Load may deliver inline callbacks before HDR information is registered.
- A malformed DOVI side-data record can become indistinguishable from absent metadata.
- `elPresent` is used as `dolbyDualTrack`, although an enhancement layer can reside in a single elementary stream.
- Profile classification alone does not establish output-chain qualification.

The previous device evidence in `progress.md:276–285,358–366` establishes useful historical decoding results. It does not qualify the current metadata-preserving production path or establish that a panel displayed HDR10+ or DV.

**Keep four independent evidence levels:** metadata preserved, signalling accepted, decoding observed, output mode independently confirmed.

### P1 — PlayerSession still collapses distinct lifecycle states

`src/media/player_session.cpp:24–46,53–107,113–166`

- Loading becomes Ready.
- Draining becomes Playing.
- A refused `play()` can return success outside Paused.
- A failed session can become Stopped during cleanup.
- `openWithAudio()` resets the previous snapshot without rejecting a second open.
- Choosing audio currently requires another open.
- Cleanup success is inferred from an error string.

The fleet's Contract B remains the right design. Implement it directly in PlayerSession.

## 1.2 Platform commands, debug and rendering

### P0 — There is still no single production command path

`src/main.cpp:991–1006,1107–1123`  
`src/platform/headless_shell.cpp:17–25`  
`src/platform/debug_server.cpp:213–236`

The server supports an ID-bearing input handler. Both production and headless applications register the legacy boolean handler.

The production `/input` response therefore still uses the legacy response when routed through this registration.

Player keys bypass the FIFO through atomic pause and stop flags. Multiple Enter presses can coalesce. Several other keys report acceptance without performing a player operation.

The test at `tests/unit/test_debug_commands.cpp:44` exercises a different registration from production.

Use one admission function for remote, keyboard, QA and debug input. Carry command ID, route generation, session attempt and eventual completion through that function.

### P0 — Back can leave a pending open alive

`src/platform/shell_runtime.cpp:173–189`  
`src/main.cpp:1060–1089,1168`

I reproduced Enter followed by Back in a single `step()`. `takePendingOpen()` still returned the selected source.

There is another pending-open representation in `main.cpp`. It can survive while the exported window is unavailable.

The order of work further compounds this because pending opens are consumed before the next command batch is applied.

Back must invalidate the pending route and attempt before any subsequent window-ready, probe-ready or Load action.

### P0 — `/state` still manufactures observations

`src/main.cpp:683,702–712,1089–1095,1139–1166`

The application announces Playing immediately after `open()` succeeds, publishes shell elements under a player route, and emits:

```cpp
{"audioPassthrough", !route.audio.softwareOutput}
```

That can report passthrough for a source with no attached audio. It also cannot prove what the receiver actually received.

Terminal evidence is replaced with `{}` after teardown.

Packet EV needs to publish the complete session snapshot, actual pipeline evidence, nullable observations and retained terminal record. A QA poll after natural end must still be able to establish what happened.

### P1 — QA isolation and rendering

The trusted gate and capture-without-redraw changes are valuable.

Remaining issues include:

- `qa_launch.cpp:62–75,106–135` checks the gate more carefully than the staged files it subsequently trusts.
- `main.cpp:202–215` still permits a broadly accessible QA staging directory.
- `surface.cpp:306–322` retains a `/tmp/silo.keymask` input influence that needs explicit QA isolation.
- The Mesa playback rendering gate is optional at `CMakeLists.txt:162–181`.

I would accept V1 as a useful implementation pending actual composition evidence. Run Mesa and capture the deployed surface while actual video is playing.

## 1.3 Storage and identity

### P0 — Production still uses staging storage and raw URIs

`src/main.cpp:611,637–657,1063,1083–1095`  
`src/media/sources_model.cpp:107`  
`src/media/redact.cpp:23–40,45–74`

The improved state-directory implementation is disconnected from production.

The library store is still built from `spikeDir`. The URI remains the library identity and persisted source. The raw URI is also placed into source status and stdout.

This is especially serious for TorBox. Signed credentials can appear in the path itself. Query-value redaction is insufficient.

The revised identity policy should be:

| Source | Durable identity | Renewable locator |
|---|---|---|
| Ether | Installation, account, profile, content and concrete release identity | Current authenticated session |
| Direct HTTP | Opaque local source ID plus verified resource identity when available | Separately protected current URL |
| QA fixture | Immutable fixture hash | QA-only location |

Unknown HTTP identity must remain unknown. Do not automatically resume a different resource just because the user reused a URL.

Persist a signed locator only through an explicitly protected persistence mechanism. Otherwise disclose that the source is session-only.

### P0 — A failed save can report Applied

`src/platform/shell_runtime.cpp:52–88,192–199`

I added a source against a nonexistent parent directory. The operation completed as Applied.

The model changed in memory and its save failure was ignored.

The same applies to removal. A restart can consequently restore an item that the UI reported as removed.

Implement Contract C, including explicit durable, uncertain, session-only and failed outcomes. State mutations need ordering and a visible result.

### P1 — The atomic writer can create its own corrupt store

`src/media/json_store.cpp:16,108–112,131–158,196–209`

A JSON document containing a 4 MiB string was written successfully. Reading it immediately returned Corrupt because the serialized representation exceeded the reader's limit.

This was reproduced.

Check the final serialized byte count before creating or replacing the destination. Preserve the previous valid document.

### P1 — Natural completion can be lost

`src/media/library_store.cpp:214–220`  
`src/main.cpp:645–657,1125–1128`

`markWatched()` only updates an existing entry. A first playback that finishes before its first periodic checkpoint can have no entry to mark.

Natural completion should upsert the exact item. A stale asynchronous progress mutation must never resurrect that completed revision.

## 1.4 Player I/O and pipeline adapter

### P0 — Contract A exists, but production remains synchronous

`src/player/media_io.hpp:77–94`  
`src/media/player_session.cpp:67–75`  
`src/player/playback_core.cpp:303–368,537–556,591–639`

There is no concrete MediaIo worker in the reviewed tree.

The production frame thread still performs URL opening, FFmpeg probing, reads, conversion, seeking and teardown. Persistence also runs synchronously.

This is the largest outstanding architectural divergence.

### P0 — Demuxer cancellation does not reliably reach curl

`src/player/demuxer.cpp:35–51,100–108,215–236`

The RangeAvio implementation accepts a stop token. Demuxer owns the stop source and requests it through its FFmpeg interrupt machinery.

During the initial synchronous range fetch, the FFmpeg format context and interrupt callback have yet to be installed.

I reproduced this with the existing stalled HTTP fixture. Cancellation was requested, and the demuxer remained blocked until the server was released approximately two seconds later.

Give the worker direct ownership of an externally triggerable stop source. Both curl and FFmpeg must observe the same cancellation independently.

### P0 — The handoff can publish stale success after cancellation

`src/player/io_handoff.cpp:56–76,79–109,141–163`

I reproduced:

1. `cancel(key)` followed by `Opened(key)` being accepted.
2. A later close acknowledgement replacing the only remembered acknowledgement for an earlier key.

Other defects visible in the implementation:

- A blocked EOF at the front of the control queue can delay subsequent failure or close evidence.
- A saturated control queue can reject terminal events.
- The close waiter depends on one globally remembered key.

Use explicit per-attempt terminal state and restrict post-cancellation events. Reject Opened, Prepared and SeekCompleted after invalidation. Failure, cancellation and close must remain deliverable independently of packet and ordinary control capacity.

### P0 — HTTP resource validation is incomplete

`src/player/range_avio.cpp:196–216,249–251,328–342,382–384`

I reproduced a first response with an ETag and a later range without it. The second range returned 1,024 bytes successfully.

A previously established validator disappearing must invalidate that identity proof.

Also address:

- Checked arithmetic when constructing range ends and evaluating relative seeks.
- Effective-resource continuity through redirects.
- Sanitization of server-controlled diagnostic header values.
- Authentication and redirect policy for Ether.
- Distinguishing cancellation or underlying AVIO failure from genuine EOF at `demuxer.cpp:472–485`.

### P1 — Annex-B detection still admits ambiguous bytes

`src/player/bitstream.cpp:203–206,247–255`

I constructed two length-prefixed HEVC NALs without hvcC. The first length was 256, whose representation begins `00 00 01 00`.

The converter accepted the unchanged input because the opening bytes looked like an Annex-B start code.

Preserving the metadata by default is correct. Establish the framing from trustworthy container/configuration information and validate the resulting elementary stream. Refuse ambiguous framing.

### P1 — Unload-once is only half of packet A

`src/player/starfish_pipeline.cpp:67–98,354–406`  
`src/player/playback_core.cpp:632–639`

Keep the exact Feed reply parser and single ABI unload invocation.

The frame thread can still wait up to 1,500 ms for unload, in addition to callback-lifetime synchronization.

Implement begin/poll teardown, explicit terminal cleanup evidence and callback lifetime retention until safe reclamation.

### P1 — Scheduler and conservation remain incomplete

`src/player/playback_core.cpp:303–368,537–556`  
`src/main.cpp:1053`

The scheduler computes a wake delay. The normal application still dispatches using the spike loop's wait value.

Asymmetric audio/video pressure and filtered-packet accounting also need actual controller traces. An isolated packet ledger cannot establish conservation across queues, conversion, pressure, cancellation and replacement attempts.

## 1.5 UI

### The progress ledger incorrectly reports packet O as merged

This is a concrete integration failure.

`progress.md:828` describes complete printable ASCII coverage, UTF-8 layout and overlay paint.

At reviewed HEAD:

- `src/ui/text_layout.cpp` is absent.
- `src/ui/bitmap_font.cpp:10–67` provides **47 of 95** printable ASCII glyphs in my diagnostic.
- `src/ui/shell_paint.cpp:27–34,61–64` retains the earlier painting implementation.

I found the missing work at **`b6e6dec`**, on `pi-subagents/O-e87a1c0-21d3-s0-t0`.

Recover and review that commit. Reconcile CMake registrations through the build owner.

### Remote URL entry is incomplete

`src/ui/text_entry.cpp:31–40,56–72,236–240`

The symbols layer omits valid URL characters including `!`, `$`, `'`, `(`, `)`, `*`, `,` and `;`.

A signed URL must survive entry byte-for-byte. The application cannot reconstruct a provider signature by guessing alternative escaping.

Also test overlength entry, malformed UTF-8, caret movement, masked display, screenshots and cancellation.

Sources selection and scrolling are useful improvements. Add/Edit/Remove/Retry, Home, navigation restoration, audio selection, subtitle controls, HUD and recovery remain production work.

`CMakeLists.txt:129` currently registers TextEntry and the Ether contract with the unit executable. That does not establish production accessibility.

## 1.6 Ether contract and in-flight work

### P0 — The original-playback parser accepts mismatched identity

`src/ether/contract.cpp:368–478`

I independently modified the original playback fixture four ways.

| Modification | Result |
|---|---|
| Different `effective_media_file_id` | Accepted |
| Stream URL belonging to another session | Accepted |
| Nested playback protocol 2 | Accepted |
| Missing stream device headers | Accepted |

Checking `original_http`, `http_progressive`, an empty transformation array and a URL prefix is necessary. It is insufficient to authorize playback.

The resolver must validate the response against the **specific request and authenticated identity**, including all returned file identifiers, session binding, device identity, timeline, selection and delivery.

The parser also assumes every rendered subtitle has an embedded stream index. Ether can return an ASS artifact for render mode.

### P0 — ET and EA currently cannot be combined

This finding concerns the unmerged branch tips, independently of the 41 reviewed commits.

- ET `2739c59`, `src/ether/http_client.hpp:62–78`
- EA `70e441b`, `src/ether/session.hpp:43–58`

Both declare incompatible `ether::HttpRequest` and `ether::HttpResponse` types.

I compiled a translation unit including both headers and obtained two redefinition errors.

**Assign ET exclusive ownership of the transport contract.** EA consumes it. Add a combined public-header translation unit and a real EA-through-ET loopback test.

Further issues in those branch tips:

- ET `http_client.cpp:140–156` follows redirects automatically and sends request bodies only for POST. Ether stop requires DELETE with JSON.
- EA `session.cpp:103–110` serializes the bearer token directly into settings.
- EA `session.cpp:169–212` declares Authenticated from the viewer capabilities handshake. That handshake cannot establish device playback authorization.
- EA's existing GET-only connection abstraction does not deliver login, refresh, authenticated start, stop or sign-out lifecycle.

These branches are promising groundwork. Neither is ready for production integration.

---

# 2. Progress against the frozen fleet plan

## Current packet disposition

| Packet | Disposition |
|---|---|
| G0 | Partial. Dependency checks and build serialization landed. Test inventory enforcement missing. |
| S | Partial. Good storage primitives, incomplete production adoption and durability semantics. |
| Q1 | Substantial shell-level improvement. Pending-open cancellation and production routing remain. |
| H | Server capability landed. Actual application registration incomplete. |
| X1 | Partial. Trusted launch selection improved, staging isolation incomplete. |
| V1 | Implementation landed. Mesa and TV qualification outstanding. |
| R | Exact-selection helper landed. Production bypasses it. Resource validation incomplete. |
| B | Preservation landed. Ambiguous framing and device fidelity remain. |
| T1 | Useful doubles landed. Full attempt-aware conservation remains. |
| I1 | Contract header landed. Handoff correctness remains open. |
| N | Range transport improved. Cancellation integration, identity and redirects remain. |
| A | Exact Feed and unload-once landed. Asynchronous teardown and transport semantics remain. |
| O | **Missing from reviewed HEAD.** |
| U | Partial. Grid exists, URL coverage and production integration incomplete. |
| D | Metadata and checked rewind landed. End-to-end cancellation and restoration proof incomplete. |
| L | Useful standalone implementation. Production routing bypasses it. |
| EC | Contract extraction and fixtures landed. Exact admission and protocol coverage incomplete. |
| ET, EA, ADD | Unmerged at the review baseline. ET/EA interface conflict confirmed. |
| C1 | Partial implementation predating the frozen contract. |
| I2, C2, T2, W, EV | Outstanding. |
| Y, F3, M, P, ER, Z, ZR, SW, I3, C3 | Outstanding as integrated production features. |
| Q2, X2, V2, X3 | Outstanding. |
| E1, E2, FX, QA, PK, X4, X5 | Outstanding qualification work. |

### Frozen contracts

| Contract | Current condition | Risk |
|---|---|---|
| A — MediaIo | Header matches the intended shape. No concrete worker. String-only resource needs authenticated grant support. | **Critical** |
| B — SessionPhase | Unadopted. Existing SessionState collapses observations and outcomes. | **Critical** |
| C — StateWorker | Absent. Frame-owned disk mutation persists. | **Critical** |
| D — ScreenAction | Absent. Pending-open and screen-local action mechanisms remain. | High |
| E — LibraryIndex | Superseded in part by the revised Ether scope. | Low |
| F — ArtworkCache | Still useful for Ether artwork. Defer until catalogue integration. | Medium |

The most dangerous divergence is **successful completion being claimed at the helper level while the actual application calls an older implementation**. L, R, H and S all exhibit this pattern.

---

# 3. M3 closure decision

M3 is the standalone HTTP(S) player. It must work without Ether, debug commands, staging files or local filesystem browsing.

I would retain exactly these nine closure conditions, in order.

1. **Restore build and test integrity.** Recover O, enforce qualified test inventory, integrate the new diagnostic regressions and remove accidental production/test wiring differences.
2. **Finish lifecycle and fidelity.** Implement C1, A, L and EV with truthful phases, audio choice, qualified HDR/DV admission, accurate seek landing and terminal outcomes.
3. **Finish asynchronous playback.** Implement I1 corrections, N, D, B, I2, C2 and T2. No blocking media operations on the frame thread.
4. **Finish persistent state.** Implement S and W with installed-app private storage, explicit session-only operation, safe direct-link identity, resume and watched ordering.
5. **Unify application and commands.** Implement Y, Q2, H and X2. Back invalidates pending work. Headless and TV share lifecycle and command routing.
6. **Finish the remote-only standalone flow.** O, U, J/ADD, F3 and ER. Enter a real HTTP(S) URL, play, recover, restore focus and resume after relaunch.
7. **Finish player controls.** M, P, Z, ZR, SW, I3, C3 and V2. Explicit audio selection, qualified switching, subtitle controls, seeking and transparent HUD.
8. **Qualify the shared engine.** FX, QA, E1, E2, PK and X4. Re-run the relevant M1 recovery controls on the production PlayerSession.
9. **Pass installed-device acceptance.** Cold launch through natural completion and relaunch, deliberate network stalls, Back visible within 100 ms, repeated open/stop, verified persistence and exact terminal evidence.

Retire the old spike engine through X5 only after the equivalent device batch passes.

Advanced DV layouts, additional subtitle formats and unsupported audio-chain combinations can remain explicitly unavailable. They cannot silently degrade.

---

# 4. M4 — Ether against the real server

## The fundamental contract issue

**Ether original delivery and exact release selection are two separate properties.**

The Go implementation proves this.

All Go paths below are relative to `/home/dgargdipin/repos/ether-src`. I use `S` for `internal/frontends/silo` and `B` for `internal/sessions`.

- `S/source_offers.go:18–26` deliberately constructs an Auto offer when an override exists.
- `S/source_offers.go:149–168` supports plugin Auto slots.
- `B/version_handles.go:458–469` permits Auto resolution to fail over to another release.
- `S/playback.go:338,468` echoes the requested file ID into multiple response fields.

Even perfect equality between those echoed fields does not prove which concrete release was selected.

### Required server contract extension

Before exact Ether playback can be qualified, obtain a server-enforced concrete release binding.

I recommend the server expose an opaque stable release identity and selector kind, accept an exact-only request, reject Auto or alternative resolution for that request, and return the effective concrete binding in the plan.

The binding must also govern subsequent media delivery and renewal.

Until that exists or an equivalent existing guarantee is demonstrated, quarantine unprovable offers. An original file from an automatically substituted release violates the owner's scope.

## 4.1 Exact client/server sequence

### Step 1 — Cold launch and server configuration

Start Home and direct-link playback independently.

Load the configured Ether base URL, stable device identifier and protected account state. Preserve any configured deployment prefix, including `/silo`.

Request:

```http
GET /api/v2/system/info
```

Validate `api_major == 2`. Treat `request_origin` as a deployment hint. Never silently change the trusted credential destination.

Evidence: `S/public.go:27–54`.

### Step 2 — Authenticate the television

Use a stable `X-Silo-Device-Id` beginning with initial authentication. Supply the documented client, version, device name, platform and language headers.

**Preferred TV experience:** device login.

```text
GET  /api/v2/auth/device/capability
POST /api/v2/auth/device/start
POST /api/v2/auth/device/poll
```

The device login protocol is version 2.

Start with `device_name`, `device_platform`, `client_purpose` set to `device_login`, and `temporary` false.

On HTTP 201, display the verification URI and user code. Keep `device_code` confidential. Poll using the interval supplied by the server, respecting expiry.

The approved response contains credentials under `tokens`. Obtain the wire viewer identity from `tokens.user.id`. The top-level `profile_id` in this flow is empty.

The capability endpoint may advertise device login while the server's verification portal is unavailable. Handle the resulting 503 explicitly.

Evidence: `S/auth.go:260–334`.

Password login is an explicit alternative:

```http
POST /api/v2/auth/login
```

```json
{
  "username": "<entered username>",
  "password": "<entered password>",
  "provider": "local"
}
```

The response contains the access token, refresh token, expiry and user.

Manual bearer-token entry can be supported as an advanced option. It must be a Silo credential that authorizes the corresponding device. An arbitrary server API key or a viewer-only token is insufficient proof.

### Step 3 — Establish account and profile scope

Send:

```http
Authorization: Bearer <access-token>
X-Silo-Device-Id: <stable-device-id>
X-Profile-Id: <wire-viewer-id>
```

The profile header is optional. When supplied, it must match the authenticated viewer.

Use `GET /api/v2/account/me` to establish account identity. The current profiles implementation exposes a limited viewer model. Do not invent independent selectable profiles.

A mismatching profile header can produce 401. A mismatching `profile_id` in playback/start produces 403.

Evidence: `S/auth.go:52–83,123–147`, `S/public.go:133–139`, `S/profile.go:130–141`.

Refresh through:

```http
POST /api/v2/auth/refresh
```

```json
{"refresh_token":"<refresh-token>"}
```

Use the same device identity. Serialize renewal, atomically replace the token pair and invalidate obsolete results after logout.

A refresh 401 requires reauthentication. A 429 or 503 requires retry handling while retaining the account.

Evidence: `S/auth.go:216–257`.

### Step 4 — Capability handshake

```http
GET /api/v2/playback/capabilities
```

Require:

- `state == "available"`
- `allowed == true`
- Supported playback protocol 3.
- Recognized revision and relevant features.
- Nonempty `installation_id`.
- `original_http` available.

The current revision is `ether-playback-v3`.

This endpoint authenticates a viewer. Playback/start separately establishes device authorization.

Scope cached data and pending progress operations to the installation and account. A changed installation invalidates prior server-bound offers and sessions.

Evidence: `S/playback.go:918–947`.

### Step 5 — Browse to a playable leaf

Use:

```text
GET /api/v2/home/capabilities
GET /api/v2/home/sections?item_limit=20
GET /api/v2/catalog?q=…&limit=50
GET /api/v2/catalog/series/{id}/seasons
GET /api/v2/catalog/series/{id}/seasons/{season}/episodes
GET /api/v2/catalog/items/{content_id}
```

Use opaque cursors returned by the server. Keep movie, series, season and episode identities distinct.

A cold detail request can have no offered files. On explicit user intent, request:

```http
GET /api/v2/catalog/items/{content_id}/versions
```

This can perform resolution that ordinary detail browsing intentionally avoids.

The response uses `items` and `page.has_more`. The detail response uses `versions`, with `playback_variants` available separately.

Evidence: `S/catalog.go:20–98,351,594`, `S/browse.go:1165–1184,1330–1334`, `S/source_offers.go:99–146`.

Treat `file_id` as a scoped, expiring offer. Never use it as the durable release identity.

### Step 6 — Explicit original-only playback start

After a valid concrete version selection, send:

```http
POST /api/v2/playback/start
```

The following is an illustrative request shape. Populate capability arrays only from qualified device support.

```json
{
  "protocol_version": 3,
  "installation_id": "<current-installation>",
  "playback_attempt_id": "<new-attempt-id>",
  "profile_id": "<wire-viewer-id>",
  "file_id": "<selected-offer-id>",
  "start_position": 0,
  "subtitle_track_index": -1,
  "subtitle_fidelity_preference": "preserve",
  "client_playback_context": {
    "deliveries": {
      "original_http": {
        "enabled": true,
        "supported_on_device": true
      }
    }
  },
  "client_capabilities": {
    "codecs_video": ["<qualified-codec>"],
    "codecs_audio": ["<qualified-codec>"],
    "containers": ["<qualified-container>"],
    "max_resolution": "<qualified-resolution>"
  }
}
```

Important server behaviour:

- Omitting the deliveries map permits both direct and HLS routes by default.
- Advertising only enabled, supported `original_http` disables the HLS route for this request.
- Numeric quality preferences and bandwidth estimates can influence planning. Omit them for this client.
- `audio_track_index` is an audio ordinal.
- Subtitle `-1` requests off.
- `start_position` is expressed in seconds.
- The server can apply start-time adjustments through its intro-skip policy.

Evidence: `S/playback.go:41–94,112–178,225–253`.

If the server refuses an original route, present the refusal. Never retry with looser capabilities.

### Step 7 — Validate the returned playback plan

Require HTTP 201 and a consistent plan before allowing any media request.

| Field | Admission rule |
|---|---|
| Top-level outcome | `playable` |
| Protocol versions | Both 3 |
| Session IDs | Equal and nonempty |
| Plan ID | Nonempty, matching plan attempt key |
| Delivery | `original_http` |
| Stream protocol | `http_progressive` |
| Stream URL | Exact `/api/v2/stream/{returned-session-id}` |
| Media file IDs | All consistent with the requested offer |
| Concrete release | Independently verified exact binding |
| Device header | Matches authenticated device |
| Transformations | Present and empty |
| Timeline | Finite, bounded, internally consistent |
| Selected tracks | Match explicit intent and verified inventory |
| Subtitle fidelity | No unapproved simplification or omission |

Apply the server's validated `player_start_seconds` exactly once. Surface unexpected timeline changes.

Do not turn server claims into Starfish output evidence.

On rejected admission, relinquish the created Ether session through the stop endpoint.

Evidence: `S/playback.go:281–328,438–481`.

### Step 8 — Open authenticated original media

The returned stream URL identifies a protected session resource.

Each origin range request needs the corresponding authenticated request context. Do not persist bearer credentials in a media URI.

Extend Contract A with an immutable resource/grant abstraction containing:

- Exact source identity.
- Attempt and account scope.
- Trusted origin and deployment prefix.
- Credential access restricted to that origin.
- Expiration and renewal policy.
- Expected resource identity.
- Redirect policy.

The current `open(AttemptKey, std::string)` cannot adequately represent these requirements by itself.

**Important discovery:** Ether can redirect owner-authorized original delivery to TorBox.

`B/media.go:1135–1161` and `B/silo_direct_delivery.go:25–59,73–92` implement an optional HTTP 307 redirect to a signed HTTPS provider URL. The current server restricts these to its supported TorBox CDN host suffixes and `/dld/` paths.

Handle the redirect manually. Create a fresh provider request with the necessary range and no Ether Authorization, profile, device or cookie credentials. Never persist or log the signed provider URL.

Verify the actual GET behaviour. A HEAD response does not establish the GET delivery path.

A `409 source_replaced` from the media path must stop the attempt and require re-resolution of the same concrete release.

Then proceed through the shared production engine:

```text
Authenticated resource
→ MediaIo worker
→ Immutable probe inventory
→ Exact local track and fidelity validation
→ Explicit audio choice if necessary
→ Prepare
→ PlayerSession
→ Starfish Load
→ Confirmed transport
→ Observed presentation
```

### Step 9 — Report progress and close

Use:

```http
POST /api/v2/playback/{session}/progress
```

```json
{
  "installation_id": "<installation>",
  "position": 123.456,
  "sequence": 1,
  "is_paused": false
}
```

Position must come from qualified observed media time.

Use increasing positive `uint64_t` sequences per session. A retry of the same sequence must reproduce the same position and pause state.

The broker fingerprints the floating-point value and pause bit.

Handle all outcomes:

| Outcome | Action |
|---|---|
| `applied` | Verify accepted sample |
| `replayed` | Verify identical acknowledged sample |
| `stale_sample` | Superseded, do not claim newly applied |
| HTTP 409 conflict | Reconcile explicitly |
| Transport failure | Retain scoped pending evidence |

Close with:

```http
DELETE /api/v2/playback/{session}
```

```json
{
  "installation_id": "<installation>",
  "stop_id": "<unique-stop-id>",
  "position": 123.456,
  "sequence": 2,
  "is_paused": false
}
```

The final sample is optional. For an abandoned plan with no observed progress, send installation ID and stop ID only.

Verify the stopped outcome and stop ID. A successful response is not independent proof of watched status.

Evidence: `S/playback.go:725–815`, `B/sample_report.go:86–106`.

### Step 10 — Ether outage behaviour

- Cold launch continues with direct-link Home and available local state.
- Ether sections present an explicit offline state with Retry.
- A failed offer requires explicit recovery.
- An expired offer may only be renewed against the same proven release.
- A working direct-link playback remains independent of Ether.
- Never automatically substitute another version, cached signed link, HLS plan or lower-quality stream.
- Never replay a previous session's progress blindly into a new one.

## Corrections required in `docs/ether/api.md`

| Location | Correction |
|---|---|
| 54–59 | Query-token media authentication depends on uncommitted Go changes in the inspected checkout. Do not assume deployment support. |
| 103–115 | Device capability availability does not guarantee a configured verification portal. |
| 208–210 | Document the separate `/versions` response envelope and cold resolution behaviour. |
| 227 | Explain Auto, slot selectors and the difference between offer identity and concrete release identity. |
| 260 | Maximum playback start is 9,223,372,036 seconds under the current Go check. |
| 352 | The server can adjust the requested start through intro policy. |
| 358–365 | Render mode can refer to an ASS artifact. Explicit preserve requests can still encounter simplified delivery. |
| 386–414 | Include `stale_sample`, exact replay fingerprinting, stop without sample and DELETE request bodies. |
| 443 | Distinguish profile header mismatch from playback-body profile mismatch. |
| 467–471 | Document the optional signed TorBox 307 delivery path. |

I also counted **12 fixture files** in the reviewed Ether fixture directory. The ledger reports 13.

---

# 5. Ranked test and qualification gaps

The new diagnostic tests should be split into their respective owning suites and promoted into permanent regressions.

| Rank | Test or device assertion |
|---|---|
| 1 | **Real PlayerSession cancellation:** stalled DNS/connect/range header/body, probe, seek, full packet queues and unload. Measure Back acknowledgement ≤100 ms. Assert zero subsequent Load or Feed for invalidated attempts. |
| 2 | **Lifecycle permutation tests:** Play callback before acceptance, duplicate LoadCompleted, delayed Play rejection, paused decoder error, matching EOS plus decoder error, failed unload. Assert exact phase/outcome/cleanup. |
| 3 | **Audio fidelity matrix:** programme versus commentary, TrueHD plus AAC, DTS:X, DTS-ES, incorrect channel metadata and explicit unsupported selection. Inspect actual Load payload. |
| 4 | **Seek traces:** long GOP, forward/backward, paused seek, drain seek, stale previous generation, wrong PTS and frozen PTS with increasing callbacks. |
| 5 | **Independent conservation:** inventory packets before filtering. Every selected packet must be accounted for as queued, pending, accepted, explicitly discarded on invalidation or refused. Include per-attempt byte accounting. |
| 6 | **HTTP identity:** missing or changed validator, changed effective resource, interrupted refill, truncated EOF, changing total, overflow and redirect with credential isolation. |
| 7 | **Ether integration:** actual Go-backed start/stop, Auto-offer rejection, mismatched returned IDs, wrong-device grant, expired offers, changed installation, typed progress outcomes and authenticated 307. |
| 8 | **Persistence:** interrupted writes, ENOSPC, directory-fsync uncertainty, oversized serialization, stale checkpoint after watched, first completion before checkpoint and installed-app relaunch. |
| 9 | **Actual production command API:** real headless application registration, `/input` IDs, source persistence failure, full queue, double Enter, Enter/Back same frame and polling after teardown. |
| 10 | **TV rendering and fidelity:** transparent screenshot, no hello pixels, text and subtitle clipping, sustained audio, receiver evidence where available, metadata-preserving HDR10+/DV controls. |

### Existing test philosophy needs correction

`tests/unit/test_playback_core.cpp:35–89,168–216` uses a recording adapter that can manufacture presentation and EOS from the same operations being tested.

`tests/support/packet_ledger.hpp:45–51,83–102,142` cannot independently establish complete production conservation across attempts.

`tests/unit/test_player_session.cpp:154–164` reinforces cleanup behaviour that should be replaced by orthogonal outcome and cleanup evidence.

Keep deterministic doubles. Separate the event generator from the evidence that determines whether the test passed.

---

# 6. Fleet execution critique

**Three concurrent implementation lanes on this host are appropriate.** Keep the capped, serialized builds and central merge coordinator.

I would change the coordination model in five ways.

## A. Freeze shared types before starting dependent lanes

The ET/EA type collision is direct evidence of this failure.

Require one small, merged interface commit before branching dependent work. Include a translation unit that imports every related public header.

## B. Enforce integration evidence for every packet

Each packet submission must provide:

1. Reviewed commit SHA.
2. Changed-file ownership.
3. Registered production consumer.
4. Registered test inventory.
5. Negative test.
6. Remaining device qualification.
7. Any deliberately deferred integration.

The coordinator should generate the ledger from commits actually reachable from the integration branch.

Packet O demonstrates why this matters.

## C. Keep the existing build lock, improve the gate

`tools/host-build.sh:53–81` is a reasonable foundation.

Required improvements:

- Pin `SILO_QUALIFIED_BUILD=ON` explicitly for qualification.
- Separate minimal, qualified, Mesa and sanitizer build directories.
- Forward `SILO_BUILD_JOBS` into the container.
- Include build-directory cleanup inside the shared lock.
- Enforce expected doctest case inventory and unexpected skips.
- Verify required production translation units as well as tests.
- Cross-build the exact integrated tree.

For speed, lanes should run focused tests. The coordinator should perform the complete qualified gate once per coherent integrated batch, with targeted checks after each intermediate merge.

## D. Organize by vertical correctness boundaries

A useful three-lane allocation is:

| Lane | Responsibility |
|---|---|
| Playback | C, A, L, EV and lifecycle tests |
| I/O | I, N, D, B and asynchronous cancellation tests |
| Application | Q, H, X, S/W integration and UI |

Use the same permanent ownership boundaries within each lane. Schedule dependencies explicitly. Avoid giving separate agents simultaneous ownership of type definitions that must interoperate.

Ether infrastructure can continue in a later lane rotation while host playback integration is being verified.

## E. Stop counting helper completion as milestone completion

Use separate statuses:

`Implemented → Integrated → Host-qualified → Device-qualified`

The current ledger frequently combines the first two, sometimes implicitly suggesting the third or fourth.

---

# 7. What I would delete or retire

Given the owner's revised scope:

### Delete from the production roadmap

- SMB, USB, DLNA, NFS, WebDAV and general filesystem browsing.
- SC local library scanner.
- General-purpose source discovery and mount management.
- Mandatory SQLite catalogue indexing before Ether integration.
- Downloads and offline media acquisition.
- Generic provider architecture without an identified second implementation.
- Production classification of unrelated network protocols as Ether at `source_resolver.cpp:58–61`.

Keep local fixture support for QA.

### Consolidate after replacement

- Old codec-only production audio selection.
- Duplicate HTTP request and response types.
- Atomic player pause and stop flags.
- Duplicate pending-open storage.
- Legacy boolean debug input registration.
- Duplicated production versus QA evidence serializers.
- Independent spike playback loop after X5 acceptance.

### Keep

- Immutable catalogue and artwork-cache interfaces where they serve Ether.
- The exact-version resolver.
- Packet, queue and scheduler primitives.
- Starfish callback lifetime safeguards.
- Deterministic test doubles.
- M1 recovery evidence.
- The old spike path as an explicitly isolated reference until equivalent qualification.

Archive superseded roadmap documents with a clear supersession notice. Preserve historical audits and device evidence.

---

# 8. Required fixes, in priority order

1. **P0 — `src/player/playback_core.cpp:21–46,168–189`**  
   DTS:X loses its qualified wire profile and commentary can become the programme. Integrate the shared audio builder and role-aware eligibility.

2. **P0 — `src/player/playback_core.cpp:436–530`**  
   Premature readiness, false seek landing, frozen media progress and decoder failure during drain can produce misleading success. Implement the phase and evidence model.

3. **P0 — `src/media/player_session.cpp:24–46,53–107,151–166`**  
   Duplicate open, destroyed audio-choice state and overwritten failure outcomes. Adopt Contract B with independent cleanup evidence.

4. **P0 — `src/player/demuxer.cpp:215–236`, `src/player/playback_core.cpp:537–639`**  
   A stalled HTTP operation blocks the application. Implement I2/C2 and cancellation observable directly by both curl and FFmpeg.

5. **P0 — `src/player/io_handoff.cpp:56–76,96–109,141–163`**  
   Cancelled attempts can publish success and close acknowledgements can be lost. Establish attempt-specific terminal ownership.

6. **P0 — `src/main.cpp:991–1006,1060–1089,1107–1123`, `shell_runtime.cpp:173–189`**  
   Back can leave playback pending and player input bypasses command ordering. Unify admission and invalidate pending work.

7. **P0 — `src/main.cpp:637–657,1063,1083–1095`, `shell_runtime.cpp:69–88`**  
   Signed credentials can enter persistent state and logs. Failed saves report success. Integrate private storage, opaque identity and StateWorker.

8. **P0 — `src/player/playback_core.cpp:279–289`, `starfish_pipeline.cpp:537–552,656–676`**  
   Required HDR signalling can fail without playback refusal. Make signalling an explicit, qualified admission condition.

9. **P0 — `src/ether/contract.cpp:368–478`, Ether `S/source_offers.go:18–26`, `B/version_handles.go:458–469`**  
   A different session or automatically substituted release can satisfy current original admission. Establish exact concrete binding and request-aware validation.

10. **P0 — ET `http_client.hpp:62–78`, EA `session.hpp:43–58`, ET `http_client.cpp:140–156`**  
    The branch headers conflict, DELETE loses its JSON body and redirect handling is unsuitable for credential-bound requests. Freeze one shared transport API.

11. **P1 — `src/player/range_avio.cpp:249–251,328–342,382–384`, `bitstream.cpp:203–206,247–255`**  
    Missing validators and ambiguous framing can admit unverified bytes. Fail explicitly on lost identity or unresolved framing.

12. **P1 — `src/media/json_store.cpp:108–158`, `library_store.cpp:214–220`**  
    A successful write can become unreadable and first-play completion can disappear. Enforce serialization symmetry and watched upsert.

13. **P1 — `progress.md:828`, `src/ui/bitmap_font.cpp:10–67`, `text_entry.cpp:31–40`**  
    Recover missing packet O, complete URL entry and enforce integration inventory.

14. **P1 — `src/main.cpp:683,1139–1166`, `CMakeLists.txt:108–129,162`**  
    Preserve terminal evidence, eliminate inferred passthrough and require the complete qualification matrix.

# 9. Next three waves

## Wave 3 — Restore contract integrity

| Lane | Packets | Acceptance |
|---|---|---|
| A | C1, L, A, EV | All lifecycle and audio diagnostic cases pass. Exact phases, truthful outcomes, HDR failure handling and retained evidence. |
| B | I1, N, D, B | Cancellation reaches stalled curl. No stale controls. Reliable close. Lost validator and ambiguous framing regressions pass. |
| C | G0, O, U, H, Q1 | Recover `b6e6dec`, enforce test inventory, complete URL vocabulary, eliminate legacy input registration and fix pending-open cancellation. |

Coordinator additionally freezes the shared ET/EA transport contract and records the Ether exact-binding requirement.

**Exit gate:** qualified host and cross builds, all 12 diagnostic cases addressed or assigned a stricter replacement test, no missing packet registrations, no combined-header conflicts.

## Wave 4 — Remove blocking production ownership

| Lane | Packets | Acceptance |
|---|---|---|
| A | I2, C2, T2 | Real worker drives PlayerSession. Attempt-safe packet accounting. Cancellation under saturation. No synchronous frame-thread media I/O. |
| B | S, W, Q2, X2 | Protected persistent state, ordered mutations, truthful completion and one application command path. |
| C | Y, J/ADD, F3, ER | Remote-only HTTP add/open/remove/retry, exact focus restoration, Continue Watching and explicit recovery. |

Merge I2 before final C2 integration. Merge W before durable Q2 completion.

**Exit gate:** real headless standalone HTTP workflow, successful cancel/reopen at every blocking stage, no signed URL leakage, ordered resume and watched tests, and an initial installed-TV asynchronous transport batch.

## Wave 5 — Close standalone playback and qualify the shared engine

| Lane | Packets | Acceptance |
|---|---|---|
| A | SW, I3, C3, M | Explicit pre-Load audio choice, supported switching without unnecessary reload, qualified selection evidence. |
| B | Z, ZR, V2, P | Embedded subtitle timeline, transparent overlay, HUD, seek and pause controls with truthful technical information. |
| C | FX, E1, E2, QA, PK, X3, X4 | Immutable fixtures, production rehearsal, packaged executable verification and equivalent M1 controls on PlayerSession. |

**Exit gate:** complete M3 remote-only installed-device acceptance. X5 follows successful comparison with the historical reference.

M4 infrastructure may progress through EC, ET and EA once their interface and server-binding issues are resolved. Production catalogue integration follows the standalone gate.

# 10. The single highest-risk thing in the project

**The production application can claim successful, correct playback without establishing that the requested media and presentation were actually delivered.**

This is already demonstrable through wrong programme audio selection, false seek landing, premature Playing, decoder failure becoming completion, and acceptance of a mismatched Ether session.

Every one of those defects can coexist with a green host build and visible moving video.

Make the central release invariant that **the selected resource, selected tracks, pipeline submission, observed presentation and terminal outcome must form one verifiable chain for the same attempt**.

Until that is true, the verdict remains **DO NOT MERGE**.
