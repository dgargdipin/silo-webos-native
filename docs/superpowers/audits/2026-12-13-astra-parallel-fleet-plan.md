# Architecture ruling — execution from `895d407`

**Dispatch 13 implementation lanes immediately, plus four independent reviewers and one build/integration owner.** Keep one integration branch, one writer per file, one serialized merge queue and one exclusive TV qualification queue.

The fastest safe route is to parallelize the implementation of independent capabilities while serializing the points where they become production behavior.

I would keep `PlaybackCore`, `PlayerSession`, the existing scheduler, callback machinery, UI tree, focus engine and rendering foundations. There is enough working infrastructure here. A second player architecture would slow this project down considerably.

I reviewed the requested direction, roadmap, audit, progress ledger, source, tests, build configuration, qualification tools and the active storage worktree. The review checkout is at `895d407a787b2c13bc4a1d6605b866e98e40d395` and remains clean. I made no file changes. Host and ARM green are your supplied results. I did not independently run builds or device tests.

---

# 1. Correct the baseline before distributing work

Several findings from the previous audit are substantially improved. A few are still open despite the progress ledger.

## Remaining integration blockers

| Priority | Observed at HEAD | Required action | Owner |
|---|---|---|---|
| P0 | `src/main.cpp:992–1003` still handles player input through atomic pause/stop flags outside the FIFO | Route every semantic key through the same command path | Q/X |
| P0 | `shell_runtime.cpp` swaps the entire queue out, then appends deferred commands **behind** newly submitted commands | Preserve FIFO and capacity across concurrent submission | Q |
| P0 | `routeGeneration_` is read under the command mutex and incremented outside it | Establish synchronized generation ownership | Q |
| P0 | Full-queue Back overwrites another command's `key`, potentially leaving its original `CommandOp` and ID | Reserve admission capacity. Never mutate an admitted command into another operation | Q |
| P0 | `completion()` reports an admitted but unapplied command as expired | Represent pending, executing and terminal results distinctly | Q/H |
| P0 | `main.cpp:675–686` persists natural completion before unload, then discards terminal evidence | Commit watched state only after validated completion and successful teardown | C/X/W |
| P0 | `main.cpp:196–213,354–395` checks the app-dir gate for permissions but separately checks `spikeDir/spike.enabled` for activation | Require a trusted QA gate before reading or acting on any staged configuration | X |
| P0 | `Surface::captureFramePNG()` calls `render()` after playback rendering has cleared `hasLastPaint_` | Capture the already-rendered playback frame without reintroducing the hello texture | V |
| P0 | `StarfishPipeline` destructor can call `unload()` again after explicit unload, and synchronous unload waits on the frame thread | Implement single-invocation, asynchronously observed teardown | A |
| P0 | `starfish_pipeline.cpp:313–319` accepts Feed responses using substring matching | Parse a validated response contract and reject unknown responses | A |
| P1 | `PlaybackCore` accepts `loaded && playingObserved`, and seek landing lacks a target-relative acceptance test | Require Play acceptance, current transport evidence, segment setup and qualified landing | C |
| P1 | `Demuxer::finishOpen()` ignores probe rewind failure at `demuxer.cpp:378` | Prove restoration or fail the open | D |
| P1 | `SourceResolver::resolve()` deliberately selects the first available alternative, and a unit test requires that behavior | Require exact version resolution | R |
| P1 | Production `/state` lacks the full evidence schema and infers passthrough from `!softwareOutput` | Publish actual observations and preserve unknowns | X/EV |
| P1 | `main.cpp` still logs raw URIs and persists URI-based identity | Consume the storage lane's identity and redaction APIs throughout production | S/W/X |
| P1 | `CMakeLists.txt` adds `playback_core.cpp` unconditionally to `silo`, while media implementations are conditional | Repair minimal-host configuration and enforce full qualification dependencies | G |

Two additional findings matter for UI development.

- The current `bitmap_font.cpp` has a deliberately small glyph vocabulary. It cannot represent arbitrary user-entered URLs or library titles reliably.
- The existing `buildScreenPaint()` emits a full-screen opaque background. It cannot be used unchanged to paint a playback HUD over the exported video plane.

These are reasons to start typography and overlay work early.

## Decisions overriding the roadmap

| Issue | Ruling |
|---|---|
| M4 starts only after M3 TV qualification | Allow isolated M4 infrastructure and host prototype work earlier. Keep production catalog integration behind the M3 standalone gate. |
| Track switching and subtitles deferred to M6 | Basic usable selection and supported in-session switching belong in M3. M6 expands format and control depth. |
| M5 downloads cache | Exclude it. The revised direction prioritizes original streaming and the audit explicitly excludes downloads from initial scope. |
| Automatic audio conversion | Prohibited. Keep existing conversion experiments isolated from production. |
| SMB | Deliver local and HTTP M4 first. Treat SMB2/3 as a separately qualified M4 capability. |
| Unqualified DV-only output | Keep it unavailable in ordinary playback until qualified. Permit native-preserving QA scenarios. |
| Legacy spike deletion | Retain the frozen reference until matched shared-core device evidence exists. |
| Owner absence | Continue reversible development, investigation and qualification. Reserve acceptance waivers, fidelity compromises, material default changes and cutover for the owner. |

---

# 2. Freeze the architecture

## 2.1 Target structure

```text
Physical remote ─┐
                 ├── ShellRuntime command FIFO
Debug HTTP ──────┘           │
                             ▼
                    Frame-owned application
                      │       │        │
                      │       │        └── Immutable debug snapshot
                      │       └─────────── UI routes and overlays
                      ▼
                  PlayerSession
                      │
                  PlaybackCore ─────────── PipelineAdapter
                      │                         │
                      │                     Starfish ABI
                      ▼
                 MediaIo worker
                 ├── local / HTTP / later SMB
                 ├── FFmpeg demux
                 ├── bitstream conversion
                 └── selected subtitle decode

Source operations ── StateWorker ── JSON, then SQLite
Library queries ──── LibraryIndex
Artwork requests ─── ArtworkCache
Ether resolution ─── SourceResolver ── PlaybackRequest
```

There should be exactly one production playback path, one initial route planner, one transport state machine, one command FIFO and one persistence authority.

### Thread ownership

| Thread | Owns | Forbidden |
|---|---|---|
| Frame | Wayland, EGL, routes, focus, command application, presentation, snapshot publication | Curl, filesystem probing, demux, SQL, durable writes, blocking joins |
| Playback controller | Initially bounded frame-thread service of `PlayerSession` and `PlaybackCore` | Independent UI mutation, blocking media reads |
| Media worker | Demuxer, AVIO, network transfers, conversion, selected media reads | Starfish calls, UI callbacks |
| Storage worker | State loading, writes, transaction ordering, database operations | Rendering, player commands |
| Artwork worker | Image reads, validation and CPU decode | GLES texture creation or deletion |
| Firmware callbacks | Existing gated adapter evidence and required callback-driven operations | UI access, persistence, route mutation |
| Debug HTTP | Authentication, parsing, admission, immutable result lookup | Direct session, model or widget access |

Do not move ordinary Starfish ABI ownership to another thread until the device establishes that the arrangement is safe. Measure ABI call latency independently. A nonblocking controller API does not make an intrinsically blocking firmware call nonblocking.

## 2.2 Minimal contract freeze

I would introduce **four shared headers for M3**, followed by two for M4. Extend existing types everywhere else.

The signatures below are proposed contracts for the fleet. They are not claims about existing APIs.

### Contract A — `src/player/media_io.hpp`

Owner **I**.

```cpp
namespace player {

struct AttemptKey {
    uint64_t session = 0;
    uint64_t segment = 0;
    uint64_t trackRevision = 0;
    bool operator==(const AttemptKey&) const = default;
};

struct OpenedMedia {
    std::vector<StreamInfo> streams;
    std::vector<Chapter> chapters;
    int64_t durationNs = 0;
};

struct IoSelection {
    int video = -1;
    int audio = -1;
    int subtitle = -1;
    int64_t startNs = 0;
};

struct IoPacket {
    AttemptKey key;
    Packet packet;
};

struct IoEvent {
    enum class Kind {
        Opened, Prepared, SeekCompleted,
        EndOfInput, Failed, Cancelled, Closed
    };

    Kind kind;
    AttemptKey key;
    std::shared_ptr<const OpenedMedia> inventory;
    uint64_t lastSequence = 0;
    std::string error;
};

class MediaIo {
public:
    virtual ~MediaIo() = default;

    virtual bool open(AttemptKey, std::string resource) = 0;
    virtual bool prepare(AttemptKey, IoSelection) = 0;
    virtual bool seek(AttemptKey, int64_t targetNs) = 0;
    virtual bool select(AttemptKey, IoSelection) = 0;

    virtual std::optional<IoEvent> pollControl() = 0;
    virtual std::optional<IoPacket> pollPacket(StreamKind) = 0;

    virtual void cancel(AttemptKey) noexcept = 0;
    virtual void close(AttemptKey) noexcept = 0;
};

}
```

Important semantics:

- Open publishes immutable inventory before selected-stream reading starts.
- An audio-choice dialog can retain the opened resource without loading Starfish.
- `prepare()` performs conversion initialization and initial resume positioning.
- Every packet and event has an attempt identity.
- Existing `Packet::seq` identifies packets. Assign it before handoff.
- EOF carries a sequence watermark. Receiving an EOF control message cannot bypass earlier media still in flight.
- Control delivery is independent from packet capacity.
- Seek, cancellation and close wake blocked producers.
- Cancellation invalidates work immediately. Resource reclamation waits for acknowledged close.
- Stop and seek invalidate old messages at both producer and consumer boundaries.
- The combined handoff and playback queues have an explicit memory budget.

Keep `Packet`, `QueueLimits`, `StreamInfo`, `Chapter`, `AnnexBConverter` and `FeedScheduler`.

Do not create another packet representation or scheduler.

### Contract B — extend `src/media/player_session.hpp`

Owner **C**.

`PlayerSession` becomes the application-facing player controller. I would **not** create an additional `PlayerController` class.

```cpp
enum class SessionPhase {
    Idle, Opening, ChoosingAudio, Preparing,
    Loading, Starting, Playing, Pausing, Paused,
    Seeking, Switching, Draining, Unloading, Terminal
};

enum class SessionOutcome {
    None, NaturalEnd, UserStop, Cancelled, Failed
};

enum class CleanupResult {
    NotRequired, Pending, Succeeded, Failed
};
```

Application-facing operations:

```cpp
bool begin(uint64_t sessionId, PlaybackRequest request);
bool chooseAudio(int streamIndex);
bool selectAudio(int streamIndex);
bool selectSubtitle(std::optional<int> streamIndex);
bool pause();
bool play();
bool seekToNs(int64_t targetNs);
void requestStop(SessionOutcome reason);

void service(int64_t nowNs);
const SessionSnapshot& snapshot() const;
```

An operation returning `true` means the request was admitted. Completion comes from subsequent snapshots.

Extend the existing snapshot with phase, outcome, cleanup, attempt key, actual adapter statistics, selected streams, pending operations, error information and valid observed positions.

Keep requested, submitted, accepted and observed states separate.

### Contract C — `src/media/state_worker.hpp`

Owner **W**. Consume the storage lane's `StoreStatus`, `StateDirectory`, `LibraryStore` and `SourcesModel`.

```cpp
using StateRequestId = uint64_t;

class StateWorker {
public:
    StateRequestId load();
    StateRequestId addSource(std::string uri);
    StateRequestId removeSource(std::string sourceId);
    StateRequestId checkpoint(ProgressUpdate update);
    StateRequestId complete(CompletionUpdate update);

    std::optional<StateResult> poll();
    void requestShutdown();
};
```

`StateResult` contains the request ID, revision, status, error and immutable resulting state when appropriate.

The worker serializes mutations. A stale completion cannot replace newer state. A failed operation cannot be published as durably applied.

`ProgressUpdate` must carry stable version identity, an observed position and a monotonically ordered update revision. Natural completion must dominate older delayed checkpoints.

### Contract D — `src/ui/screen_action.hpp`

Owner **Y**.

```cpp
enum class ActionKind {
    None, Back, Navigate, OpenVersion,
    AddSource, RemoveSource, Retry,
    Pause, Resume, Seek, ChooseAudio,
    SelectAudio, SelectSubtitle, Stop
};

struct ScreenAction {
    ActionKind kind = ActionKind::None;
    std::string id;
    std::optional<int> streamIndex;
    std::optional<int64_t> positionNs;
};

struct FocusBookmark {
    std::string route;
    std::string itemId;
    int row = 0;
    int column = 0;
    int scrollOffset = 0;
};
```

Use the existing `Element`, `FocusGraph`, `FocusController`, `FocusAnimator`, `RemoteKey` and `FrameTime`.

Every screen exposes the same small convention:

```cpp
const ui::Element& root() const;
const std::string& focusedId() const;
ui::ScreenAction handleKey(ui::RemoteKey, ui::FrameTime);
```

Avoid a speculative virtual widget hierarchy. Concrete screens and a route-owned variant are sufficient.

### Contract E — `src/media/library_index.hpp`

Owner **DB**, frozen at the M4 boundary.

```cpp
class LibraryIndex {
public:
    StoreStatus open(const StateDirectory&);
    StoreStatus importLegacy(const LibraryStore&, const SourcesModel&);
    StoreStatus applyScan(const ScanBatch&);
    StoreStatus updateProgress(const ProgressUpdate&);

    LibraryPage query(const LibraryQuery&) const;
    std::optional<MediaItem> item(std::string_view itemId) const;
};
```

Database operations execute on the storage worker. Screens consume immutable bounded pages.

Extend `MediaSource`, `MediaItem`, `PlaybackRequest` and `SourceResolver` with source/item/version identity. Do not introduce a parallel library universe.

### Contract F — `src/media/artwork_cache.hpp`

Owner **ART**.

```cpp
class ArtworkCache {
public:
    ArtworkHandle request(const ArtworkKey&, PixelSize);
    std::optional<DecodedArtwork> pollReady();
    void cancel(uint64_t viewGeneration);
    void trimTo(size_t byteBudget);
};
```

Separate CPU image memory from frame-owned GPU texture memory. Both have independently measured budgets.

### Interfaces I would reject

| Proposed abstraction | Decision |
|---|---|
| `PlayerController` wrapping `PlayerSession` | Extend `PlayerSession` |
| Standalone `CommandBus` | Repair `ShellRuntime`'s existing FIFO |
| Universal `StateSnapshot` object | Extend `SessionSnapshot` and existing `debugapi::State` |
| Generic `SourceBrowser` immediately | Introduce when local directory enumeration and SMB genuinely share operations |
| Separate Ether player | Resolve originals into `PlaybackRequest` |
| New rendering framework | Extend existing retained tree and shared paint architecture |
| Separate QA playback engine | Script the production session |

---

# 3. File ownership and merge discipline

## Permanent ownership

These assignments remain in force across waves.

| Owner | Exclusive paths |
|---|---|
| G | `CMakeLists.txt`, `cmake/*`, `tools/host-build.sh`, `tools/run-leak-gate.sh`, `tools/build-ffmpeg.sh`, build dependency configuration |
| X | `src/main.cpp`, `src/platform/application.*`, `src/platform/headless_shell.*` |
| Q | `src/platform/shell_runtime.*`, `tests/unit/test_shell_debug.cpp` |
| H | `src/platform/debug_server.*`, `tests/unit/test_debugapi_gating.cpp` |
| V | `src/platform/surface.*`, `src/platform/gles_shell.*`, `src/platform/mesa_context.*` |
| Y | `src/ui/element.*`, `src/ui/layout.*`, `src/ui/focus.*`, `src/ui/input.hpp`, `src/ui/screen_action.hpp`, `src/ui/navigation.*` |
| O | `src/ui/paint.*`, `src/ui/shell_paint.*`, `src/ui/bitmap_font.*`, production text rendering files |
| C | `src/player/playback_core.*`, `src/media/player_session.*` and their existing unit tests |
| I | `src/player/media_io.hpp`, `src/player/io_handoff.*`, `src/player/media_io_worker.*` |
| A | `src/player/pipeline_adapter.*`, `src/player/starfish_pipeline.cpp` |
| D | `src/player/demuxer.*` |
| N | `src/player/range_avio.*` |
| L | `src/player/load_payload.*` |
| R | `src/media/media_source.hpp`, `src/media/source_resolver.cpp` |
| S | `src/media/{library_store,sources_model,json_store,state_directory,redact}.*` |
| Coordinator | `progress.md`, `README.md`, all `docs/**`, acceptance matrix, release decisions |

**Freeze `src/ui/shell.*` as the M2 fixture.** No production feature agent edits it. If fixture maintenance becomes necessary, Y owns that exceptional change.

Likewise, preserve the current M2 goldens and `home_layout_fixture.hpp`. Production Home receives independent tests and baselines.

### Build registration

The root CMake file currently repeats source lists across `silo`, `unit` and `silo_shell_golden`. `sources_screen.cpp` is repeated within the unit source list.

G should first consolidate these into explicit reusable lists or object-library groups with the appropriate compile definitions.

Each feature agent submits a registration request containing:

```text
Production sources
Host test sources
Required targets
Required compile definitions
Required link dependencies
CTest additions
```

G supplies registration through a temporary, worktree-local build manifest during development. For integration, cherry-pick without committing, add G's permanent registration, then commit and gate the resulting tree.

A packet whose new tests have never been registered and executed cannot merge.

### Existing storage worktree

I inspected the active storage worktree based at `75e5633`. Its draft contains the anticipated five storage components plus tests, but it also modifies:

- `CMakeLists.txt`
- `tools/__pycache__/tv_assert_frame.cpython-311.pyc`

Ask S to exclude both from its submitted feature commit. G handles registration.

The draft's proposed `mediaIdentity()`, `redactUri()`, `redactText()`, `StoreStatus`, `StateDirectory` and `LibraryStore::checkpoint()` are useful contract starting points. They remain unmerged work.

---

# 4. Work packet catalogue

The following is the complete implementation decomposition I would use.

**Notation**

- `P/` means `src/player/`.
- `M/` means `src/media/`.
- `U/` means `src/ui/`.
- `F/` means `src/platform/`.
- `T/` means `tests/unit/`.
- `*.{hpp,cpp}` or `.*` means exactly that header/implementation pair.
- The test filename in every row is exclusively owned by that packet's owner.
- **TV** means device evidence is required before claiming that capability.
- All packets inherit the common gates in section 7.

## 4.1 M3 foundation and remaining correctness

| ID | Exclusive implementation files | Public API and deliverable | Tests and acceptance |
|---|---|---|---|
| G0 | G-owned build files, `tools/check_gate_inventory.py` | Qualification profile requiring FFmpeg, curl, libass and expected media tests. Explicit minimal-host profile | Missing dependency fails full configuration. Minimal host compiles. Inventory detects omitted media tests |
| S | Existing storage ownership | Hardened JSON, private directory, identity, redaction and schema validation | `T/test_{library_store,sources_model,redact,state_directory,json_store}.cpp`. Corrupt, inaccessible, interrupted, full-disk and uncertain durability paths preserve recoverability. **TV** |
| I1 | `P/media_io.hpp`, `P/io_handoff.*` | Contract A and bounded synchronized handoff | `T/test_io_handoff.cpp`. Saturation, byte limits, stale keys, cancellation and EOF ordering |
| N | `P/range_avio.*` | Cancellable HTTP reads, strict range and resource consistency validation | `T/test_range_avio.cpp`. Truncation, invalid ranges, changed identity, cancellation, redirects, large 200 refusal. **TV DNS/HTTP** |
| D | `P/demuxer.*` | Cancellable FFmpeg open/probe/read/seek. Checked rewind. Stream language, disposition and role metadata | `T/test_demuxer.cpp`. Probe restore failure, skipped-track cancellation, source reuse and metadata correctness |
| R | `M/media_source.hpp`, `M/source_resolver.cpp` | `SourceResolver::resolve(item, versionId)`. Exact identity, supported-scheme distinction and resource validation | `T/test_media_source.cpp`. Two cuts, unavailable requested version, expired resource and no substitution |
| A | `P/pipeline_adapter.*`, `P/starfish_pipeline.cpp` | Validated Feed response parsing, transport observation, begin/poll unload and safe callback lifecycle | `T/test_pipeline_contract.cpp`. Inline callbacks, ambiguous response, duplicate load, repeated stop, late callbacks and teardown timeout. **TV** |
| B | `P/bitstream.*` | Metadata-preserving conversion and deterministic reset validation | `T/test_bitstream.cpp`. HDR10+ mixed SEI, RPU/EL preservation, malformed input, reset and packet growth |
| L | `P/load_payload.*` | Shared `buildNativeAudioRoute(const StreamInfo&)`, profile-aware ranking and wire options | `T/test_load_payload.cpp`. DTSX, DTSE, ordinary DTS, TrueHD refusal, channels, options and incompatible route rejection |
| T1 | `tests/support/{virtual_clock,scripted_pipeline,packet_ledger}.hpp` | Independent scripted callback and packet evidence infrastructure | `T/test_scripted_pipeline.cpp`. Feed acceptance without frames, duplicate and stale EOS, reordered callbacks, deterministic replay |
| T2 | `tests/support/scripted_media_io.hpp`, `T/test_playback_traces.cpp` | Synthetic implementation of Contract A, seeded traces through actual controller | Multiple cadences, asymmetric pressure, deferred startup, stale packets, cancellation and seek failures. Reproducible failing seeds |
| I2 | `P/media_io_worker.*` | Concrete `MediaIo` implementation consuming N, D and B | `T/test_media_io_worker.cpp`. Real local/HTTP open, probe, conversion, seek, close, full-queue cancellation. TSan clean |
| C1 | `P/playback_core.*`, `M/player_session.*` | Truthful phases, outcomes, errors, route qualification, command admission and terminal snapshots | `T/test_{playback_core,player_session}.cpp`. Reject false readiness, bad landing, failed cleanup, duplicate open, implicit substitution |
| C2 | Same C ownership | Replace synchronous media ownership with I2. Remove direct reads and conversion from core | Same tests plus `T/test_async_session.cpp`. No old-generation Load/Feed. Bounded tick work and complete packet accounting. **TV** |
| W | `M/state_worker.*` | Contract C, serialized durable mutation and progress ordering | `T/test_state_worker.cpp`. Save failure, stale checkpoint after watched, overlapping edits, shutdown and rapid reopening |
| Q1 | `F/shell_runtime.*` | Correct bounded command queue, cancellation and completion semantics | `T/test_shell_debug.cpp`. Concurrent admission, FIFO, saturation, reserved Back, pending lookup, route invalidation and expiry |
| H | `F/debug_server.*` | ID-bearing `/input`, strict `/sources`, bounded lookup, authenticated errors | `T/test_debugapi_gating.cpp`, `T/test_debug_commands.cpp`. Real loopback HTTP, malformed input, disconnected clients, 401/400/503 behavior |
| X1 | `src/main.cpp`, `F/qa_launch.*` | Trusted QA mode selection. Ignore untrusted staging in normal launch | `T/test_qa_launch.cpp`. Stale gates, untrusted mode/identity, missing fixture and ordinary launch |
| V1 | `F/surface.*`, `F/gles_shell.*` | Playback capture without redraw, explicit GL state, transparent composition | `T/test_playback_capture.cpp`, `tests/unit/playback_golden_driver.cpp`. Mesa transparent-overlay tests, no hello pixels. **TV** |
| EV | `F/playback_evidence.*` | `playbackEvidenceJson(const SessionSnapshot&, const PlayerDiagnostics&)` using pipeline schema v1 | `T/test_playback_evidence.cpp`. Null unknowns, preserved errors, EOS identity, final evidence after cleanup and no credential leakage |

### Important C1/C2 constraint

C1 may introduce the new session-facing API incrementally while retaining the current synchronous implementation for existing callers.

X migrates production to the new request/service API. C2 then removes the obsolete direct-demux constructor and synchronous orchestration.

Do not keep both implementations permanently. The migration is complete when production and QA use the same session service path and no frame-owned code calls synchronous demux operations.

## 4.2 M3 production UI and standalone flow

| ID | Exclusive files | Public API and deliverable | Tests and acceptance |
|---|---|---|---|
| Y | `U/screen_action.hpp`, `U/navigation.*`, shared UI foundation ownership | Contract D, route stack, modal stack, restoration bookmarks, stable item targeting | `T/test_navigation.cpp`. Nested modal Back, exact focus/scroll restoration, removal of originating item, one visible focus |
| O | `U/text_layout.*`, `U/paint.*`, `U/shell_paint.*`, `U/bitmap_font.*` | Production text measurement/shaping and overlay paint without opaque canvas clear | `T/test_text_layout.cpp`, `T/test_ui_paint.cpp`. URL punctuation, case, UTF-8, wrapping, ellipsis, clipping and untouched M2 goldens |
| U | `U/text_entry.*` | `TextEntry::handleKey()`, `value()`, `takeSubmission()` for remote text editing | `T/test_text_entry.cpp`. Enter complete URL with D-pad, edit, delete, switch case, cancel and masked sensitive input |
| J | `U/sources_screen.*` | Extend current screen with Add, Edit, Remove, Retry and useful unavailable/empty states | `T/test_sources_screen.cpp`. Preserve eight-row scrolling, selected identity, removal recovery and no opening unavailable media |
| F3 | `U/home_screen.*` | Minimal Home consuming immutable recent entries. Continue Watching, Recently Played and Add Source | `T/test_home_screen.cpp`. Cold empty launch, one-activation resume, watched retirement and restoration |
| M | `U/track_menu.*` | `TrackMenu::update(const SessionSnapshot&)`. Explicit audio choice and subtitle menus | `T/test_track_menu.cpp`. Cancel-focused initial dialog, no automatic downgrade, disabled unsupported rows, pending versus selected markers |
| P | `U/player_hud.*` | `PlayerHud::update(const SessionSnapshot&, FrameTime)`. Timeline, transport, remaining time and technical sheet | `T/test_player_hud.cpp`. Unknown duration/position, paused seek, pending transport, auto-hide, Back priority |
| ER | `U/recovery_menu.*` | Structured failure presentation with Retry, Back, Sources and explicit alternative-choice actions | `T/test_recovery_menu.cpp`. Offline, malformed media, resource disappearance, permission and unsupported-route recovery |
| Z | `P/subtitle_timeline.*`, `P/subtitle_decoder.*` | Embedded cue queues, selected-stream decode, reset on seek, timing by observed presentation | `T/test_subtitle_timeline.cpp`, `T/test_subtitle_decoder.cpp`. ASS, SSA, SRT, WebVTT, invisible gaps, changed tracks and stale cues |
| ZR | `F/subtitle_renderer.*` | CPU-side libass composition and bitmap composition into immutable RGBA overlays | `T/test_subtitle_renderer.cpp`. Font availability, top/bottom placement, simultaneous rectangles, alpha and clear. **TV** |
| SW | `P/track_switch.*` | `TrackSwitch` transaction using existing `SwitchReprimeWindow`, `AudioRoute` and scheduler hooks | `T/test_track_switch.cpp`. New-revision selection, wrong stream refusal, stale audio, near-target reprime, ambiguous dedupe and no extra Load |
| I3 | Existing I ownership | Integrate selected subtitle decoding and audio revision changes into worker | `T/test_media_io_tracks.cpp`. Bounded cue delivery, seek reset, video preservation and cancellation during switch |
| C3 | Existing C ownership | Integrate SW, I3 and Z into session. Publish active selection only from sufficient evidence | `T/test_session_tracks.cpp`. Audio choice before Load, supported switch without restart, pending failure, subtitle off/on. **TV** |
| Q2 | Existing Q ownership | Route real keys to screens, state requests and production player commands. Remove duplicate queues | `T/test_shell_debug.cpp`, `T/test_runtime_routes.cpp`. One application path, Enter/Back same batch cancellation, durable command completion |
| X2 | `src/main.cpp`, `F/application.*`, `F/headless_shell.*` | Extract platform-neutral application service. Share production startup, commands, snapshots and route handling between host/device | `T/test_application.cpp`. Controller lifecycle, errors, persistent resume, window timeout, cancellation and terminal retention |
| V2 | Existing V ownership | Compose subtitles and HUD over the same transparent video surface. Texture lifecycle and explicit upload bounds | `T/test_overlay_composition.cpp`. Exact layer order, transparent untouched regions and preserved M2 rendering. **TV** |
| X3 | Existing X ownership | Final production composition, checkpoints, stop/relaunch, natural completion and lifecycle handling | `T/test_standalone_flow.cpp`. Complete remote-driven standalone workflow. **TV** |

### M3 interaction decisions

1. Cold launch lands on useful Continue Watching content when available, otherwise Add Source.
2. Enter on a playable file starts that exact file.
3. Enter during playback reveals or operates the HUD consistently.
4. Left/right seek through a visible timeline.
5. Audio and subtitles are reachable without long press.
6. Back closes the topmost overlay before leaving playback.
7. Back during opening cancels the attempt, including the exported-window wait.
8. Unsupported audio opens an explicit chooser, initially focused on Cancel.
9. Switching to a supported original track must preserve the session.
10. A failed switch must not claim the requested track is active.

The source keyboard must support actual URL characters, including `:/?&=.%_-+#@[]` and case-sensitive paths. A keyboard whose characters cannot be rendered is incomplete.

## 4.3 M1 harness unification and device qualification

| ID | Exclusive files | Deliverable | Tests and acceptance |
|---|---|---|---|
| E1 | `tools/tv_run.py`, `tools/range_server.py` | Preserve existing runner. Add explicit immutable network-fixture identity and structured scenario evidence | Existing `--self-test` plus `tests/tools/test_tv_identity.py`. Missing identity, changed range resource, wrong ELF and stale run rejection |
| E2 | `tools/tv_assert_shell.py`, `tools/tv_assert_player.py` | Separate M2 fixture rehearsal and production standalone navigation | `tests/tools/test_player_rehearsal.py`. Real headless HTTP workflow, screenshots, command polling and terminal evidence |
| FX | `tools/make-m3-fixtures.sh`, `tests/fixtures/m3/**` | Reproducible multi-audio, commentary, unsupported audio, multi-subtitle, long-GOP and malformed fixtures | `T/test_m3_fixtures.cpp`. Independent inventory, packet counts, metadata assertions and immutable hashes |
| QA | `src/qa/scenario.*`, `src/qa/scenario_driver.*` | Scripted production `PlayerSession` scenarios for retain, range, pressure, seek, HDR, subtitles and switching | `T/test_qa_scenarios.cpp`. Scenario completion requires actual session evidence, no second playback loop |
| PK | `tools/package-ipk.sh`, `tools/check_ipk.py` | Explicit release/QA package manifests and packaged-ELF inspection | `tests/tools/test_ipk.py`. Reject missing executable, accidental QA gates, tokens, fixtures or unwanted configuration |
| X4 | Existing X ownership | Install scenario driver behind trusted QA launch. Freeze old spike path as an explicitly selected reference | `T/test_qa_application.cpp`. Matched production and QA controller behavior. **TV** |
| X5 | Existing X ownership | Delete legacy independent player loop after equivalent device batch | All M1–M3 gates plus archived comparison. **TV prerequisite** |

Do not port destructive packet mutation, forced conversion or DV-off experiments into normal playback. Preserve any necessary historical experiments in a separately controlled qualification context, outside production reachability.

## 4.4 M4 library and premium experience

M4 has enough genuinely independent work for another large wave once the data contracts are fixed.

| ID | Exclusive files | Public API and deliverable | Tests and acceptance |
|---|---|---|---|
| DB | `M/library_index.*`, `M/library_schema.*` | SQLite schema, transactions, indexed queries, stable versions and progress | `T/test_library_index.cpp`. At least 1,000 mixed items, stable pagination, duplicate names, concurrent read/write and rollback |
| MIG | `M/library_import.*` | `importLegacyState()` into DB transactions with idempotent restart | `T/test_library_import.cpp`. Corrupt input, partial migration, downgraded schema, interrupted migration and exact progress retention |
| SC | `M/library_scanner.*` | Cancellable, incremental local scans with bounded work and explicit scan generations | `T/test_library_scanner.cpp`. Removal, reconnection, symlink cycles, permission failures and interrupted scans |
| META | `M/media_metadata.*` | File-derived metadata, embedded tags, local sidecars, title and series inference with provenance | `T/test_media_metadata.cpp`. Malformed tags, conflicting metadata, unknown episodes and alternate cuts |
| ART | `M/artwork_cache.*`, `M/image_decoder.*` | Bounded CPU image decoding, cache eviction and cancellation | `T/test_artwork_cache.cpp`. Oversized dimensions, malformed images, stale requests, eviction and pressure |
| GPU | `F/artwork_textures.*` | Frame-owned upload, reuse, eviction and context restoration | `T/test_artwork_textures.cpp`. Mesa allocation and reuse, bounded GPU memory accounting. **TV** |
| GRID | `U/virtual_grid.*`, `U/card.*` | Visible-window layout and stable-ID navigation for large collections | `T/test_virtual_grid.cpp`. 1,000+ items, partial rows, rapid navigation, filtering and restoration |
| HOME | Existing F3 ownership | Upgrade `home_screen.*` to real rails and settled-focus hero | `T/test_home_screen.cpp`. Hidden empty rails, 150 ms dwell, rapid navigation, arrival of artwork without focus movement |
| LIB | `U/library_screen.*` | Virtualized Library, folders, watched filters and stable sort | `T/test_library_screen.cpp`. Offline sources, filter changes, grid edges and exact return |
| DET | `U/detail_screen.*`, `U/version_menu.*` | Metadata, Resume, Restart, Versions and exact version selection | `T/test_detail_screen.cpp`. Distinct cuts, missing versions, existing progress and explicit alternative selection |
| SER | `U/series_screen.*` | Seasons, episode progression, per-episode watched state and next unwatched | `T/test_series_screen.cpp`. Specials, gaps, inaccessible episodes, order and restoration |
| SEARCH | `U/search_screen.*` | Existing keyboard, asynchronous title search and stale-query suppression | `T/test_search_screen.cpp`. Rapid edits, empty results, query cancellation and selected-item restoration |
| SET | `U/settings_screen.*` | Essential playback, sources, storage and diagnostics controls | `T/test_settings_screen.cpp`. Accessible actions, unavailable settings and truthful capability display |
| BROWSE | `M/source_browser.*`, `U/browser_screen.*` | Folder browsing and a minimal shared source enumeration contract | `T/test_source_browser.cpp`. Parent traversal, inaccessible directories, cancellation and direct file activation |
| SMB | `M/smb_source.*`, `P/smb_avio.*` | Isolated SMB2/3 enumeration and seekable original reads | `T/test_smb_source.cpp`. Authentication refusal, reconnect, seek, resource changes and interrupted reads. **TV** |
| USB | `F/storage_probe.*`, `tools/tv_assert_storage.py` | Installed-app directory enumeration/open/read/seek evidence for accessible storage | `T/test_storage_probe.cpp`. Permission denial classified. **TV mandatory** |
| W4 | Existing W ownership | Replace JSON library backend with DB, preserving the worker API | `T/test_library_state_worker.cpp`. No dual writers, interrupted migration, ordered updates |
| Q4/X6/V4 | Existing Q, X and V ownership respectively | Register routes, compose library state and render artwork | `T/test_library_flow.cpp` owned by X, `T/test_library_navigation.cpp` by Q, `T/test_library_render.cpp` by V. Full browse → play → resume flow. **TV** |

Run DB, META, ART, GRID and independent model tests while waiting for device access once M3's host workflow is stable. Keep their work isolated from production until the M3 gate.

### Specific library rules

- A source, item and version have separate identities.
- A network URL is a delivery resource.
- The same movie in two cuts cannot accidentally share progress.
- Missing media remains identifiable and recoverable.
- An interrupted scan cannot delete every item that the scanner had yet to visit.
- The browser opens files directly. Catalog cards open Detail.
- Artwork completion never changes focus, selection or scroll.
- Database import retains the prior recoverable state until migration is verified.
- Remote source discovery must not depend on Ether.

The existing draft `mediaIdentity()` uses path, size and mtime for local files and requires network identity. That is a reasonable conservative first implementation. Treat replacement and rename behavior as explicit identity policy, and test it before relying on it for library deduplication.

## 4.5 M5 Ether work that can run concurrently

I found a product requirement for `apiv2` and `original_http`, but the reviewed production tree does not contain a complete implemented Ether contract. Do not let agents invent endpoints, response fields or synchronization guarantees.

The first Ether packet establishes that contract from authoritative project material or actual permitted service evidence.

| ID | Exclusive files | Public API and deliverable | Tests and acceptance |
|---|---|---|---|
| EC | `src/ether/contract.*`, `tests/fixtures/ether/**` | Validated protocol DTOs and sanitized response fixtures for the observed API | `T/test_ether_contract.cpp`. Missing required fields, unknown versions and malformed responses fail explicitly |
| ET | `src/ether/http_client.*` | Bounded, cancellable authenticated JSON transport | `T/test_ether_http.cpp`. Timeout, redirect, expiry, cancellation and redaction |
| EA | `src/ether/account.*` | Optional authentication, account identity, renewal and logout | `T/test_ether_account.cpp`. Concurrent renewal, sign-out race and cross-account isolation |
| ERS | `src/ether/original_resolver.*` | `resolveOriginal(accountId, itemId, versionId)` returning a time-limited original resource | `T/test_ether_resolver.cpp`. Reject remux/transcode, wrong version and expired links. Exact-version renewal |
| ECA | `src/ether/catalog.*` | Paged metadata, lists and discovery integration through existing media identities | `T/test_ether_catalog.cpp`. Pagination, duplicates, cancellation and account changes |
| EPS | `src/ether/progress_sync.*` | Account-scoped progress reconciliation with durable pending operations | `T/test_ether_progress.cpp`. Offline updates, duplicate delivery, conflicting records and logout |
| EUI | `U/account_screen.*` | Optional setup, sign-in, disconnect and recovery | `T/test_account_screen.cpp`. Skip account, invalid credentials and offline launch |
| EINT | Existing R, W, Q and X owners | Production resolution, account routing, catalog and progress integration | `T/test_ether_flow.cpp` owned by X. Independent playback survives complete Ether outage. **TV** |

Start EC early as a contract investigation. ET can build against validated local protocol fixtures. EA, ERS, ECA and EPS become independent once their contracts exist.

Do not make an incorrect mock server the authority for production behavior.

## 4.6 M6 playback depth that can run concurrently

| ID | Exclusive files | Public API and deliverable | Tests and acceptance |
|---|---|---|---|
| CH | `P/chapter_navigation.*`, `U/chapter_menu.*` | Chapter selection through ordinary session seeks, consuming existing `loadChapters()` | `T/test_chapter_navigation.cpp`. Boundary conditions, long durations, unknown ends and accurate landing. **TV** |
| SIDE | `P/sidecar_subtitles.*` | Explicit external subtitle discovery/open using existing subtitle timeline | `T/test_sidecar_subtitles.cpp`. Encoding, malformed text, seek and ambiguous basename |
| BMP | `tests/fixtures/bitmap/**`, `tools/check_bitmap_fixture.py` | Obtain or author legitimately redistributable bitmap subtitle controls | `T/test_bitmap_fixture.cpp`. Independent expected rectangles, timing and alpha. Keep PGS unverified until real fixture execution |
| DELAY | `P/presentation_offsets.*`, `U/timing_menu.*` | Bounded subtitle delay and supported audio-delay controls | `T/test_presentation_offsets.cpp`. Offset sign, timeline reset, overflow and unsupported API refusal. **TV** |
| PREF | `M/playback_preferences.*` | Reversible per-version/output explicit choices and preference validation | `T/test_playback_preferences.cpp`. Track disappearance, changed output, no implicit quality substitution |
| CAP | `P/output_capabilities.*` | Device/firmware/output-keyed capability evidence and conservative route classification | `T/test_output_capabilities.cpp`. Unverified, unsupported and verified states never collapse into each other |
| QUAL | `tools/tv_matrix.py`, `tests/qualification/**` | Machine-readable fixture and route qualification matrix | `tests/tools/test_tv_matrix.py`. Missing evidence and mismatched fixture rejection. **TV** |
| SPEED | `P/playback_rate.*` | Capability-gated playback-rate requests when a supported device route is established | `T/test_playback_rate.cpp`. Unsupported route visibly refused, timing and reset. **TV** |

Chapter navigation, fixture acquisition, preferences, capability modeling and qualification tooling can start well before the M6 release gate.

Advanced capabilities still require integration by the existing player and UI owners. Their implementers must not edit `PlaybackCore`, `PlayerSession`, `ShellRuntime` or `main.cpp`.

## 4.7 M7 hardening

| ID | Exclusive files | Deliverable and tests |
|---|---|---|
| LIFE | `F/lifecycle.*`, `T/test_lifecycle.cpp` | Suspend, resume, close and resource-loss event policy. X/V consume it. **TV** |
| PERF | `F/performance_budget.*`, `tools/check_performance.py`, `T/test_performance_budget.cpp` | Frame, input, queue, memory and open-latency measurement with recorded distributions |
| SOAK | `tools/tv_soak.py`, `tests/tools/test_tv_soak.py` | Repeated open/stop, long playback, interruptions, stale session and sustained-memory-growth detection. **TV** |
| AX | `U/accessibility.*`, `T/test_accessibility.cpp` | Focus visibility, contrast, legibility, safe-area and remote-only workflow audits. **TV** |
| REL | Existing PK/G/X owners | Reproducible release package, QA isolation, clean install, upgrade, rollback and dependency inspection. **TV** |
| DOC | Coordinator only | Product Acceptance Matrix, release evidence, historical-document dispositions and generated OpenWiki refresh |

---

# 5. Dependency graph and exact merge order

## 5.1 Critical path

```text
G0 ──────────────────────────────────────────────────────────────┐
                                                                 │
I1 ─────┐                                                        │
N ── D ─┼── I2 ─────────────── C2 ── I3 ── C3 ────────────────┐ │
B ──────┘                     ▲                   ▲            │ │
A ──────────────── C1 ────────┘                   SW           │ │
L ─────────────────┘                              Z            │ │
                                                               ▼ ▼
S ── W ────────────────────────────────────────────────────── X3
R ─────────────────────────────────────────────────────────────▲
Q1 ── Q2 ──────────────────────────────────────────────────────┤
H ─────────────────────────────────────────────────────────────┤
Y ── U/J/F3/M/P/ER ────────────────────────────────────────────┤
O ── V2 ───────────────────────────────────────────────────────┤
V1 ──┘                                                         │
X1 ── X2 ──────────────────────────────────────────────────────┘

T1 ── T2 ─────────────────────── regression evidence throughout
E1 ── E2 ── QA ── X4 ───────── matched device qualification
                                      │
                                      ▼
                                M3 acceptance
                                      │
                         M4 production integration
                                      │
                             M5 and M6 gates
                                      │
                                  M7 release
```

The graph is a dependency constraint. Agents can begin coding as soon as the required contracts are frozen. They do not need to wait for unrelated packets to merge.

## 5.2 Concrete waves

The timing below is a scheduling estimate for capable agents with a warm build environment. It is not a measured repository benchmark. Device availability and gate duration remain external constraints.

| Wave | Relative start | Concurrent implementers | Reviewers | Work |
|---|---:|---:|---:|---|
| 0 | T+0 | 1 build owner | 1 | G0, ownership manifest, baseline inventory |
| 1 | T+0–15 min | 13 | 4 | Independent correctness, test, storage, rendering and entry foundations |
| 2 | T+45–120 min | 10–12 | 4 | Demux, session contracts, worker implementation, typography, navigation, fixtures |
| 3 | T+2–4 h | 12–15 | 5 | Production screens, application extraction, subtitles, switching, evidence |
| 4 | T+4–8 h | 7–10 | 5 | Async production integration and complete standalone workflow |
| 5 | After M3 host closure | 8–12 | 4 | Shared-core device qualification plus isolated M4 infrastructure and M6 work |
| 6 | After M3 promotion gate | 12–16 | 5 | M4 production library, UI and sources |
| 7 | After stable M4 contracts | 8–12 | 4 | Ether, advanced playback and hardening |
| 8 | Release candidate | 4–6 | 4 | Device matrix, soak, package, rollback, final acceptance reconciliation |

These are start windows. The integration queue determines actual completion time. Do not interpret them as a promise to finish the entire app in eight hours.

### Exact default cherry-pick order

Use the following order within each wave. A slash-separated group contains separately gated changes from the same permanent ownership structure, not an instruction to merge an entire group without testing.

#### Wave 0

```text
G0
```

#### Wave 1

```text
S → R → I1 → N → B → T1 → A → Q1 → H → X1 → V1 → U → E1
```

All thirteen can develop concurrently.

A must be compatible with existing adapter callers until C migrates them. H must preserve the existing key-handler overload where needed. U initially exposes its own editing result and adopts Contract D when Y lands.

#### Wave 2

```text
D → L → C1 → W → Y → O → FX → T2 → I2 → Z → SW → PK
```

T2's controller-specific scenarios can be submitted as a subsequent increment if C2 has not landed. Its scripted source and independent ledger can merge first.

#### Wave 3

```text
EV → F3 → J → M → P → ER → ZR → Q2 → X2 → E2 → QA
```

Q2 exposes the frame-owned controller hooks. X2 owns the production and headless bindings.

X2 must supply a real headless application path early enough for integration tests to exercise the same controllers as device production.

#### Wave 4

```text
C2 → I3 → C3 → V2 → Q2-final → X3 → T2-final → X4
```

`Q2-final` and `T2-final` remain with their original owners. They denote integration-specific follow-up commits, each independently gated.

Run the complete M3 host workflow here.

#### Wave 5

```text
CAP → CH → BMP → PREF → QUAL → PERF → LIFE → USB
```

In parallel, qualify M1 shared-core scenarios and M3 on the TV. Start isolated DB, META, GRID and ART implementation after the standalone host gate.

Do not remove the spike merely because the new harness produces green host results.

#### Wave 6

```text
DB → MIG → META → SC → ART → GPU → GRID → BROWSE
→ W4 → HOME → LIB → DET → SER → SEARCH → SET
→ Q4 → V4 → X6 → SMB
```

SMB integration requires a separate resolver/worker wiring increment by R/I/X after its implementation and qualification prerequisites exist.

#### Wave 7

```text
EC → ET → EA → ERS → ECA → EPS → EUI → EINT
→ SIDE → DELAY → SPEED → advanced player integration
```

EC and confirmed protocol work can start much earlier. This is the production merge sequence.

#### Wave 8

```text
AX → SOAK → X5 → REL → DOC
```

Move X5 earlier if matched shared-core device evidence is already complete.

### Exception to the merge order

If a lane fails, skip it **only when the next packet has no dependency on it**, record the actual resulting merge order, and rerun the dependent integration tests when the delayed lane lands.

Do not block a healthy keyboard or fixture lane because an unrelated HTTP implementation needs another review. Do not merge a player consumer against a provisional replacement for a missing interface.

---

# 6. The device is a serialized resource

Use the existing `tools/tv_run.py` lease mechanism and extend its scope to the whole qualification operation.

One coordinator controls:

- TV installation and removal.
- Application launch and shutdown.
- The debug tunnel.
- Device fixture staging.
- QA mode selection.
- Output configuration.
- Evidence directory assignment.

All tools must use the same absolute lease path, even when invoked from different worktrees. A worktree-relative lock does not provide fleet-wide exclusion.

## Device schedule

| Batch | Earliest prerequisite | Required scenarios |
|---|---|---|
| D0 — Baseline | Existing qualified reference artifact | Capture current model, firmware, platform code, output topology, original controls and observed Feed response shapes |
| D1 — Platform safety | X1, V1, A, S | QA isolation, production gate refusal, transparent capture, one unload, installed-state probe, resolver behavior, USB |
| D2 — Async transport | C2, I2, N, D | Local and HTTP controls, stalled open/read/seek cancellation, interrupted range, high-rate media, reopen |
| D3 — Shared M1 | X4, QA, E1 | Matched H.264/AAC, HEVC, long AAC, DTS, AV1/VP9 controls, pressure, seek, drain seek, HDR, subtitles, switching |
| D4 — Standalone M3 | X3, E2 | Complete remote-only cold launch through natural completion and relaunch |
| D5 — M4 | Integrated library | Scan, 1,000-item navigation, artwork pressure, local/network playback, restart, exact restoration, SMB |
| D6 — M5 | Ether integration | Account isolation, expired-link recovery, exact originals, server outage |
| D7 — M6 | Qualified advanced controls | DV profile/layout matrix, HDR10+, audio chain, chapters, switching, bitmap/text positioning and delays |
| D8 — M7 | Release candidate | 30 repeated open/stop cycles, two-hour continuous playback, suspend/resume, storage pressure, release install and rollback |

D0 can be prepared or executed during Wave 1 if the existing device is available. The response parser lane particularly benefits from captured, sanitized actual ABI response shapes.

If the TV is unavailable:

- Continue host work.
- Preserve explicitly pending device dispositions.
- Do not claim M3 TV closure.
- Do not delete the proven reference.
- Do not enable an unqualified new fidelity-sensitive default.

---

# 7. Anti-fake-green protocol

This is the most important part of the fleet operation.

## 7.1 Every packet submission requires an evidence bundle

Use a unique artifact directory outside tracked source files.

```text
evidence/<packet>/<commit>/
    manifest.json
    base-commit.txt
    changed-files.txt
    contract-diff.txt
    configure.log
    build.log
    test-inventory.txt
    focused-tests.log
    host-ctest.log
    cross-build.log
    sanitizer.log
    valgrind.log
    tsan.log
    negative-control.log
    reviewer-verdict.md
    device/
```

Only include applicable files. The manifest must explicitly identify omitted evidence and the reason.

Minimum manifest fields:

```json
{
  "packet": "I2",
  "baseCommit": "<sha>",
  "candidateCommit": "<sha>",
  "contractRevision": "<sha>",
  "hostProfile": "qualification",
  "mediaTestsExecuted": null,
  "crossArtifactSha256": null,
  "deviceStatus": "unverified",
  "ownerAcceptance": "pending"
}
```

The agent fills observed values. Unknown fields remain null.

## 7.2 Mandatory test categories

| Packet type | Required evidence |
|---|---|
| Pure algorithm | Positive cases, boundary cases, invalid inputs, independently calculated expected results |
| Playback | Scripted adapter and packet traces plus actual FFmpeg fixtures |
| Concurrency | Deterministic interleavings, saturation, cancellation, shutdown and TSan |
| Network | Real loopback HTTP server, failures during transfer, malformed protocol results and memory bounds |
| Storage | Fault injection before and after each persistence boundary, process restart, corruption and disk failure |
| UI | Remote-key sequences, exact focus and scroll, stable IDs, layout assertions and rendered screenshots |
| GLES | Software reference where meaningful, Mesa, alpha and clear-mode tests, device rendering evidence |
| Debug API | Authenticated loopback requests, malformed bodies, bounded admission, pending lookup, terminal lookup and shutdown |
| Qualification tooling | Deliberately bad evidence must produce nonzero exit |
| Packaging | Inspect actual IPK contents and packaged ELF identity |

### Require a negative control

Every correctness packet must demonstrate that its test can detect the defect.

Examples:

- Disable cancellation and show the stalled-open test fails.
- Deliberately reorder deferred commands and show FIFO failure.
- Return a stale EOS ID and show the session refuses natural completion.
- Simulate an unload failure after clean EOS and show Continue Watching remains.
- Remove HDR10+ metadata and show the preservation test fails.
- Substitute a different version and show resolver tests fail.
- Introduce a raw credential sentinel and show the leakage check fails.
- Remove a media test source from registration and show the inventory gate fails.

Run negative controls in disposable worktrees or test configurations. Never retain the deliberate defect in the delivered commit.

## 7.3 Integration gate for every merge

Treat every candidate as a new build on the current integration tree.

```text
1. Verify exclusive path ownership.
2. Verify base and required contract revisions.
3. Apply candidate and build registration.
4. Inspect the complete resulting diff.
5. Configure the full media-enabled host profile.
6. Verify expected test inventory.
7. Run focused tests and full host CTest.
8. Run ARM cross configure, build and ELF inspection.
9. Run sanitizers and leak gate.
10. Run applicable TSan, Mesa and integration scenarios.
11. Record applicable device evidence or pending disposition.
12. Advance the integration branch only after required gates pass.
```

Use the repository's existing commands:

```sh
tools/host-build.sh
tools/run-leak-gate.sh
python3 tools/tv_run.py --self-test
```

ARM cross:

```sh
SDKBIN="$HOME/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot/bin"

"$SDKBIN/cmake" -S . -B build-arm -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/webos-arm.toolchain.cmake \
  -DCMAKE_MAKE_PROGRAM="$SDKBIN/ninja" \
  -DCMAKE_BUILD_TYPE=Release

"$SDKBIN/cmake" --build build-arm
file build-arm/silo
```

Concurrency packets additionally use a clean, separate TSan worktree with the repository's existing sanitizer configuration.

```sh
BUILD_ARGS="-DCMAKE_BUILD_TYPE=Debug -DSILO_SANITIZE=thread" \
DOCKER_ARGS="--security-opt seccomp=unconfined" \
tools/host-build.sh
```

The Docker setting is already documented by `tools/host-build.sh`. Use the approved host environment and keep TSan separate from ASan.

G0 should ensure the qualification profile also applies inside `run-leak-gate.sh`. That script currently assigns its own `BUILD_ARGS` values.

### The inventory gate must inspect doctest cases

CTest currently registers the entire doctest executable as one test named `unit`.

A successful `unit` CTest entry does not establish that all media tests were included.

Capture:

```sh
build-host/unit --list-test-cases
build-host/unit --count
ctest --test-dir build-host -N
```

Run the unit listing inside the correctly provisioned build environment if host execution requires container-provided libraries.

Require coverage families including:

```text
range-avio
demuxer
annexb converter
subtitle decoder
m3 core
m3 session
packet queue
feed scheduler
eos tracker
callback dispatch
m3 source
```

Add packet-specific required test names as new work lands.

Existing `test_subtitle_decoder.cpp` explicitly skips the PGS bitmap test if `spike-pgs.mkv` is unavailable. Preserve that unqualified disposition until a real fixture executes successfully.

Never translate a skipped PGS test into a supported-format claim.

## 7.4 Playback conservation invariant

The ledger for each selected stream and segment must satisfy:

```text
selected packets produced
=
accepted packets
+ queued packets
+ retained packets
+ explicitly dispositioned packets
```

At natural completion:

```text
queued = 0
retained = 0
unexplained losses = 0
unexplained duplicates = 0
```

Maintain separate counters for:

- Unselected demux filtering.
- Core filtering.
- Reprime filtering.
- Stale generation cancellation.
- Repeated Feed attempts.
- Accepted selected packets.
- Explicit termination discard.

A `BufferFull` retry must preserve stream identity, sequence, timestamps, size and payload hash.

### Required scripted traces

Use the following cadence set throughout the worker/core integration:

```text
8 ms, 16 ms, 25 ms, 50 ms
```

Test realistic nonzero monotonic epochs and zero-based clocks.

Mandatory scenarios include:

- Accepted feeds with zero advancing frames.
- Frozen PTS after genuine playback.
- Inline PLAYING before Play returns.
- Duplicate LOADCOMPLETED during initial Play.
- Permanent audio-only or video-only refusal.
- Queue rejection after conversion.
- Seek while paused.
- Seek during the pre-EOS drain handoff.
- Old presentation during a new segment.
- Immediate, delayed, duplicate, stale and missing EOS.
- Cancellation during each blocking worker operation.
- Stop followed immediately by another session.

## 7.5 Device evidence hierarchy

| Claim | Minimum evidence |
|---|---|
| File contains Dolby Vision | Parsed original configuration and verified media identity |
| DV metadata preserved | Elementary-stream inspection before and after required framing conversion |
| DV signalled | Actual Load/HDR payload and observed ABI outcome |
| Output advancing | Fresh firmware presentation callbacks with qualified stream accounting |
| Visible video on panel | Independent panel observation |
| Dolby Vision display mode | Independent display-mode evidence for that profile, layout, firmware and output setup |
| FEL contribution | Enhancement-sensitive reference comparison |
| Original audio submitted | Selected source stream, effective wire declaration and accepted packets |
| Receiver passthrough | Independent sink/receiver evidence for the actual output chain |
| Audible output | Independent listening or appropriate measurement |
| A/V sync | Independent timing measurement using a known synchronization fixture |
| Subtitle placement | Timed GLES capture and physical viewing where appropriate |
| Durable progress | Successful write disposition followed by installed-process relaunch/reboot verification |

For each device run archive:

- Commit and packaged ELF SHA-256.
- Fixture identity and unique run ID.
- Model, firmware, platform code and output configuration.
- Raw immutable snapshots and ordered callback records.
- Expected/inventory/selected/wire route information.
- Commands, timing, queue and refusal evidence.
- Terminal outcome and teardown.
- Machine verdict and exact failure reason.
- Independent observations when available.

An HTTP qualification run may use an independently verified immutable server manifest, resource validator and transfer evidence. Its device fixture hash remains absent when the device did not compute one.

### Acceptance matrix state

Use the revised direction's statuses:

```text
Unimplemented → Host verified → TV verified → Owner accepted
```

Allow `Unsupported` and `Deferred` with a reason.

Maintain separate rows for transport, actual output mode, enhancement contribution, audible output and synchronization. A firmware callback pass cannot promote the latter rows.

## 7.6 Ready-to-paste independent reviewer prompt

```text
You are an independent adversarial reviewer for Silo Native.

Read the packet brief, applicable revised product direction,
2026-12-13 Astra audit, current integration-base diff, relevant
production callers, tests and submitted evidence.

Do not edit files. Do not trust the implementer's summary.

Review the complete candidate as it will exist after cherry-pick,
including build registration and actual host/ARM target selection.

Find concrete defects in:
1. correctness, ownership and lifetime
2. asynchronous cancellation and stale generations
3. packet conservation, timing and teardown
4. fidelity preservation and exact version/track selection
5. truthful observed state and terminal evidence
6. credential leakage and durable persistence
7. test registration, omitted configurations and fake-green tests
8. production wiring and regressions to existing recovery behavior

Verify that a negative control fails for the intended reason.
Identify tests that pass without exercising the changed production
path. Distinguish host evidence, TV transport evidence, independent
panel/audio evidence and owner acceptance.

For every finding provide file:line, severity, a reproducible
failure sequence, user-visible consequence, smallest correction
and required regression test.

Return exactly:
VERDICT: MERGE / REVISE / BLOCKED
BLOCKERS:
IMPORTANT:
MISSING EVIDENCE:
DEVICE CLAIMS STILL UNVERIFIED:
REQUIRED RE-REVIEW SCOPE:

Do not authorize quality reduction, silent fallback, speculative
capability claims, weakened tests, new suppressions or acceptance
waivers. Do not approve on the strength of green summaries alone.
```

---

# 8. Fleet organization

## Recommended steady-state staffing

| Role | Count | Responsibility |
|---|---:|---|
| Coordinator | 1 | Integration branch, decisions, contracts, merge order, device lease |
| Build owner | 1 | G0, dependency provisioning, build registration and reproducibility |
| Implementers | 12–16 | Independent packets |
| Playback/concurrency reviewers | 2 | Core, adapter, worker, scheduler and recovery |
| UI/platform reviewer | 1 | Frame ownership, input, navigation and rendering |
| Storage/protocol reviewer | 1 | Identity, durability, HTTP and Ether |
| Evidence reviewer | 1 | Gate inventory, fixtures, runner correctness and claims |
| Device operator | 1 | Exclusive TV operation, can be the coordinator |

**Peak useful team size is approximately 19–23 people or agents**, depending on whether the coordinator also operates the TV.

Adding more simultaneous writers to the central files will reduce throughput.

### Review policy

- Routine isolated packet — one independent reviewer.
- Player, concurrency, storage or authentication packet — two reviewers with complementary expertise.
- Production composition or fidelity policy change — two reviewers plus coordinator.
- Milestone closure — fresh whole-tree review against the acceptance matrix.

Reviewers can work across independent packets concurrently. A reviewer who helped implement a packet cannot provide its independent acceptance.

### Coordinator workflow per wave

Before dispatch:

1. Publish the exact base SHA.
2. Publish the file ownership manifest.
3. Freeze the contract revision.
4. Assign required test names and negative controls.
5. Assign device evidence requirements.
6. Reserve dependency and build resources.

While agents work:

1. Answer contract questions centrally.
2. Reject unauthorized shared-file changes immediately.
3. Review the oldest ready packet first.
4. Maintain a queue of reviewed candidates.
5. Keep the next device batch prepared.
6. Record wider changes once per wave in `progress.md`.

At integration:

1. Apply one candidate on the current green integration tip.
2. Add the build owner's registration.
3. Execute the full gate on the resulting commit.
4. Promote that exact commit.
5. Notify dependent agents of the new base.

## When a lane fails

| Failure | Coordinator action |
|---|---|
| Focused test failure | Return to packet owner with complete output |
| Contract incompatible | Freeze affected consumers, resolve once with contract owner, publish a new revision |
| Unexpected overlapping file | Reject commit and have owner remove unrelated edits |
| Clean cherry-pick but semantic regression | Reject candidate, preserve integration tip, return reproduction to owner |
| Flaky concurrency result | Treat as failure until deterministic reproduction or evidence explains the infrastructure defect |
| Device-only failure | Preserve logs, quarantine affected route, assign smallest reproduction |
| Missing dependency | G repairs provisioning. Product code must not silently compile the feature away |
| Reviewer disagreement | Request an independently executable discriminator and rule on the observed result |
| Failed fidelity test | Refuse that route. Never add a hidden lower-quality escape |
| Device unavailable | Continue independent work and retain pending device status |

Do not have multiple agents independently repair the same integration failure.

---

# 9. Codebase-specific parallelism risks

| Risk | Why it is acute here | Exact mitigation |
|---|---|---|
| Header churn | `playback_core.hpp` currently carries routing, configuration, state and orchestration | Freeze session and I/O public value types. Additive changes require owner review |
| Monolithic `main.cpp` | Production, legacy spike, diagnostics and platform bindings coexist | X alone extracts composition. No new standalone feature loop enters `main.cpp` |
| Duplicate player behavior | Spike and normal production already differ in routing and timing | Freeze spike feature development. Port scenarios through the same session |
| Incorrect asynchronous ownership | `PlayerSession` currently borrows a `Demuxer&` | Move creation, use and destruction into one worker. Remove reference-based production construction |
| Hidden FIFO corruption | Current batch swap temporarily removes commands from capacity accounting | Pop a bounded batch under lock, leave remaining commands in order, protect generations |
| Fake command success | Source save results are currently ignored by `ShellRuntime` | Completion remains pending through storage commit. Failed persistence produces failure |
| Stale video after audio switch | Demux has decode-order dedupe and scheduler has reprime behavior that can be bypassed | SW transaction and shared existing helpers. Explicit rejection when ordering is ambiguous |
| Generation drift | Pipeline, session, demux, routes and track changes have different identities | Document mapping once. Never infer one generation from another |
| Invisible UI text | Bitmap glyph subset silently omits unsupported characters | Production shaping and glyph coverage. Rendered URL and metadata tests |
| Opaque playback overlay | Existing screen paint begins with an opaque full-canvas rectangle | Explicit overlay paint mode and alpha-sensitive Mesa tests |
| Renderer test divergence | Host headless shell currently paints the M2 fixture directly | Shared application/controller and active-route paint path |
| CMake races | Root target lists are repeated and optional discovery can omit suites | G owns registration and validates actual case inventory |
| Worktree contention | `run-leak-gate.sh` deletes `build-host` between phases | Exclusive build directories/worktrees per variant. Never run two build variants in the same checkout simultaneously |
| Dependency drift | FFmpeg/libass are generated local artifacts outside Git | Provision validated read-only dependency artifacts per architecture and fingerprint |
| Generated-file pollution | Python bytecode is already tracked and modified in the active storage worktree | Set `PYTHONDONTWRITEBYTECODE=1` in development scripts and reject unrelated tracked changes |
| Fixture drift | Multiple agents may regenerate shared spike fixtures | FX owns new deterministic fixtures. Preserve original controls |
| False device attribution | Historical positive results belong to a different binary and configuration | Match commit, ELF, fixture, device, topology and run ID |
| Unverified QA isolation | Production currently examines staged configuration independently from the app-dir gate | X and PK enforce launch and packaging gates, including the keymask override path |
| Documentation drift | Generated OpenWiki currently describes some superseded behavior | Coordinator updates authoritative docs and verifies a completed regeneration run |

## Build capacity

I would start with:

- Four simultaneous ordinary host builds.
- Two simultaneous ARM builds.
- One active sanitizer/leak build per available suitably provisioned runner.
- One exclusive integration gate execution.
- One TV operation.

Adjust using observed memory and execution times.

Share compiler cache where appropriate, but never share mutable build directories, test temporary directories, device staging paths or dependency build output directories.

`tools/build-ffmpeg.sh` is a provisioning operation. Do not let thirteen agents concurrently rebuild the same dependency tree.

### The integration throughput constraint

If `G` is the measured duration of a complete integration gate and `N` is the number of independent commits:

```text
minimum serialized integration time ≈ N × G
```

No number of additional implementers eliminates that cost.

Measure the first three gates. If integration becomes the limiting factor, give each independent owner a complete reviewable capability commit. Avoid creating five separately gated commits for a single small feature.

Run candidate validation concurrently on isolated runners, but continue to gate each resulting integration commit.

---

# 10. Wave 1 — ready-to-paste task briefs

Dispatch the following immediately.

The build owner begins G0 concurrently. The thirteen feature agents can start source and test work against `895d407`, then consume the approved build-registration mechanism when ready.

## Common preamble for all agents

Paste this before each individual brief.

```text
Repository: Silo Native, C++20, LG webOS, Starfish BUFFERSTREAM.
Base: 895d407a787b2c13bc4a1d6605b866e98e40d395.

Read AGENTS.md, the revised product direction, the M3 roadmap,
the 2026-12-13 Astra end-to-end audit and the existing source/tests
relevant to this packet.

Your ownership list is exhaustive. Do not edit any other tracked
files. In particular do not edit CMakeLists.txt, main.cpp, shared
headers, progress.md, docs, existing fixtures or generated files
unless explicitly included in your packet.

Use a separate worktree. Preserve existing behavior and tests.
No quality demotion, silent fallback, invented observations,
weakened assertions, skipped required tests or new suppressions.

Write regression tests that exercise the shipped implementation.
Demonstrate a negative control. Run focused tests and available full
gates. Preserve complete failure output. State exactly what was
executed, what failed and what remains unverified.

Return one reviewable feature commit plus:
- changed-file manifest
- required CMake source/target/dependency registrations
- API summary and dependent integration instructions
- test names and actual results
- negative-control evidence
- unresolved risks and device qualification requirements

Do not claim TV behavior from host tests. Do not operate the TV.
Do not modify another lane to make your implementation work.
Report interface issues to the coordinator.
```

---

## G0 — build owner

```text
GOAL
Make green builds meaningful and reproducible before the fleet
starts landing new production sources.

OWN
CMakeLists.txt
cmake/*
tools/host-build.sh
tools/run-leak-gate.sh
tools/build-ffmpeg.sh
tools/check_gate_inventory.py

DELIVER
Consolidate repeated source registration across silo, unit and
silo_shell_golden. Correct unconditional playback_core.cpp linkage
when media dependencies are absent.

Add an explicit full qualification profile requiring FFmpeg,
libcurl, libass and the applicable existing media test families.
Preserve an explicitly selectable minimal host build.

Provide a worktree-local registration mechanism for agents to
compile new sources/tests without modifying tracked root CMake.
Keep permanent registrations exclusively build-owner controlled.

Ensure leak-gate and sanitizer invocations retain the qualification
profile. Record actual doctest inventory and CTest inventory.

TESTS
Full host configuration and tests.
Minimal host configuration and build.
Missing FFmpeg, curl and libass negative configuration controls.
Deliberately omitted media test-family detection.
ARM Release configure/build and artifact inspection.
Existing M2 goldens and optional Mesa configuration.

ACCEPTANCE
Full qualification cannot succeed with missing required media
dependencies or missing expected player tests.
Minimal host builds successfully.
No weakened test registration, sanitizer or cross requirements.
Return the exact build registration procedure to the coordinator.
```

## S — finish the running storage lane

```text
GOAL
Finish durable storage, stable identity and shared redaction.

OWN
src/media/library_store.hpp
src/media/library_store.cpp
src/media/sources_model.hpp
src/media/sources_model.cpp
src/media/json_store.hpp
src/media/json_store.cpp
src/media/state_directory.hpp
src/media/state_directory.cpp
src/media/redact.hpp
src/media/redact.cpp
tests/unit/test_library_store.cpp
tests/unit/test_sources_model.cpp
tests/unit/test_json_store.cpp
tests/unit/test_state_directory.cpp
tests/unit/test_redact.cpp

CONTRACT
Preserve the draft StoreStatus, StateDirectory,
readJsonStore(), writeJsonStoreAtomic(), mediaIdentity(),
redactUri(), redactText() and LibraryStore::checkpoint() APIs
where compatible with correctness.

DELIVER
Atomic same-directory writes. Private validated directory.
Distinct absent, inaccessible, corrupt, unsupported-schema,
write-failed and durability-uncertain outcomes.
Reject malformed and out-of-range values.
Block accidental overwrite of an unreadable store.
Stable media identity separate from playable URI.
Credential-safe redaction, including signed URL and error paths.
Explicit session-only state if no durable location is established.

TESTS
Short write, EINTR, permission failure, full disk, failed rename,
failed directory synchronization, corrupt input, invalid schema,
duplicate identity, watched retirement, backward observed progress,
unknown position and credential sentinel cases.

ACCEPTANCE
No durable success before all required operations complete.
Post-rename failure is reported as durability-uncertain where
applicable. No invented network identity. No URL-based permanent
identity. Tests prove failed writes preserve recoverability.

Exclude your draft CMakeLists.txt and Python bytecode changes.
Submit registration requirements separately.
Installed-app storage survival remains a device gate.
```

## I1 — asynchronous I/O contract and handoff

```text
GOAL
Create the bounded media worker handoff used by PlaybackCore.

OWN
src/player/media_io.hpp
src/player/io_handoff.hpp
src/player/io_handoff.cpp
tests/unit/test_io_handoff.cpp

CONTRACT
Define the coordinator-approved AttemptKey, OpenedMedia,
IoSelection, IoPacket, IoEvent and MediaIo interface.
Consume existing StreamInfo, Chapter, Packet, StreamKind and
QueueLimits. Do not edit their headers.

DELIVER
Separate bounded audio/video packet transfer with byte and packet
limits, independent control delivery, immutable address-stable
payloads, sequence ordering and generation invalidation.
Cancellation and close must wake blocked producers.
EOF must identify the final produced sequence and cannot let a
consumer finish ahead of outstanding packets.

TESTS
m3 io handoff retains refused packets
m3 io handoff bounds packets and bytes
m3 io handoff preserves fifo under pressure
m3 io cancellation wakes full queues
m3 io stale attempts cannot deliver
m3 io eof cannot overtake selected packets
m3 io close acknowledgement survives cancellation

ACCEPTANCE
Deterministic concurrent tests and TSan clean.
No unbounded queue, no polling spin, no detached thread,
no synchronous frame-thread wait and no second packet type.
Publish the contract header for consumers immediately after review.
```

## N — HTTP range cancellation

```text
GOAL
Make RangeAvio safe for cancellable production media.

OWN
src/player/range_avio.hpp
src/player/range_avio.cpp
tests/unit/test_range_avio.cpp

CONTRACT
Preserve existing open(url,error) callers.
Add overload or setter accepting a C++20 std::stop_token.
Expose cancellation distinctly from EOF and transport failure.

DELIVER
Cancellation during probe and every subsequent transfer.
Strict overflow-safe Content-Range parsing and requested-window
validation. Detect inconsistent totals and changed resource identity
when validators are available. Reset response metadata correctly
across redirects. Preserve protocol restrictions and response cap.
Never echo signed URLs or credentials through curl error strings.

TESTS
range-avio cancellation during initial response
range-avio cancellation during body transfer
range-avio cancellation during seek refill
range-avio changed etag or total
range-avio malformed and overflowing content range
range-avio truncated body
range-avio large 200 refusal remains bounded
range-avio redirect metadata isolation
range-avio error redaction

Use real loopback HTTP behavior and synchronization barriers.

ACCEPTANCE
No whole-response fallback. Bounded memory. No stale successful
read after cancellation. Existing redirect/seek/404 tests retained.
Document the remaining on-device DNS resolver qualification.
```

## R — exact source version resolution

```text
GOAL
Eliminate automatic substitution of media versions.

OWN
src/media/media_source.hpp
src/media/source_resolver.cpp
tests/unit/test_media_source.cpp

CONTRACT
Extend MediaSource, MediaItem and PlaybackRequest with stable
source/item/version identity while preserving existing aggregate
initialization compatibility where practical.

Expose:
SourceResolver::resolve(const MediaItem&, std::string_view versionId)

DELIVER
Resolve the exact requested version or return an explicit failure.
Do not select the next available source.
Distinguish unsupported schemes from Ether where appropriate.
Keep local probing and HTTP attempt validation compatible with
existing callers. Do not perform network discovery in resolve().
Separate the resource URI from identity.

TESTS
Replace the existing test that requires first-available resolution.
Add exact requested version, missing version, unavailable version,
duplicate ID, different cuts sharing a title, expired URL with
stable version identity and unsupported scheme cases.

ACCEPTANCE
A requested unavailable version can never resolve to another cut.
An unspecified multi-version selection requires a user decision.
No URL hashing as permanent network identity.
No edits to LibraryStore, PlayerSession or UI.
```

## B — bitstream fidelity regression coverage

```text
GOAL
Prove metadata preservation across conversion and seek resets.

OWN
src/player/bitstream.hpp
src/player/bitstream.cpp
tests/unit/test_bitstream.cpp

CONTRACT
Consume existing Packet and AnnexBConverter interfaces.
Keep production defaults metadata-preserving.

DELIVER
Verify HDR10+ dynamic SEI, Dolby Vision RPU and enhancement-layer
NAL preservation through relevant conversion and reset paths.
Strengthen failure handling where a malformed conversion could
otherwise silently produce incomplete elementary data.

TESTS
annexb preserves hdr10plus after reset
annexb preserves mixed sei payloads
annexb preserves dolby vision rpu and enhancement nals
annexb rejects malformed input without partial success
annexb conversion retains packet identity and timestamps

Include independent expected NAL inventory or byte-content checks.
Use the real HDR10+ fixture and valid synthetic controls where needed.

ACCEPTANCE
No ordinary conversion operation strips dynamic metadata.
Reset preserves policy and output correctness.
Malformed processing fails explicitly.
State which DV cases are synthetic and which use real media.
Do not claim panel mode or FEL reconstruction.
```

## T1 — independent playback test infrastructure

```text
GOAL
Build deterministic adversarial playback test support.

OWN
tests/support/virtual_clock.hpp
tests/support/scripted_pipeline.hpp
tests/support/packet_ledger.hpp
tests/unit/test_scripted_pipeline.cpp

CONTRACT
Implement the existing player::PipelineAdapter interface.
Consume existing PipelineStats, CallbackDispatch, EosTracker,
SeekSetup and Packet machinery where appropriate.
Do not edit production code.

DELIVER
Virtual monotonic clock with arbitrary epochs.
Scripted Load, Play, pause, Feed, flush, seek, EOS and unload.
Independent event delivery, including delayed, missing, duplicated,
stale and inline callbacks.
Packet ledger for stream, segment, sequence, payload hash,
attempt, refusal, acceptance and explicit discard.

TESTS
scripted adapter accepts feed without presentation
scripted adapter playing callback before play return
scripted adapter duplicate load and eos
scripted adapter stale registration
scripted adapter rejected head byte identity
scripted clock deterministic replay

ACCEPTANCE
Accepted Feed never automatically creates a frame.
EOS never automatically settles unless scripted.
The oracle is independent of PlaybackCore's own counters.
Tests establish that deliberate evidence corruption is detected.
No new production abstraction.
```

## A — Starfish adapter honesty and teardown

```text
GOAL
Establish unambiguous transport evidence and exactly-once teardown.

OWN
src/player/pipeline_adapter.hpp
src/player/pipeline_adapter.cpp
src/player/starfish_pipeline.cpp
tests/unit/test_pipeline_contract.cpp

CONTRACT
Preserve current PipelineAdapter callers during migration.
Add an incremental begin-unload / poll-unload result contract.
Keep existing callback registration and dispatch protections.

DELIVER
Replace substring Feed response classification with validation of
observed supported response forms. Unknown and malformed results
fail explicitly. If a necessary successful form has not been
observed, report the exact device evidence required.

Separate Play ABI acceptance from PLAYING observation and current
transport. Prevent simultaneous duplicate initial Play dispatch.
Ensure repeated stop, explicit unload and destructor cleanup cannot
invoke firmware Unload multiple times for one successful Load.
Keep callback lifetimes safe through timeout and destruction.

TESTS
pipeline response rejects NotOk and malformed success
pipeline inline playing cannot prove accepted play
pipeline duplicate load does not double play
pipeline repeated stop unloads once
pipeline late callback cannot complete a newer teardown
pipeline unload timeout retains safe callback ownership

ACCEPTANCE
No ABI operation while holding the stats mutex.
No weakened callback registry or EOS fencing.
No blocking sleep-based fake asynchronous unload.
Preserve current callers until C migrates.
Actual webOS ABI behavior remains device-qualified separately.
```

## Q1 — command FIFO correctness

```text
GOAL
Make ShellRuntime command admission, ordering and results correct.

OWN
src/platform/shell_runtime.hpp
src/platform/shell_runtime.cpp
tests/unit/test_shell_debug.cpp

CONTRACT
Retain submit(), completion(), enqueue() and step() entry points.
Extend command results with Pending, Executing and Failed as needed.
Expose request identity and synchronized route/attempt generations
for the production controller integration.

DELIVER
One bounded FIFO with ordered sequence assignment.
Reserve Back/Stop capacity without mutating admitted commands.
Preserve FIFO while commands are submitted during step().
Remove dead auxiliary queue paths.
Bound command count, payload byte total and per-frame work.
Use 16 ordinary commands or 2 ms of work per frame.
Synchronize generation publication.
Preserve pending result visibility, bounded terminal history,
expiry and shutdown cancellation.
Cancel unconsumed pending opens on Back.

TESTS
m3 command pending is not expired
m3 deferred commands precede concurrent admission
m3 admission cannot exceed bounded capacity
m3 back reserve preserves other command identity
m3 enter back cancels same-batch open
m3 route changes cancel stale commands
m3 concurrent generation access is race free
m3 completion expiry and shutdown

ACCEPTANCE
TSan clean. No mutex held while applying callbacks.
Every admitted ID has one accountable lifecycle.
A command cannot affect a later attempt unexpectedly.
Do not edit debug_server or main.cpp.
```

## H — debug admission and polling contract

```text
GOAL
Make authenticated debug commands accurately observable.

OWN
src/platform/debug_server.hpp
src/platform/debug_server.cpp
tests/unit/test_debugapi_gating.cpp
tests/unit/test_debug_commands.cpp

CONTRACT
Reuse the existing Server::CommandAck concept.
Preserve existing bool key-handler compatibility during migration.
Provide an ID-bearing admission handler for production wiring.

DELIVER
POST /input returns HTTP 200 with queued=true and a command ID
when using the production admission handler.
POST /sources returns HTTP 202 on admission.
GET /commands/{id} exposes pending and terminal results.
Validate all input types, reject ambiguous add/remove payloads,
bound request payloads and reject invalid numeric command IDs.
Preserve authentication and inert-by-default behavior.

TESTS
Real loopback HTTP:
input admission returns id
source admission is not execution
pending result is queryable
invalid command id and ambiguous source body
queue saturation returns 503
unauthenticated requests return 401
disconnect does not cancel application execution
shutdown remains safe under concurrent requests

ACCEPTANCE
HTTP handlers operate on callbacks and immutable snapshots only.
No direct reference to UI models, PlayerSession or Demuxer.
No secret-bearing values appear in errors or logs.
Do not implement another command queue.
```

## X1 — QA launch isolation

```text
GOAL
Prevent normal installed playback from being controlled by stale
or untrusted QA staging configuration.

OWN
src/main.cpp
src/platform/qa_launch.hpp
src/platform/qa_launch.cpp
tests/unit/test_qa_launch.cpp

CONTRACT
Extract a pure, testable launch decision and trusted staging policy.
Preserve the existing reference spike for deliberate qualification.

DELIVER
Require the trusted app-directory QA gate before consulting staged
mode, identity, URL, DV-off, fixture or other scenario inputs.
Unknown modes fail explicitly.
Separate normal launch from qualification launch.
Avoid treating chmod on the staging directory as proof of trust.
Validate relevant paths and reject inappropriate staging types.
Identify outstanding Surface keymask behavior for V to consume
through the agreed launch policy.

TESTS
production ignores staged spike enabled
production ignores staged mode and identity
qa requires trusted gate
qa rejects unknown scenario
qa refuses missing or unsuitable fixture
ordinary startup remains independent of Ether and QA files

ACCEPTANCE
An old QA staging directory alone cannot enable spike playback.
No new independent playback scenario is added to main.cpp.
No changes to storage, command queue, shell or adapter internals.
Report the exact remaining device checks.
```

## V1 — playback plane and capture integrity

```text
GOAL
Guarantee capture and presentation use the same intended playback
frame without an accidental hello or opaque shell redraw.

OWN
src/platform/surface.hpp
src/platform/surface.cpp
src/platform/gles_shell.hpp
src/platform/gles_shell.cpp
tests/unit/test_playback_capture.cpp
tests/unit/playback_golden_driver.cpp

CONTRACT
Preserve renderFrame(), renderFrame(paint),
renderFramePlayback(), captureFramePNG() and presentFrame().
Prepare a bounded overlay-only compositing entry for later HUD work.

DELIVER
Capture the already-rendered frame before swap.
Do not call the generic hello-render path during playback capture.
Establish explicit valid GLES state for overlay drawing, including
vertex attribute enables, blending, texture unit and draw ordering.
Keep transparent untouched playback regions.
Remove ordinary production dependence on shared /tmp keymask
configuration in coordination with the trusted launch policy.

TESTS
Mesa playback transparent clear
playback capture does not draw hello texture
capture with subtitle and without subtitle
capture does not change the presented frame
shell playback shell transition restores expected paint
existing M2 goldens remain unchanged

ACCEPTANCE
Software/Mesa evidence checks alpha and intentional overlay pixels.
No inference about visibility of the underlying Starfish video.
Actual panel composition and TV GPU behavior remain pending.
```

## U — remote text entry

```text
GOAL
Deliver a reusable D-pad text entry component for Sources and Search.

OWN
src/ui/text_entry.hpp
src/ui/text_entry.cpp
tests/unit/test_text_entry.cpp

CONTRACT
Consume ui::Element, FocusGraph, FocusController, RemoteKey and
FrameTime. Expose a concrete TextEntry with root(), focusedId(),
handleKey(), value() and takeSubmission().
Use a local result enum until the shared ScreenAction contract lands.

DELIVER
Remote-only input, lowercase, uppercase, digits, URL punctuation,
cursor movement, insertion, deletion, clear, submit and cancel.
Bound input length and handle invalid UTF-8 safely.
Avoid writing sensitive input into debug-visible text, identifiers
or logs. Provide masked presentation for sensitive portions.

TESTS
text entry types complete https url using remote
text entry preserves case and encoded characters
text entry inserts and deletes at cursor
text entry cancel discards changes
text entry focus has no traps
text entry length and invalid input bounds
text entry sensitive values excluded from public tree

ACCEPTANCE
All essential controls reachable with arrows, Enter and Back.
Exactly one visible focus target.
No ShellRuntime, SourcesScreen, shared element or font edits.
Report required glyph coverage to the typography owner.
```

## E1 — qualification runner and HTTP identity

```text
GOAL
Extend the existing authoritative TV runner to support truthful
network fixture identification and shared-core evidence.

OWN
tools/tv_run.py
tools/range_server.py
tests/tools/test_tv_identity.py

CONTRACT
Preserve existing tv_run.py --self-test and artifact validation.
Introduce an explicit network identity mode separate from the
existing device-observed local fixture hash requirement.

DELIVER
Immutable test-server manifest with fixture SHA-256, byte length,
resource validator and request/transfer evidence.
Range server should stream bounded file intervals rather than
preload arbitrary large test media.
Separate device-observed, staged and independently server-verified
identity fields. Preserve exact run ID, ELF identity, selected
stream, EOS request/generation and teardown checks.
Support archived evidence for expected cancellation and refusal.

TESTS
Existing full runner self-test.
Wrong ELF, wrong fixture, stale run ID, changed server resource,
missing validator/manifest evidence, bad range transcript,
wrong-request EOS, duplicate terminal evidence, post-terminal error
and cancellation misclassified as natural completion.

ACCEPTANCE
No legacy success check weakened.
A device hash not computed by the device stays null.
Malformed and incomplete evidence cannot become an ok verdict.
Emit a machine-readable precise failure reason.
Do not operate the TV or edit production source.
```

---

# 11. Milestone release criteria

## M3 closure

Require this workflow without debug commands, staging files or Ether:

```text
Cold launch
→ Add local file or type HTTP URL with remote
→ Open exact media version
→ Explicit audio choice if required
→ Observe actual playback
→ Pause and resume
→ Seek forward and backward
→ Switch supported audio
→ Enable and disable subtitles
→ Stop
→ Return to originating item and scroll position
→ Relaunch
→ Resume from Continue Watching
→ Reach natural completion
→ Verify watched retirement
```

Also require:

- Visible Back acknowledgement within 100 ms during deliberately stalled media I/O.
- Successful cancellation at open, probe, read, seek and queue saturation.
- No stale Load after cancellation.
- Full session and terminal evidence.
- Verified installed-process persistence and relaunch.
- No silent audio or video quality changes.
- Matched M1 recovery controls on the shared engine.
- Explicit disposition of device-dependent unknowns.

## M4 closure

Require an actual mixed library with at least 1,000 test items, real source scanning, bounded artwork memory, remote search, explicit versions, series, offline recovery and exact resume/restoration across restart.

## M5 closure

Require optional account setup, exact original resource resolution, isolated accounts and progress, expired-link recovery and fully usable standalone viewing during Ether failure.

## M6 closure

Require the agreed media and output matrix, supported advanced controls, preserved metadata and independently justified output claims.

## M7 closure

Require release-artifact verification, installation and rollback evidence, lifecycle recovery, repeated sessions, continuous soak, measured latency and memory behavior, accessibility review and acceptance-matrix reconciliation.

The repository already has `.github/workflows/openwiki-update.yml` with scheduled and manual generation. Its update step can produce partial results prior to propagating failure. The coordinator must verify the completed run and resulting changes before relying on refreshed pages. I inspected the configuration but did not verify remote workflow history.

---

# Final recommendation

**Start G0 and the thirteen Wave 1 packets now.**

Protect these four constraints throughout the fleet run:

1. **One writer per production boundary.**
2. **One production player shared by standalone playback, library, Ether and QA.**
3. **One independently validated evidence chain per claimed capability.**
4. **One serialized integration branch and one exclusive device queue.**

The greatest immediate acceleration will come from completing asynchronous media ownership, repairing the command and teardown boundaries, and exercising the production controller headlessly.

Once those are stable, the library screens, artwork, metadata, optional Ether services and advanced playback facilities become genuinely parallel work.

I would pursue a fully implemented release candidate while the owner is offline. I would leave owner acceptance, unobserved hardware fidelity claims and any proposed quality compromise explicitly unresolved.
