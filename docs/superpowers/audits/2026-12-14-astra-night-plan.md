# Night plan — get to a daily-driver candidate

**Six waves, 370 minutes of execution, 50 minutes of contingency. Three lanes maximum. Four device batches, with the third expendable.**

The critical path is **trustworthy playback → remote control → chapters and resume → tracks and subtitles → browsing → measured qualification**.

I would spend the first three hours making the standalone player genuinely usable. Ether must earn its place in the remaining time without destabilizing that path.

I've inspected `2ae85df`, the new product direction, and the QA ledger. There are several additional blockers worth scheduling.

## 0. Ground rules for the night

Three lanes throughout, with responsibilities reassigned at wave boundaries.

| Lane | Responsibility | Exclusive ownership |
|---|---|---|
| **P — Platform** | Application, integration, remote, rendering submission, diagnostics and device qualification | `src/main.cpp`, `src/ui/shell.*`, `src/platform/application.*`, `src/platform/shell_runtime.*`, `CMakeLists.txt` |
| **M — Media** | Playback correctness, session lifecycle, track transactions and media I/O | Assigned `src/player/` and `src/media/` files per wave |
| **V — Viewer** | Viewer-facing components, typography, subtitle rendering, catalog screens | Assigned UI, renderer and supporting files per wave |

Each lane owns the corresponding unit tests for its files. P registers new compilation units and tests in CMake. No lane edits another lane's published header during a wave.

### Merge gate after every wave

1. Merge the three lanes.
2. Run `python3 tools/check_test_inventory.py`.
3. Run `SILO_BUILD_JOBS=2 tools/host-build.sh`.
4. Run the wave's targeted adversarial QA cases.
5. Reconfigure the SDK Release build and cross-build with `--parallel 2`.
6. Commit the green checkpoint. Revert an incomplete lane if it threatens the checkpoint.

Use the existing qualified build profile. Serialize all builds, including QA and cross builds.

**Fix the QA runner immediately.** `tools/qa-run.sh` currently executes `qa_tests ... || true`. Its exit status cannot certify a passing test. Preserve the full output, propagate the doctest exit status, and verify that the expected cases actually ran. Also resolve the mismatch between its forwarded doctest arguments and `host-build.sh`'s ctest arguments.

Do not require every historical adversarial finding to pass before every wave. Require the named regressions for that wave, plus no regression in existing green tests.

---

# 1. Execution schedule

| Wave | Elapsed | Minutes | Deliverable | Device |
|---|---:|---:|---|---|
| 1 — Trust | 00:00–01:00 | 60 | Reliable seeks, resource continuity, usable remote | A |
| 2 — Control | 01:00–02:00 | 60 | Shared Application, chapter and resume contracts, real text renderer | |
| 3 — Watch | 02:00–03:05 | 65 | Finished standalone viewing loop | B |
| 4 — Choose | 03:05–04:10 | 65 | Audio switching and subtitle engine | |
| 5 — Discover | 04:10–05:10 | 60 | Integrated subtitles, Home, Ether catalog and Detail components | C, optional |
| 6 — Qualify | 05:10–06:10 | 60 | Browsing integration, performance and release fixes | D |
| Reserve | 06:10–07:00 | 50 | Device-specific repairs, final gates and evidence | |

Times include integration. Prepare fixtures and device scripts while lanes work. Never start three independent build jobs.

All new interfaces and test names below are proposed implementation contracts. Existing QA cases are identified by their actual names or finding IDs.

---

# Wave 1 — Trust

**Goal:** eliminate known ways to play the wrong bytes, lose a seek, or make the player uncontrollable.

### P — Make production playback remotely controllable

**Own**

```text
src/main.cpp
src/platform/application.{hpp,cpp}        new
src/platform/shell_runtime.*
src/platform/debug_server.*
src/platform/headless_shell.*
tools/qa-run.sh
tools/tv_assert_player.py
tests/unit/test_application.cpp          new
```

Start X2 now. Extract the frame-owned input and playback controller boundary first. Leave the legacy spike machinery where it is for this wave.

There is a concrete blocker at `src/main.cpp:1106`. The debug API currently records a rejected command whenever the player owns the surface. Physical input follows a separate atomic-intent path. Consequently the existing successful playback probe does not establish remote controllability during playback.

Unify these paths. Every physical and debug key enters the same bounded FIFO. Apply player keys through the existing `PlayerHud`, initially with the existing overlay paint path.

**Publish for W2**

```cpp
class Application {
public:
    CommandAck submit(const AppCommand&);
    CommandResult completion(uint64_t id) const;
    void step(ui::FrameTime now, const WindowState&);
    const AppSnapshot& snapshot() const;
    const ui::PlayerHud* hud() const;
};
```

`AppCommand` initially carries `Key`, `AddSource`, `RemoveSource`. Keep the existing command IDs, route generation, reserved Back capacity, completion retention and redaction rules.

`WindowState` is a platform-provided value containing readiness and exported window ID. Application contains no Wayland or EGL calls.

**Acceptance**

- `test_application.cpp` — `physical and debug keys share one command order`
- `Back cancels an open awaiting the exported window`
- `Back cancels probing and cannot reopen on a late result`
- `player Enter reaches HUD and transport`
- `terminal evidence survives return to Sources`
- `test_debug_commands.cpp` remains green.

### M — Repair transport and seek correctness

**Own**

```text
src/player/playback_core.*
src/player/pipeline_adapter.*
src/player/starfish_pipeline.cpp
src/player/packet_queue.*
tests/support/scripted_pipeline.hpp
tests/unit/test_playback_core.cpp
tests/unit/test_pipeline_contract.cpp
```

Fix **F002, F010 and F014** together.

- **F002:** add the genuine PLAYING callback counter. Increment inside the accepted callback dispatcher. Remove `HasPlayingCallbacks` and its zero-valued compatibility fallback from `playback_core.cpp`. Capture the baseline **before** calling resume Play so an inline callback counts.
- **F010:** treat an exact repeat seek to the already verified current position as a no-op. For real seeks, qualify landing using fresh segment evidence even when the new PTS equals an earlier PTS.
- **F014:** eliminate the unconditional post-seek drain in `discardHandedOff()`. It currently consumes packets the new segment may already have produced. Reject stale keys at consumption and preserve matching packets.

Preserve accepted-Play feeding and independent observed-PLAYING evidence.

**Publish**

```cpp
// PipelineStats
uint64_t playingCallbacks = 0;

// CoreSnapshot
uint64_t resumeCallbackBase = 0;
bool resumePending = false;
```

The callback counter belongs to the active load registration. Stale callbacks cannot increment it.

**Acceptance**

Run the actual QA cases:

- `QA Play can resume a seek made while paused`
- `QA repeating a chapter jump at its exact start cannot time out`
- `QA a cached seek keeps the first keyframe of the new segment`
- `QA startup can reach PLAYING when the callback needs the first Feed`

Add negative tests for accepted resume without a fresh callback, stale registration callback, and refused resume.

### V — Close the resource and chapter integrity holes

**Own**

```text
src/player/range_avio.*
src/player/demuxer.*
src/player/chapter_navigation.*
src/media/redact.*
tests/unit/test_range_avio.cpp
tests/unit/test_demuxer.cpp
tests/unit/test_chapter_navigation.cpp
tests/unit/test_redact.cpp
tools/range_server.py
```

Fix **F004, F006 and F013**.

- Pin resource identity from the first validated response. Compare the next response against the prior committed identity before adopting any new metadata.
- For tonight, refuse a changed effective resource path or origin across range requests. A late validator cannot establish continuity retroactively.
- Use checked FFmpeg rational rescaling for both chapter start and end. Reject invalid time bases and unrepresentable timestamps.
- Define `isCurrent(i, position)` as `currentIndex(position) == i`. Keep landing tolerance separate from the current-chapter marker.
- Fix signed-query redaction around parentheses.
- Extend the fixture server to serve several named files, stable strong ETags, and deterministic changed-resource responses. Avoid loading entire feature-length fixtures into RAM.

**Publish**

```cpp
// RangeAvio and Demuxer
std::string resourceIdentity() const;

// ChapterNavigation
bool isCurrent(int index, int64_t observedNs) const;
```

The network identity is an opaque digest of stable resource information established at open. Include resource scope, strong validator and length when available. Return empty for insufficient identity. Never persist credentials as identity.

**Acceptance**

- `QA a late ETag cannot authorize a different redirect target on seek`
- `QA signed query after a movie year stays private in error text`
- `QA Matroska chapter selection skips the full minute of credits`
- One and only one chapter is current at 55, 59.999, 60 and 60.001 seconds.
- UBSan clean on the chapter fixture and long-duration boundary cases.

The existing `test_chapter_navigation.cpp:197–198` explicitly expects two current chapters. Replace that contradictory expectation with the unique-marker contract.

**Wave exit:** device batch A. If the desktop is unavailable, proceed through W2 and combine A and B.

---

# Wave 2 — Control

**Goal:** complete the platform-neutral controller, publish the opened media inventory, and build the production text path.

### P — Finish the functional portion of X2

**Own**

```text
src/platform/application.*
src/platform/shell_runtime.*
src/platform/headless_shell.*
src/platform/playback_evidence.*
src/platform/frame_metrics.*              new
src/main.cpp
src/media/library_store.*
src/media/state_worker.*
tests/unit/test_application.cpp
tests/unit/test_library_store.cpp
tests/unit/test_state_worker.cpp
```

Move session creation, window timeout, open cancellation, tick, terminal retention, state result processing and progress policy into `Application`.

Two source-level findings matter here.

- `main.cpp` calls `stateWorker.load()` but never polls the resulting library snapshot.
- `mediaIdentity(uri)` returns empty for HTTP without a supplied network identity. The current production resume lookup and checkpoint path therefore cannot establish HTTP resume.

Use a single state owner for source mutations and library writes. Eliminate synchronous source persistence from the production frame path.

Fix F017. A verified unfinished replay clears an old watched state even when duration is unknown.

Introduce durable track preferences now so the later media lane has a destination for accepted choices.

**Publish**

```cpp
struct TrackPreferences {
    std::optional<TrackFingerprint> audio;
    std::optional<TrackFingerprint> subtitle;
    bool subtitlesOff = false;
};

struct ResumeOffer {
    int64_t positionNs;
    std::optional<int64_t> durationNs;
};

std::optional<ResumeOffer> resumeOffer() const;
bool resolveResume(ResumeDecision choice);
StateRequestId saveTrackPreferences(TrackPreferenceUpdate);
```

`ResumeDecision` is `Resume`, `StartOver`, `Cancel`.

Use a fingerprint containing stable stream attributes and disambiguation within the same resource. Raw stream index alone is insufficient across a changed resource.

Implement the frame measurements described below now. Collect a baseline before optimizing.

**Acceptance**

- `QA an unfinished replay with unknown duration returns to Continue Watching`
- `checkpoint is invisible until its state result commits`
- `completion dominates late checkpoint`
- `session-only operation never claims durability`
- `back during every opening stage ignores stale completion`
- Headless Application runs the same controller with a scripted pipeline factory.

### M — Publish metadata and make the pre-play decision possible

**Own**

```text
src/player/media_io.hpp
src/player/media_io_worker.*
src/media/player_session.*
src/player/playback_core.*
tests/unit/test_async_session.cpp
tests/unit/test_player_session.cpp
tests/unit/test_media_io_worker.cpp
```

Carry W1's resource identity into `OpenedMedia`. Build `ChapterNavigation` once from the immutable inventory.

Introduce a decision point after the asynchronous probe, before starting the pipeline. This permits identity validation, resume selection and initial audio choice without opening the resource twice.

**Publish**

```cpp
// OpenedMedia
std::string resourceIdentity;

// PlayerSession
std::shared_ptr<const player::OpenedMedia> inventory() const;
const player::ChapterNavigation* chapters() const;

bool continueOpen(int64_t startNs, int audioIndex = -1);
bool seekChapter(int index);
```

Add `SessionPhase::AwaitingStartDecision` with explicit opt-in through `SessionConfig`. Preserve automatic startup for callers that do not request the decision point.

`seekChapter()` delegates to `seekToNs()`.

Use the remaining time to fix **F009**, the audio tail stall. Prove that the scheduler drains the legitimate audio tail while retaining a bounded watchdog for genuine stalls.

**Acceptance**

- `probe can wait for a start decision without feeding`
- `continueOpen uses the original demux attempt`
- `chapter jump preserves the requested and observed positions separately`
- `unknown duration does not invent a timeline`
- `QA a two second music tail drains after the last video frame`

### V — FreeType production renderer and retained HUD

**Own**

```text
src/ui/theme.hpp                         new
src/ui/text_engine.*
src/ui/glyph_atlas.*                    new
src/ui/shell_paint.*
src/ui/player_hud.*
src/ui/chapter_menu.*
src/platform/gles_text.*                new
tests/unit/test_text_engine.cpp
tests/unit/test_player_hud.cpp
tests/unit/test_glyph_atlas.cpp          new
```

One correction to the starting assessment: the existing `TextEngine` provides rasterized coverage, but I cannot find a persistent glyph atlas in the current tree. `renderUtf8()` still calls FreeType for individual glyphs. Implement the cache explicitly.

Use a bounded atlas keyed by font face, pixel size and glyph identity. Build retained glyph runs, cache advance metrics, and prewarm common UI characters and all timeline digits.

The production GLES renderer must consume textured glyph quads directly. Avoid the software path that expands coverage into per-pixel rectangles.

Change HUD update from unconditional `build()` to dirty updates. Rebuild the tree on structural changes only. Update the elapsed label when its displayed second changes and update the progress rectangle in place.

**Publish**

```cpp
struct UiFrame {
    std::span<const PaintRect> rectangles;
    std::span<const GlyphQuad> glyphs;
};

void FramePainter::beginFrame();
void FramePainter::append(const Element&, const PaintContext&);
UiFrame FramePainter::finish();

void PlayerHud::updatePlayback(const HudPlaybackState&, FrameTime);
void PlayerHud::setChapters(
    std::shared_ptr<const player::ChapterNavigation>);
```

Keep frame buffers owned and reused by `FramePainter`. Theme tokens cover canvas margins, spacing, text sizes and colours.

**Acceptance**

- `warm HUD updates allocate zero times`
- `clock digit changes reuse warmed glyphs`
- `unchanged frames perform zero FreeType rasterizations`
- `hidden HUD emits no geometry`
- `chapter list updates its marker without moving focus`
- Existing M2 software goldens remain green.

**Integration trap:** `tests/qa/qa_chapter_seek.cpp` directly includes `chapter_navigation.cpp`. Once `PlayerSession` depends on that implementation, P must add the translation unit to the QA target and remove the direct `.cpp` include in the same integration change.

---

# Wave 3 — Watch

**Goal:** the owner can already use the app tomorrow morning if everything later fails.

### P — Integrate the complete standalone loop

**Own**

```text
src/platform/application.*
src/platform/shell_runtime.*
src/platform/surface.*
src/platform/gles_shell.*
src/platform/playback_evidence.*
src/main.cpp
src/ui/resume_prompt.*                  new
tools/device-batch.sh
tools/tv_assert_player.py
tests/unit/test_application.cpp
tests/unit/test_playback_capture.cpp
```

Consume the W2 interfaces. Wire all normal screens and playback overlays through FreeType. Package a licensed font and its required notices in the IPK. The current device staging script copies no font.

Implement the following flow.

```text
Sources → select link → asynchronous probe
    → validate resource identity
    → Resume from 41:12 / Start over, when eligible
    → select audio, when required
    → play → HUD → chapters → Back → original focused source
```

Use `Surface::renderFramePlayback(...)` for transparent playback overlays. Preserve the current pre-swap capture ordering.

**Resume policy — my decision for tonight**

- Checkpoint every 15 seconds of verified advancing playback, on pause and on user stop.
- Offer resume from 10 seconds onward.
- Retire on confirmed natural completion, or verified progress reaching 95% of a known duration.
- Unknown duration requires confirmed natural completion for retirement.
- Start over requests zero. Replace the old checkpoint when the new attempt produces verified progress.
- A failed seek, cancelled open or speculative position cannot retire or overwrite progress.
- An unknown network identity gets an explicit unavailable/session-only explanation. Never resume against an unverified replacement.

Use the W2 inventory decision to avoid auto-resuming from a URL before its identity is known.

**Publish**

```cpp
// AppSnapshot additions
HudSnapshot hud;
ResumeSnapshot resume;
PersistenceSnapshot persistence;
FontSnapshot font;
FrameMetricsSnapshot performance;
```

**Acceptance**

- Cold launch → add → play → pause → seek → resume → chapter → Back → reopen → resume.
- Repeat after process restart with durable storage.
- Start over reaches the beginning.
- Watched retirement removes Continue Watching eligibility.
- No full-screen opaque shell clear during playback.
- `test_application.cpp` — `Back restores source focus after playback`.

### M — Implement transactional audio switching

**Own**

```text
src/player/playback_core.*
src/player/media_io_worker.*
src/player/media_io.hpp
src/media/player_session.*
src/player/load_payload.*
tests/unit/test_audio_selection.cpp       new
tests/unit/test_playback_core.cpp
```

Promote the useful switching machinery from the spike experience into the production core.

There is already a `MediaIo::select()` and `SwitchReprimeWindow`. The current `selectAttempt()` changes the selection without seeking, and `PlaybackCore::serviceIo()` ignores `SelectCompleted`. Neither is sufficient for live switching.

**Publish**

```cpp
enum class SelectionState {
    Idle, Pending, Applied, Refused, Restoring, Failed
};

struct SelectionResult {
    uint64_t revision;
    int requestedIndex;
    int activeIndex;
    SelectionState state;
    std::string reason;
};

bool PlayerSession::selectAudio(int streamIndex);
const SelectionResult& PlayerSession::audioSelection() const;
```

Transaction rules:

1. Validate the candidate through `planPlaybackRoute`.
2. Snapshot the previous route, verified presentation and pause state.
3. Attempt a same-pipeline switch only for a qualified route.
4. Advance the track revision and coordinate reprime with the producer.
5. Match `SelectCompleted` and require accepted target audio near the reprime position using the existing `SwitchReprimeWindow`.
6. Commit the selected track only after that evidence.
7. On refusal, retain or restore the original working route. If restoration fails, expose a playback error.

For a route requiring pipeline recreation, use a visible switching transition and restore the previous route on failure. Do not spend the wave inventing a firmware capability.

**Acceptance**

- `unsupported selection leaves the active audio unchanged`
- `select acknowledgement without accepted target packets stays pending`
- `old revision packets cannot complete the switch`
- `target packets far ahead cannot prove a switch`
- `failed reprime restores previous audio`
- `initial AudioChoiceRequired resolves without reopening`

### V — Track menu and subtitle interface

**Own**

```text
src/ui/track_menu.*                     new
src/ui/player_hud.*
src/ui/theme.hpp
src/player/subtitle_service.hpp         new
tests/unit/test_track_menu.cpp          new
```

Add Audio and Subtitles controls to the HUD. Build menu rows from actual probe metadata. Include language names, codec, layout when known, commentary, forced and hearing-impaired labels, active marker, capability and refusal reason.

A channel count alone does not establish a channel layout. Show `6 channels` where the layout is unknown.

Publish the subtitle API specified in section 4.

**Publish**

```cpp
struct TrackMenuResult {
    enum class Kind {
        None, Audio, Subtitle, SubtitlesOff,
        SubtitleSettings, Back
    };
    Kind kind;
    int streamIndex;
};

TrackMenuResult TrackMenu::handleKey(RemoteKey, FrameTime);
void TrackMenu::update(const TrackMenuModel&);
```

**Acceptance**

- Current, pending and refused rows are visually distinct.
- Back returns to the originating HUD control.
- Unsupported choices show a reason.
- Off remains reachable.
- Updating the selection does not steal focus.

**Wave exit:** device batch B. This is the most important product milestone of the night.

---

# Wave 4 — Choose

**Goal:** complete track selection integration and produce a working subtitle renderer off the frame thread.

### P — Integrate audio and track UI

**Own**

```text
src/platform/application.*
src/platform/shell_runtime.*
src/platform/playback_evidence.*
src/platform/debug_server.*
src/main.cpp
tests/unit/test_application.cpp
```

Wire W3's menu and selection result into both initial audio choice and live playback.

Persist only an applied audio choice, through `StateWorker`. Restore an exact matching supported fingerprint on reopen. A missing or ambiguous saved choice becomes a visible choice requirement.

Add selection and subtitle diagnostics. Add the performance measurement commands described below.

**Acceptance**

`test_application.cpp`:

- `mandatory audio choice reaches the running player`
- `declined track does not change saved preferences`
- `applied choice survives reopen`
- `unavailable saved track requires an explicit decision`
- `Back during pending selection cannot persist it`

### M — Connect the subtitle producer

**Own**

```text
src/player/media_io_worker.*
src/player/media_io.hpp
src/player/playback_core.*
src/media/player_session.*
src/player/demuxer.*
tests/unit/test_media_io_worker.cpp
tests/unit/test_subtitle_handoff.cpp      new
```

Consume the W3 subtitle service interface.

The current media worker rejects every subtitle packet in `isSelected()`. Add the selected subtitle branch before the A/V filtering step. Route compressed subtitle packets through a separate bounded mailbox.

Preserve A/V sequence and EOF watermark semantics.

Expose codec private data, subtitle canvas dimensions, and bounded embedded font attachments where available.

**Publish**

```cpp
bool PlayerSession::selectSubtitle(int streamIndex);
bool PlayerSession::disableSubtitles();

const SelectionResult& subtitleSelection() const;
SubtitleClockSample subtitleClock() const;
```

Subtitle-only changes must not invalidate healthy video/audio packets. Use a subtitle-specific revision in addition to the session and segment identity.

**Acceptance**

- `subtitle pressure cannot stall A/V`
- `subtitle event cannot satisfy the A/V EOF watermark`
- `seek invalidates every prior subtitle cue`
- `subtitle selection does not flush video`
- `failed subtitle initialization retains previous selection`

### V — Implement the subtitle service

**Own**

```text
src/player/subtitle_service.cpp
src/player/subtitle_decoder.*
src/player/subtitle_compositor.*        new
src/player/subtitle_sidecar.*           new
tests/unit/test_subtitle_decoder.cpp
tests/unit/test_subtitle_service.cpp    new
tools/make-subs-fixtures.sh
```

Implement the hybrid architecture in section 4.

Priority order inside the wave:

1. Embedded ASS/SSA with real libass styling.
2. Embedded SRT.
3. Bitmap composition and clear events.
4. Explicitly associated external subtitles.
5. Styling overrides and forced-only selection where the source exposes reliable evidence.

**Acceptance**

- Styled ASS top and bottom cues produce different expected regions.
- Karaoke changes while playing and freezes while paused.
- Seek removes the old cue before a new image can appear.
- Multiple bitmap rectangles composite correctly.
- Subtitle Off clears the overlay.
- Oversized or malformed input produces a classified error.
- Worker teardown passes sanitizer testing.

Do not claim bitmap format qualification using synthetic RGBA rectangles alone.

---

# Wave 5 — Discover

**Goal:** integrate subtitles into real playback and build the browsing components behind a stable data contract.

### P — Subtitle overlay, Home and navigation

**Own**

```text
src/platform/application.*
src/platform/shell_runtime.*
src/platform/surface.*
src/platform/playback_evidence.*
src/main.cpp
src/ui/shell.*
tests/unit/test_application.cpp
tests/unit/test_playback_capture.cpp
```

Integrate the W4 service and clock. Composite subtitles and HUD on the transparent video surface, with menus above subtitles.

Route the existing `HomeScreen` using real library and source data. Provide a persistent Sources entry, Continue Watching, Recently Added, focus restoration and the existing Add Source workflow.

Use a route stack whose entries retain focused identity and scroll position.

**Publish**

```cpp
struct RouteEntry {
    RouteId route;
    std::string focusedId;
    int scrollOffset;
    uint64_t generation;
};

void Application::pushRoute(RouteEntry);
bool Application::popRoute();
```

**Acceptance**

- Back unwinds track menu → HUD → player → originating list.
- HUD visibility does not control subtitle visibility.
- Subtitle overlays survive ordinary HUD composition and disappear on stop.
- An empty installation always has a usable Add Source entry.
- Returning from playback restores the originating card.

### M — Ether catalog service

**Own**

```text
src/ether/catalog.*                     new
src/ether/session.*
src/ether/contract.*
src/ether/http_client.*
src/ether/playback.*
src/media/catalog_model.hpp             new
tests/unit/test_ether_catalog.cpp         new
tests/unit/test_ether_playback.cpp
```

Use the existing `parseHomePage()` and `parseItemDetail()`. The typed DTOs already exist.

Implement bounded asynchronous requests for the documented endpoints:

```text
GET /api/v2/home/sections
GET /api/v2/catalog/items/{id}
GET /api/v2/catalog/items/{id}/versions
```

Populate available runtime, rating, overview, artwork references and exact version metadata. Cancel superseded work and reject stale account, profile and route generations.

Fix **F012 and F018** if the catalog work leaves time. `DELETE` must preserve the stop body, and stopped replies must preserve accepted progress evidence.

**Publish**

```cpp
uint64_t CatalogService::requestHome();
uint64_t CatalogService::requestDetail(std::string contentId);
void CatalogService::cancel(uint64_t requestId);
std::optional<CatalogResult> CatalogService::poll();
```

`CatalogResult` is immutable and carries request ID, account generation, typed Home or Detail payload, status and redacted reason.

Keep `EtherPlaybackResolver`'s `Unverified` quarantine. An exact release ID in the request does not prove which bytes the server delivers.

**Acceptance**

- `home fixture populates typed sections`
- `detail preserves every advertised fileId`
- `superseded account results are discarded`
- `401 expires the existing Ether session`
- `unverified release never exposes a playable URI`
- `QA Ether stop delivers the installation and stop IDs over HTTP`
- `QA Ether preserves the accepted resume sample on a stopped reply`

### V — Detail, versions and search

**Own**

```text
src/ui/home_screen.*
src/ui/detail_screen.*                  new
src/ui/search_screen.*                  new
src/ui/version_picker.*                 new
src/ui/text_entry.*
src/ui/ether_settings_screen.*
tests/unit/test_detail_screen.cpp        new
tests/unit/test_search_screen.cpp        new
tests/unit/test_home_screen.cpp
```

Build these screens against UI-owned view models. P maps the catalog data into them next wave.

**Publish**

```cpp
struct DetailResult {
    enum class Kind { None, Play, Resume, ChooseVersion,
                      Chapter, Back };
    Kind kind;
    std::string versionId;
    int chapterIndex;
};

struct SearchResult {
    enum class Kind { None, QueryChanged, Open, Back };
    Kind kind;
    std::string value;
};
```

Show unavailable versions with reasons. Include chapters and audio/subtitle summaries only when probe data exists.

Implement live filtering across the loaded catalog and saved links with the existing D-pad keyboard. Keep bounded recent searches.

Display a ranked Top 10 rail only when ranking semantics are established by the returned catalog. Do not infer ranking from an arbitrary first-ten list.

**Acceptance**

- Long titles ellipsize without breaking UTF-8.
- All advertised versions are reachable.
- An unavailable version cannot activate playback.
- Selection returns the exact version ID.
- Search updates as text changes.
- Back restores card and rail position.
- A missing catalog does not remove independent sources.

**Wave exit:** optional device batch C. Use it if audio and subtitles have both integrated. Otherwise save the batch.

---

# Wave 6 — Qualify

**Goal:** integrate completed browsing work, eliminate measured hot-path problems, and establish an honest release verdict.

### P — Final application wiring

**Own**

```text
src/platform/application.*
src/platform/shell_runtime.*
src/platform/surface.*
src/platform/headless_shell.*
src/main.cpp
src/ui/shell.*
src/platform/debug_server.*
tools/tv_assert_player.py
tools/device-batch.sh
```

Consume W5's catalog and UI contracts. Wire Home, Detail, version picker, Search and Ether settings. Protect independent playback from all Ether error states.

Remove remaining production dependence on spike timers, spike state and synchronous demo work. Keep the existing `qa_launch` gate intact. Isolate remaining qualification code behind a QA-only translation unit if time permits.

In the inspected revision I can verify the gated legacy loop. I could not establish a separate unconditional timed kill switch. Trace the specific switch before deleting anything. Preserve genuine startup, stall, seek and teardown deadlines.

**Acceptance**

Two complete headless flows:

```text
Home → Sources → link → player → Back → Continue Watching
Home → catalog → Detail → version → unavailable reason → Back
```

Also require direct playback while Ether is offline or expired.

### M — Playback performance and format qualification

**Own**

```text
src/player/playback_core.*
src/player/packet_queue.*
src/player/media_io_worker.*
src/player/load_payload.*
src/player/pipeline_adapter.*
src/player/starfish_pipeline.cpp
tests/unit/test_playback_core.cpp
tests/unit/test_load_payload.cpp
```

Prioritize issues actually exposed by the device runs.

Then address:

- F009 if still outstanding.
- F011 HLG colour signalling without mastering metadata.
- F015 uppercase HTTP scheme normalization.
- F016 attached cover artwork misclassified as a second movie track.

For F015 and F016, assign the additional `src/player/demuxer.*` and `src/media/source_resolver.cpp` files exclusively to M this wave.

Check feed pressure, scheduler starvation, read-ahead, EOS and callback gaps. Preserve original video and qualified audio behavior.

**Acceptance**

The four corresponding QA cases pass. No previously qualified fixture regresses.

### V — UI performance and visual qualification

**Own**

```text
src/ui/player_hud.*
src/ui/chapter_menu.*
src/ui/track_menu.*
src/ui/home_screen.*
src/ui/detail_screen.*
src/ui/search_screen.*
src/ui/glyph_atlas.*
src/ui/shell_paint.*
src/platform/gles_text.*
tests/unit/test_ui_budget.cpp             new
```

Optimize from measured counters. Reserve buffers, reuse layout trees, virtualize visible rows and remove per-frame string creation.

Apply the same theme tokens across all production screens. Test clipping, ellipsis, safe bounds, focus visibility and glyph coverage.

**Acceptance**

- Zero warmed frame-path allocations in scripted stable HUD and menu updates.
- Zero warmed glyph rasterizations for the exercised inventory.
- Fixed geometry and upload ceilings.
- No clipping on the 1920×1080 canvas.
- No focus traps.
- All existing golden and capture tests green.

**Wave exit:** device batch D, full host suite, sanitizers, leak gate, Valgrind and ARM Release build. Use the reserve for failures.

---

# 2. Device batches

## Prepare once, before batch A

Extend the desktop runner into a sequence executor. Keep `/tmp/astra/device_probe.py` as the working reference and put the reusable version under `tools/`.

Prepare one deterministic range-server fixture set:

| Fixture | Purpose |
|---|---|
| Existing short H.264/AAC clip | Startup, natural EOS, retained evidence |
| New 3–5 minute H.264/AAC MKV with chapters at 0, 60 and 120 s | Seek, resume, chapter proof |
| Dual-audio fixture with distinguishable tracks | Accepted target selection |
| `spike-subs.mkv` and `spike-ssa.mkv` | Styled text |
| Long mixed fixture with subtitles and two audio tracks | Combined pressure and clock behavior |
| HEVC HDR10, AV1, VP9, EAC3 representative fixtures | Format qualification |
| Changing redirect and stable-validator controls | Resource integrity |

Use the same immutable IPK for every scenario within a batch. Record its hash, fixture hash, run ID and attempt ID.

Fix `tools/tv_assert_player.py`'s terminal wait. It currently requires the route to still start with `player` while waiting for terminal evidence. Production correctly retains terminal evidence after returning to Sources. Match the attempt and cleanup independently of the visible route.

## Batch A — Transport truth

**Run after W1.**

1. Short clip to natural completion.
2. Reopen, verify a distinct attempt.
3. Long clip, pause, seek forward, press Play.
4. Seek backward, repeat a seek, perform two rapid seeks.
5. Back while playing, then Back while opening another link.
6. Reopen successfully on the same worker.
7. Changed redirect refusal.

**Required evidence**

```text
player.session.attempt
player.session.segment
player.session.phase
player.session.playAccepted
player.session.playingObserved
player.pipeline.playingCallbacks
player.pipeline.resumeCallbackBase
player.pipeline.resumePending
player.session.requestedPositionNs
player.session.observedPositionNs
player.session.positionVerified
player.session.landingTargetNs
player.session.landingNs
player.session.cleanup
player.session.outcome
player.io.resourceContinuity
player.io.stalePackets
```

The firmware question is whether a resumed Play produces a fresh PLAYING callback, and in what order relative to Feed and frame-ready. Capture the count before and after each resume.

If presentation advances without a fresh callback on this firmware, record that fact. Do not fabricate `playingObserved` or weaken the watchdog globally.

**Pass:** every accepted seek lands on its own segment, fresh playback advances after resume, no cross-resource bytes are accepted, and Back leaves a usable player.

## Batch B — The actual viewing experience

**Run after W3.**

1. Confirm packaged FreeType loaded.
2. Open the long chapter fixture.
3. Exercise HUD reveal, auto-hide, pause and seek.
4. Select chapter 60 s, verify the requested target and observed landing.
5. Leave at roughly 75 s.
6. Wait for the durable progress result.
7. Reopen and verify the resume offer.
8. Resume and verify landing.
9. Relaunch the app within the same installed batch and repeat.
10. Start over.
11. Complete a short clip and verify watched retirement.

Take `/screenshot` samples outside performance windows.

**Additional evidence**

```text
ui.routeGeneration
ui.focusedId
ui.hud.visible
ui.hud.menu
ui.chapter.count
ui.chapter.currentIndex
ui.chapter.requestedIndex
ui.font.backend
ui.font.fallbackReason
stateStore.durable
stateStore.lastCommittedRevision
stateStore.lastOutcome
resume.identityKnown
resume.offeredPositionNs
resume.decision
resume.watched
```

**Pass:** the complete viewing loop works through ordinary remote keys, the resumed position is independently verified, and progress survives relaunch.

## Batch C — Track and subtitle qualification

**Run after W5 if available.**

1. Switch between two compatible original audio tracks.
2. Attempt an unsupported route and verify continued previous audio delivery.
3. Exercise a codec-changing switch if advertised.
4. Reopen and verify the accepted preference.
5. Select ASS, capture bottom and top cues.
6. Pause through a cue boundary.
7. Seek across cues and verify immediate stale-overlay removal.
8. Try external SRT, disable subtitles, then reopen.
9. Exercise PGS/VobSub only with real fixtures.

**Additional evidence**

```text
player.tracks.inventory
player.tracks.audio.requested
player.tracks.audio.active
player.tracks.audio.revision
player.tracks.audio.state
player.tracks.audio.targetAcceptedPackets
player.tracks.audio.reprimeNs
player.tracks.audio.firstAcceptedTargetPtsNs
player.tracks.audio.rollback
player.subtitles.selected
player.subtitles.backend
player.subtitles.revision
player.subtitles.clockNs
player.subtitles.cueStartNs
player.subtitles.cueEndNs
player.subtitles.visible
player.subtitles.rect
player.subtitles.renderSerial
player.subtitles.staleRejected
player.subtitles.error
```

**Pass:** active selection changes only after qualifying evidence. Old subtitles never survive a seek or Off. Styled output is visible in the app framebuffer.

An accepted audio Feed cannot establish audible output or receiver passthrough. Keep those unknown.

## Batch D — Release candidate qualification

**Run after W6.**

- Cold launch, full remote navigation, search, Detail, offline Ether recovery.
- Repeat the batch B flow.
- Run the batch C essentials if C was skipped.
- Run representative codec fixtures through the production asynchronous path.
- Measure performance with HUD hidden, HUD visible, menus navigating and styled subtitles active.
- Run the longest available mixed fixture through a sustained playback window.
- Stop and reopen ten times if device time permits.

Record outcomes by exact fixture and route. A short AV1 fixture proving startup does not establish sustained high-bitrate AV1 performance.

### Debug API design decision

Keep `POST /input`, `POST /sources`, `GET /commands/{id}`, `GET /state` and `GET /screenshot`.

Add only these measurement operations:

```text
POST /metrics/start
POST /metrics/stop
```

They enter the same frame-owned command queue and return command IDs. Preserve the existing authenticated debug gate.

I would avoid adding direct seek, select-track and resume bypasses tonight. The device runs should prove the actual remote workflow. Use typed controller commands in host tests for deterministic fault injection.

---

# 3. Performance acceptance

The current `RollingTiming` is useful, but its 120-sample window and allocating snapshot implementation cannot establish the requested performance claim.

Implement `src/platform/frame_metrics.{hpp,cpp}` with fixed-size storage and integer counters.

## Minimum measurements

| Group | Counters | Owner |
|---|---|---|
| Frame pacing | Presented frames, elapsed time, present interval histogram, missed deadlines, present errors | `surface.cpp` |
| Frame CPU | Work duration p50/p95/p99/max, frames above 16.6 ms, swap duration separately | `main.cpp` / `application.cpp` |
| Allocation | Frame-thread allocation count, allocated bytes, maximum allocations per frame | `frame_metrics.cpp` |
| Text | Glyph cache misses, rasterizations, atlas uploads, uploaded bytes | `glyph_atlas.cpp` |
| Geometry | Rectangle, glyph and overlay quads, draw calls, capacity overflow | GLES painters |
| Uploads | Artwork and subtitle texture count and bytes per frame | `surface.cpp` |
| Playback | Verified presentation delta, active monotonic delta, accepted video/audio packets, callback gaps, stalls | `playback_core.cpp` |
| Queues | Peak packets/bytes, starvation, pressure retries, dropped/overflow events | Worker and scheduler |

### Measurement rules

- Use fixed histogram buckets and cumulative counters scoped to an explicit measurement window.
- Measure frame CPU work from after event waiting through render submission. Measure swap and actual present cadence separately.
- Instrument frame-thread allocation through testable allocation hooks covering the relevant C++ and C allocation paths. Publish coverage alongside counts.
- Move JSON construction, sorting, diagnostic formatting and screenshot encoding outside steady-state frame work wherever possible.
- Keep a bounded, preallocated snapshot handoff to the debug server.

`main.cpp` currently copies session snapshots, rebuilds evidence JSON, builds state and publishes diagnostics every frame. There is also another state publication at the bottom of the loop. These are likely larger problems than the HUD alone.

`PlaybackCore::stop()` currently contains synchronous close waiting and unload. Measure that transition separately and move it to an asynchronous lifecycle if it blocks navigation. A steady-state budget cannot excuse a multi-second frozen Back action.

### Acceptance thresholds

These are my proposed engineering gates for the night.

| Measurement | Pass condition |
|---|---|
| Warm-up | 10 seconds per scenario |
| Sample window | At least 3,600 presented frames per scenario |
| Frame CPU | p99 ≤ 16.6 ms, all overruns counted |
| Sustained presentation | Consistent with the measured 60/59.94 Hz cadence, ≤0.1% missed refreshes |
| Presentation errors | Zero |
| Steady-state allocations | Zero frame-thread allocations in covered warmed paths |
| Glyph rasterization | Zero for the warmed UI inventory |
| Artwork uploads | Maximum one per frame |
| Subtitle uploads | Maximum one newly composed overlay per frame |
| Geometry | Maximum 512 solid quads, 2,048 glyph quads, fixed buffer capacity |
| Playback speed | Verified media-time / active monotonic-time ratio between 0.99 and 1.01 over a sustained interval |
| Stalls and unintended fallback | Zero |

Exercise four windows: hidden HUD, visible HUD, repeated menu navigation, styled animated subtitles.

Capability limits and buffer ceilings are initial budgets. Tune only from measurements and document any change.

If allocation hooks cover only `operator new`, report **zero observed C++ frame allocations**. Do not upgrade that finding to zero total allocations.

Similarly, successful `eglSwapBuffers` measures submission cadence. Physical panel presentation requires separate compositor or display evidence. Keep that distinction in the final report.

---

# 4. Subtitle architecture — implement the hybrid

**Decision:** in-process libass for styled text, FFmpeg bitmap decoding for image subtitles, one asynchronous compositor, one GLES overlay submission path.

Reuse `src/player/subtitle_decoder.*`. Do not port the spike's synchronous rendering loop.

## Ownership

```text
MediaIoWorker
    owns demuxer and selected subtitle packet extraction
                │
                ▼ bounded packet mailbox
SubtitleService worker
    owns FFmpeg subtitle decoder
    owns ASS_Library, ASS_Renderer, ASS_Track
    owns font attachments and cue history
    owns bitmap composition and render buffers
                │
                ▼ bounded ready-frame mailbox
Application / Surface frame thread
    samples verified player clock
    consumes matching ready frame
    uploads texture when serial changes
    draws overlay and HUD
```

One subtitle `std::jthread`. No additional worker per track.

The media worker remains the sole owner of the playing media demuxer. Explicit sidecar text loading is cancellable and owned by the subtitle service using an independently bounded source reader.

## Interface published in W3

```cpp
struct SubtitleEpoch {
    uint64_t attempt;
    uint64_t segment;
    uint64_t revision;
    bool operator==(const SubtitleEpoch&) const = default;
};

struct SubtitleClockSample {
    SubtitleEpoch epoch;
    int64_t positionNs;
    bool verified;
    bool paused;
};

struct SubtitleStyle {
    float sizeScale = 1.0f;
    float backgroundOpacity = 0.0f;
    int verticalOffsetPx = 0;
    int64_t delayNs = 0;
};

struct OverlayFrame {
    SubtitleEpoch epoch;
    uint64_t serial;
    int64_t validFromNs;
    int64_t validUntilNs;
    int x, y, width, height;
    OverlayBufferHandle pixels;
    bool clear;
};

class SubtitleService {
public:
    bool configure(SubtitleConfig);
    bool tryPush(SubtitleEpoch, player::Packet&&);
    void updateClock(SubtitleClockSample);
    void setStyle(SubtitleStyle);
    void invalidate(SubtitleEpoch);
    std::optional<OverlayFrame> takeLatest();
    SubtitleDiagnostics diagnostics() const;
    void requestStop();
};
```

`OverlayBufferHandle` references a fixed reusable pool. Destruction or release returns the slot to its owner. No unbounded queue of allocated images.

## Rendering rules

### ASS and SSA

- Initialize libass with real fonts, including bounded supported container attachments.
- Feed codec-private headers into the track.
- Feed normalized decoder events through `ass_process_chunk`.
- Render at the verified presentation time, converted to milliseconds with checked arithmetic.
- Preserve script resolution, PlayRes, styles, positioning, outlines, colours and karaoke.
- Use libass's change result to avoid unnecessary image reconstruction and uploads.
- Copy/composite libass output before reusing its renderer. Never pass borrowed `ASS_Image` memory to GLES.
- Bound event history. Retire expired events safely without flushing active and future cues every frame.

### SRT and external text

Decode into properly escaped libass events with a deliberate default style. Accept sidecars from an explicit source association or documented source metadata.

For network sidecars, enforce the source's allowed origin and authentication policy, cancellation, byte limits and redirect rules. Do not guess filenames beside arbitrary signed URLs or forward credentials to an unrelated origin.

### PGS and VobSub

Use the FFmpeg bitmap path. Composite every rectangle belonging to the display set into a bounded transparent region. Preserve palette alpha, original canvas placement, display duration and explicit clear events.

Extend `SubtitleDecoder` to carry clear and forced information when the decoder exposes it. Its present bitmap output alone does not represent every display-state transition.

Use the actual subtitle canvas and video presentation rectangle when converting to the UI canvas. Test letterboxing and non-1080p sources.

### Timing and seek

The clock rule is:

```cpp
subtitleTimeNs = verifiedPresentationNs - userDelayNs;
```

Positive delay displays a subtitle later.

- Pause freezes rendering time.
- Unknown presentation suppresses new subtitles.
- On seek, immediately invalidate and clear the visible overlay.
- Flush decoder state and old events on the subtitle worker.
- Rebuild from suitable preroll so a cue spanning the target can reappear.
- Reject any frame whose attempt, segment or revision differs from the active epoch.
- Keep rendering during drain while verified presentation advances.

Static cues render when they change. Animated ASS evaluates on advancing presentation samples. The worker coalesces pending clock updates to the latest sample.

### Initial resource ceilings

| Resource | Ceiling |
|---|---:|
| Compressed subtitle mailbox | 64 packets / 2 MiB |
| External text file | 4 MiB |
| Ready overlay buffers | 3 |
| Maximum overlay canvas | 1920×1080 |
| Embedded font attachments | 16 MiB aggregate |
| Uploads | One overlay per frame |

These are explicit initial limits. Validate all dimension and byte arithmetic before allocation. Allocate overlay storage on demand, reuse it and report high-water marks.

On overflow, preserve A/V playback and report subtitle failure visibly. Do not silently drop events and leave a misleading active-track marker.

### Never silently degrade

1. An unsupported decoder, missing required rendering capability or failed styled render produces a visible reason.
2. Retain the prior working track where possible.
3. Offer **Use plain subtitles** only as an explicit viewer decision when the plain conversion is available.
4. Never convert bitmap subtitles to invented text.
5. Forced-only mode requires credible stream disposition or cue-level forced flags. Do not infer forced dialogue from names.
6. Persist selection after successful initialization and qualifying decoder/render evidence. A valid sparse track can remain pending until its first relevant event.
7. Expose actual backend, failure, fallback choice and font substitution diagnostics.

The repository's `tools/make-subs-fixtures.sh` explicitly documents that it does not generate a real bitmap fixture. Obtain or author a valid one if practical. Otherwise finish the implementation and mark PGS/VobSub device qualification outstanding.

---

# 5. Risks I would bet against you getting right first time

| Risk | Catch it early |
|---|---|
| QA reports green despite failing assertions | Repair `qa-run.sh` before W1 acceptance. Count executed cases. |
| A seek lands but the first new keyframe is lost | F014 with the cached producer before any TV chapter test. |
| Inline PLAYING callback races the resume baseline | Script PLAYING inside `Play()` and require a second distinct observation. |
| Resume appears implemented but HTTP never has an identity | Log `identityKnown`, checkpoint request ID and committed revision. Reopen after process restart. |
| F004 reappears through a late Last-Modified header | Repeat the changing-target test with late ETag, Last-Modified and neither. |
| A track switch reports a new stream while old queued audio plays | Require revision matching and an accepted target packet near reprime. |
| Subtitle switching invalidates the video revision | Switch subtitles repeatedly and assert video segment continuity, no extra Load, no dropped keyframe. |
| Styled ASS works on host but lacks packaged fonts | Inspect the IPK manifest before batch B and capture font backend and missing glyphs. |
| Subtitle alpha produces dark fringes or opaque video | Use a known translucent test image and verify framebuffer RGBA and the appropriate GLES blend convention. |
| Hot-path JSON and telemetry defeat the allocation budget | Measure with diagnostics enabled and during an active `/state` poller. |
| A slow synchronous stop freezes the TV | Measure Back-to-responsive-route latency under a delayed media close and delayed unload. |
| A short fixture gives a false full-speed verdict | Measure presentation-clock slope over a sustained fixture with real network delivery. |
| Ether fixtures look complete while live binding is unsafe | Assert every unverified version remains unavailable and emits no playable URI. |
| LG keyboard assumptions consume an hour | Perform a bounded capability probe. Record actual service availability, focus acquisition, text events and dismissal. |
| New unit tests compile but QA or golden targets break | Check every target consuming the changed source. The CMake source lists differ substantially. |

---

# 6. Explicitly defer past tonight

In this order, cut these if the time budget tightens.

1. **LG platform keyboard integration**, unless the installed application proves a usable native interface quickly. The D-pad keyboard remains mandatory.
2. **Rich artwork fetching and animated hero polish.** Implement real metadata, placeholders and bounded loading infrastructure first.
3. **Server-wide search and ranked discovery** beyond the documented catalog contract. Loaded-catalog search is an honest initial implementation.
4. **Full external subtitle discovery**, particularly speculative sidecars and arbitrary network directory enumeration.
5. **Exhaustive subtitle compatibility** across obscure ASS features, missing font families and unverified bitmap formats. Preserve explicit unavailability.
6. **Cross-codec seamless audio switching** on unqualified firmware routes. Keep supported track selection and visible, recoverable transitions.
7. **Ether original playback activation** until exact-release binding is proven. Catalog browsing is independently valuable.
8. **Physical deletion of every spike implementation.** Separate and gate it. Do not jeopardize the working qualification harness for cosmetic cleanup.
9. **SQLite migration, generalized widget frameworks, speculative codec conversions and unrelated architecture cleanup.**
10. **Universal format certification and feature-length drift claims** without the corresponding device runs.

Do not defer F002, F004, F006, F010, F013, F014, command routing, truthful resume persistence, the production HUD, typography integration or performance instrumentation.

## Final decision rule

At **03:05 elapsed**, protect the standalone player checkpoint. At **05:10**, freeze new feature development. Spend the remaining time integrating completed work and fixing observed failures.

The morning handoff should contain a commit hash, IPK hash, test results, device evidence, measured budgets and a format-by-format disposition using **Host verified**, **TV verified**, **Unsupported**, or **Deferred**.

If batch B passes and the final candidate preserves it, you have a useful application. If batch D also establishes the selection, subtitle and performance gates, you have a credible daily-driver candidate.

**Start Wave 1 now.**
