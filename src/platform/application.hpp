#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "media/library_store.hpp"
#include "media/media_source.hpp" // media::IdentityStrength
#include "platform/debug_server.hpp"
#include "platform/shell_runtime.hpp"
#include "player/demuxer.hpp"
#include "player/playback_core.hpp"
#include "player/subtitle_service.hpp"
#include "ui/player_hud.hpp"
#include "ui/recovery_sheet.hpp"
#include "ui/resume_prompt.hpp"

namespace ui {
class TextEngine;
}

namespace media {
class LibraryStore;
}

namespace platform {

// Platform facts the frame-owned controller cannot observe itself. The
// exported video plane must exist before an attempt may Load into it; the id
// is the window Load is addressed to.
struct WindowState {
    bool ready = false;
    std::string windowId;
};

// One externally initiated command. Physical remote and debug API input both
// become this, so they share one bounded FIFO and one id sequence.
struct AppCommand {
    enum class Kind { Key, AddSource, RemoveSource, OpenSource };
    Kind kind = Kind::Key;
    ui::RemoteKey key = ui::RemoteKey::Enter;
    std::string uri;
};

// Admission of an AppCommand: queued, never applied.
struct CommandAck {
    bool accepted = false;
    std::uint64_t id = 0;
    std::string error;
};

// ShellRuntime owns the command queue semantics (ids, route generations,
// reserved Back capacity, bounded completion retention); Application only
// routes into it, so it publishes the same result type.
using CommandResult = ShellRuntime::CommandResult;

// What the probe proved about the opened resource. A resource that proved no
// identity may still play; it may never be resumed against.
struct ProbeFacts {
    // The attempt's authoritative identity: what the probe proved about the
    // opened resource (a local file's canonical-path + size + mtime identity is
    // one, a network resource's digest is another). Empty means nothing was
    // identified: no durable checkpoint may be read or written for this attempt.
    std::string resourceIdentity;
    // What that identity is worth. Verified may retire a resume point; Uncertain
    // (a length-only match) may offer an explicitly uncertain one; Unknown never
    // resumes and is the default, so a binding that states no evidence claims
    // none.
    media::IdentityStrength identityStrength = media::IdentityStrength::Unknown;
    // The immutable chapter list of the probed resource, null when it has none.
    std::shared_ptr<const player::ChapterNavigation> chapters;
    // The immutable stream inventory, in container order, exactly as the probe
    // published it: a chooser row is one of these streams and nothing about it
    // (no layout, no language name, no support verdict) is re-derived here.
    std::vector<player::StreamInfo> streams;
    // The probe's own start decision: the preferred programme track has no
    // route and another one does, so nothing may start until the viewer picks.
    // The rows (with their refusals) come from `streams`; this only says the
    // decision point owes an audio answer.
    bool audioChoiceRequired = false;
    // Optional probe-supplied evidence, aligned with `streams`: a stable track
    // id the container/runtime gave (empty = none) and the channel layout name
    // only when the probe actually knows it (empty = only a channel count is
    // known). A stream index is never a stable identity.
    std::vector<std::string> stableTrackIds;
    std::vector<std::string> channelLayouts;
};

// What durable storage remembers about one source, keyed by its stable
// identity. An empty `identity` means none could be observed: no resume.
struct ResumeFacts {
    std::string identity;
    // What the stored record says its own identity is worth; an offer is worded
    // from this, so a record written under weak evidence never reads as verified.
    media::IdentityStrength identityStrength = media::IdentityStrength::Unknown;
    bool watched = false;
    std::int64_t positionNs = 0;
};

// What the application may ask of one playback attempt. The device binds these
// to media::PlayerSession; a test binds them to a recording stub, so the
// controller itself contains no media, Wayland or EGL call.
struct PlayerBinding {
    enum class OpenState {
        Probing,              // the probe is still running: poll() answers
        AwaitingStartDecision, // the inventory exists and nothing is playing yet
        Opened,               // the attempt is playing (a synchronous caller)
        Failed,               // the attempt is over; error says why
    };
    // Admit one attempt into the exported window. The probe only; the start
    // position is decided in start() so a resume is never taken by default.
    std::function<OpenState(const std::string& uri, const std::string& windowId,
                            std::string& error)>
        open;
    // Grant-bound Ether attempt: the resolved direct-play binding carries the
    // strict expectations privately into PlayerSession. When set, this path is
    // used for a source with a directPlay binding and Standard open is never a
    // fallback.
    std::function<OpenState(const std::string& uri, const std::string& windowId,
                            const media::DirectPlayBinding& binding, std::string& error)>
        openGrant;
    // While open() reported Probing: this frame's answer. A late Opened for an
    // abandoned attempt must be stopped by the binding, never revived here.
    std::function<OpenState(std::string& error)> poll;
    // Facts of the probed resource, available once the probe reported
    // AwaitingStartDecision (and until the attempt is torn down).
    std::function<ProbeFacts()> probe;
    // Start the probed resource at `startNs` on the same demux attempt, on the
    // audio stream the viewer chose (-1 keeps the route the probe planned). The
    // values come from the viewer's answers, never from the stored checkpoint.
    // False keeps the decision point open when the session refused the choice.
    std::function<bool(std::int64_t startNs, int audioIndex, std::string& error)> start;
    // True while the attempt still holds the start decision: a refused start
    // kept the resource open, so another track can be chosen without reopening.
    std::function<bool()> awaitingStart;
    std::function<bool(std::string& error)> pause;
    // Admit a paused attempt: the transport resume, not the resume offer.
    std::function<bool(std::string& error)> resume;
    // Cancel a probing attempt or stop a playing one. `status` is the wording
    // the attempt's teardown completion publishes when it lands (the controller
    // showed that same wording or a stopping state in between).
    std::function<bool(const std::string& status, std::string& error)> stop;
    // True while an attempt's teardown is still running on its own thread. The
    // controller shows that state; it never waits for it.
    std::function<bool()> stopping;
    std::function<bool(std::int64_t targetNs, std::string& error)> seekTo;
    // Jump to chapter `index` through the ordinary seek path.
    std::function<bool(int index, std::string& error)> seekChapter;
    // Library lookup for one source URI (identity, watched flag, position).
    std::function<ResumeFacts(const std::string& uri)> resumeFacts;
    // True while the attempt exists, probing or playing.
    std::function<bool()> active;
    // Observed transport evidence for this attempt: the firmware PLAYING
    // callback arrived. A start acknowledgement alone is not playback, so no
    // remembered-track notice or durable write is committed before this is
    // true.
    std::function<bool()> playingObserved;
    // The attempt's typed involuntary hold state, separate from the viewer's
    // pause. None when nothing holds the picture; unknown stays None/null.
    std::function<player::HoldReason()> holdReason;
    std::function<ui::PlayerHudModel()> hudModel;
    // The attempt's typed terminal reason and last verified position, retained
    // after active() becomes false (and until a fresh attempt replaces them)
    // so the application can offer a same-edition Retry / Versions / Back.
    std::function<player::TerminalReason()> terminalReason;
    std::function<std::string()> terminalError;
    std::function<std::optional<std::int64_t>()> verifiedPosition;
    // What the viewer's last audio/subtitle choice became, as the session
    // observed it: the request, the track it proved, the revision and why a
    // request was refused. The HUD's marks and /state's tracks group read these.
    std::function<player::AudioSelectionResult()> audioSelection;
    std::function<player::SelectionResult()> subtitleSelection;
    // Route one chosen stream to the session, which qualifies it and keeps the
    // track that was playing when it refuses. False with the session's own
    // reason, never a silent substitute.
    std::function<bool(int streamIndex, std::string& error)> selectAudio;
    std::function<bool(int streamIndex, std::string& error)> selectSubtitle;
    std::function<bool(std::string& error)> disableSubtitles;
    // P0-9 subtitle controls: current values and whether the active renderer
    // can honour style overrides (Size/Offset/Background). Absent on a stub
    // binding: the application keeps its own values and treats a selected
    // simple text track as supporting style overrides.
    std::function<player::SubtitleControls()> subtitleControls;
    std::function<bool()> subtitleStyleSupported;
    std::function<std::string()> subtitleStyleReason;
    std::function<bool(const player::SubtitleControls&, std::string& error)> applySubtitleControls;
    // The attempt's evidence, live or the retained terminal record.
    std::function<std::string()> evidence;
};

// The frame-owned state /state publishes.
struct AppSnapshot {
    debugapi::State state;
    bool playerOwnsSurface = false;
};

// What a playback notice means to the viewer: a transient confirmation, a
// refusal naming its reason, or a persistent failure that outranks a success.
enum class PlaybackNoticeKind : std::uint8_t { Info, Success, Refusal, Persistent };

// Stable reason vocabulary carried in the player JSON's notice.reasonCode and
// in the recorder's UiPlaybackNotice.a. A value's meaning never changes.
enum class PlaybackNoticeReason : std::uint8_t {
    None = 0,
    AudioSwitching,
    AudioSwitched,
    AudioRefused,
    AudioRestoring,
    AudioSwitchFailed,
    AudioRestoreUnproven,
    UnsupportedAudio,
    SubtitleRefused,
    SubtitlesApplied,
    SubtitlesOff,
    SeekRefused,
    ChapterSeekRefused,
    PauseRefused,
    ResumeRefused,
    LinkExpired,
    BufferingTimeout,
    OperationRefused,
    PreferenceRestored,
    DolbyVisionProfile7Unverified,
    RefillTimeout,
    DirectPlayUnavailable,
};

const char* playbackNoticeKindName(PlaybackNoticeKind kind) noexcept;
const char* playbackNoticeReasonCode(PlaybackNoticeReason reason) noexcept;

// One viewer-visible outcome of a playback action. Application owns its whole
// lifecycle (priority, expiry, attempt identity); the HUD never holds it.
struct PlaybackNotice {
    std::uint64_t attempt = 0;
    std::string operationId;
    PlaybackNoticeKind kind = PlaybackNoticeKind::Info;
    std::string reasonCode;
    std::string text;
    // Frame-clock millisecond deadline; 0 means the notice has no expiry.
    std::int64_t expiresAtMs = 0;
    std::vector<std::string> recoveryActions;
};

// What this attempt observed about a remembered audio/subtitle choice. Every
// field is optional and publishes null until observed; these are source/probe
// facts, never a claim about what the receiver or panel confirmed.
struct PreferenceEvidence {
    std::optional<bool> restored;
    std::optional<std::string> reason;
    std::optional<std::string> sourceId;
    std::optional<std::string> kind;
    std::optional<std::string> stableTrackId;
    std::optional<bool> explicitOff;
    std::optional<bool> applied;
};

// Frame-owned application service: the one bounded command FIFO for physical
// and debug input, the pending-open lifecycle (window wait, the probe, the
// resume decision, cancellation) and the player's input and transport. It owns
// the playback overlay (HUD, chapter menu, resume offer); the video plane and
// the screens below stay with their owners.
class Application {
public:
    static constexpr int kWindowReadyTimeoutMs = 5000;
    // What the viewer sees while an attempt's teardown runs on its own thread:
    // Back returned, playback is over, the resources are still being released.
    static constexpr const char* kStoppingStatus = "Stopping…";
    // Resume policy: an offer from 10 s onward for an identity the attempt
    // observed (verified or explicitly uncertain), retirement on a confirmed
    // natural end or verified progress reaching 90% of a KNOWN duration (matching
    // Ether's WatchedThreshold). An unknown duration retires only on a confirmed
    // natural end.
    static constexpr std::int64_t kResumeOfferMinNs = 10'000'000'000LL;
    static constexpr int kResumeRetirePercent = 90;
    // A Dolby Vision Profile 7 stream carrying an enhancement layer is refused
    // on the unqualified route; the original route stays reachable only behind
    // this explicit developer opt-in environment flag.
    static constexpr const char* kDolbyVisionP7RefusalText =
        "Dolby Vision Profile 7 enhancement-layer playback is not verified on this TV";
    static constexpr const char* kDolbyVisionP7RawFlag = "SILO_DV_P7_RAW";
    // The readable terminal reason for an involuntary refill timeout.
    static constexpr const char* kRefillTimeoutText =
        "This connection can't keep up with this version";
    static constexpr const char* kRefillTimeoutReasonCode = "REFILL_TIMEOUT";
    static bool shouldOfferResume(media::IdentityStrength identityStrength, bool watched,
                                  std::int64_t positionNs);
    // `naturalEnd` must be observed, never assumed: a failed seek or a
    // cancelled open cannot retire progress. When the file carries an Ending or
    // Credits chapter (`effectiveEndNs`), reaching that chapter retires progress
    // instead of guessing from the 90% threshold.
    static bool shouldRetireProgress(std::int64_t positionNs, std::int64_t durationNs,
                                     bool naturalEnd,
                                     std::optional<std::int64_t> effectiveEndNs = std::nullopt);
    static bool isCreditsChapter(std::string_view chapterName);
    // Earliest ending/credits boundary in the tail half of the file (preferring
    // MKV container chapters, falling back to Ether/TheIntroDB markers), or
    // std::nullopt when neither is present.
    static std::optional<std::int64_t> effectiveEndPositionNs(
        const player::ChapterNavigation* chapters, std::int64_t durationNs,
        const std::vector<ether::SkipMarker>* externalMarkers = nullptr);

    enum class SkipSegmentKind { Intro, Recap };
    struct SkipSegment {
        SkipSegmentKind kind = SkipSegmentKind::Intro;
        int chapterIndex = -1;
        int targetChapterIndex = -1;
        std::int64_t startNs = 0;
        std::int64_t endNs = 0;
        bool operator==(const SkipSegment&) const = default;
    };
    // Detects an active skippable Intro or Recap segment at `positionNs` with
    // strict guardrails (first 40% of duration, 10 s .. 4 min span, hides 2 s
    // before end), preferring MKV container chapters and falling back to
    // Ether/TheIntroDB markers. Returns std::nullopt when none is active.
    static std::optional<SkipSegment> detectSkipSegment(
        const player::ChapterNavigation* chapters, std::int64_t positionNs,
        std::int64_t durationNs,
        const std::vector<ether::SkipMarker>* externalMarkers = nullptr);
    // The reason line for an attempt that ended on its own. When every audio
    // track the probe read is one this build cannot route, the line names the
    // audio and says no alternative exists ("FLAC audio is not supported by
    // this TV and no other track exists"); otherwise the attempt's own error is
    // returned unchanged.
    static std::string audioRefusalText(
        std::string_view error, const std::vector<player::AudioCandidate>& audio);

    // An empty `player` binding means no playback route (headless shell).
    Application(std::unique_ptr<ShellRuntime> shell, PlayerBinding player = {});

    // The only admission path: physical and debug input both land here.
    CommandAck submit(const AppCommand& cmd);
    // Debug/QA affordance: open a saved source by exact URI through the same
    // admission a selected row uses. False = not saved, not available, or no
    // route to open it.
    bool openSavedSource(const std::string& uri);
    // Physical remote convenience: the same FIFO, false = queue full.
    bool enqueue(ui::RemoteKey key);
    // True once Back on the landing Home route asked the platform to exit;
    // main reads it after step(). The confirmation prompt is separate from the
    // confirmed decision so Cancel can restore focus without closing.
    bool exitRequested() const { return shell_ && shell_->exitRequested(); }
    bool exitConfirmationPending() const {
        return shell_ && shell_->exitConfirmationPending();
    }
    bool exitConfirmed() const { return shell_ && shell_->exitConfirmed(); }
    // Close coordinator hooks: stop admitting commands, cancel catalogue
    // network work, and observe/join its owning worker.
    void stopAcceptingInput() {
        if (shell_) shell_->stopAcceptingCommands();
    }
    void requestNetworkStop() {
        if (shell_) shell_->requestNetworkStop();
    }
    bool shutdownSettled() const { return !shell_ || shell_->shutdownSettled(); }
    bool joinShutdownIfStopped() {
        return !shell_ || shell_->joinShutdownIfStopped();
    }
    CommandResult completion(std::uint64_t id) const;
    // Applies at most ShellRuntime::kMaxCommandsPerFrame commands, advances the
    // pending-open lifecycle and refreshes snapshot().
    void step(ui::FrameTime now, const WindowState& window);
    const AppSnapshot& snapshot() const { return snapshot_; }
    // The player overlay while an attempt owns the surface, null otherwise.
    const ui::PlayerHud* hud() const { return hud_.get(); }
    // The resume offer on screen, null when the viewer is not being asked.
    const ui::ResumePrompt* resumePrompt() const { return resumePrompt_.get(); }
    // The interactive terminal recovery sheet, null while no recovery is owed.
    const ui::RecoverySheet* recoverySheet() const { return recoverySheet_.get(); }
    // The typed terminal reason the active recovery sheet is answering, None
    // when no recovery is on screen.
    player::TerminalReason recoveryReason() const { return recoveryReason_; }
    // The live playback notice, or null. Owned here, painted by overlayFrame.
    const PlaybackNotice* playbackNotice() const { return notice_ ? &*notice_ : nullptr; }
    // The notice's element tree while one is live, null otherwise. Independent
    // of the HUD: never focusable and never part of the HUD's focus graph.
    const ui::Element* playbackNoticeElement() const {
        return notice_ ? &noticeRoot_ : nullptr;
    }
    // A notice's lifetime on the frame clock; Persistent has none (0).
    static constexpr std::int64_t kNoticeInfoMs = 5000;
    static constexpr std::int64_t kNoticeSuccessMs = 4000;
    static constexpr std::int64_t kNoticeRefusalMs = 8000;
    // Production text: the FreeType face every route paints with. A null or
    // unloaded engine keeps the baked bitmap font, and /state says why.
    void setTextEngine(const ui::TextEngine* engine);
    const ui::TextEngine* textEngine() const { return textEngine_; }
    // The committed library the browser reads (Continue Watching, resume
    // facts) and the committed track preferences this attempt restores. Owned
    // by the caller; a change rebuilds the reading screens.
    void setLibrary(std::shared_ptr<const media::LibraryStore> library);
    // Persists one proven track selection through the durable state worker.
    // Called only after the session proved the choice active; absent means
    // nothing durable is written. The callback must not block the frame.
    void setPreferenceSink(std::function<void(const media::TrackPreference&)> sink);
    // Persists one private exact-pinned direct-play selector through the state
    // worker's versioned sidecar. Never carries URL/handle/token/grant_id.
    void setDirectPlayPinSink(std::function<void(const media::DirectPlayPin&)> sink);
    // Single-flight live renewal of an active direct-play binding. Routed to
    // the catalogue worker; result arrives through the shell's renewal sink.
    bool requestEtherGrantRenewal(const media::DirectPlayBinding& binding,
                                  std::uint64_t attempt, std::uint64_t oldGeneration);
    // Stable profile scope for remembered tracks. Empty keeps the local-only
    // scope; a signed-in profile supplies its own stable id so one profile's
    // choice is never inherited by another (or by the local-only scope).
    void setProfileScope(std::string profileScope);
    // Production normal launch with the debug API disabled skips building the
    // full /state player/evidence JSON every frame; unit/default stays enabled.
    void setStateProjectionEnabled(bool enabled) { stateProjectionEnabled_ = enabled; }
    // Throttle heavy /state snapshot serialization on steady-state frames when
    // set > 0 (e.g. 250ms in production). Transitions/keys still refresh eagerly;
    // unit tests keep 0 for synchronous per-step snapshots.
    void setSnapshotThrottleMs(int ms) { snapshotThrottleMs_ = ms > 0 ? ms : 0; }
    void refreshSnapshotNow() { refreshSnapshot(); }
    // The list's status line: the player binding reports terminal outcomes
    // through it (playback failures, stop failures, finished, a refused track).
    void setSourceStatus(const std::string& text) { shell_->setSourceStatus(text); }
    const std::string& sourceStatus() const { return shell_->sourceStatus(); }
    // Screen route paint list plus glyph quads for a textured painter.
    ShellRuntime::RouteFrame paintFrame(ui::FrameTime now, ui::Rgb clear);
    // Upward pixel shift so live captions glide cleanly above the open HUD.
    int subtitleLiftPx() const;
    // What the player route paints over the exported video plane: nothing when
    // the chrome is hidden, never a full-canvas clear.
    ShellRuntime::RouteFrame overlayFrame(ui::FrameTime now);

private:
    enum class Phase {
        Idle,           // the list owns the input
        AwaitingWindow, // pending open, waiting for the exported plane
        Probing,        // attempt admitted, inventory not published yet
        Deciding,       // the resume offer is on screen, nothing is playing
        Playing,
        UpNextCountdown, // natural EOF reached with a next episode queued
        Recovering,     // the attempt ended with a typed recovery decision
    };
    // Offers one admitted key to the player; false = the screen below owns it.
    bool handleKey(ui::RemoteKey key, ui::FrameTime now);
    // Presented-overlay guard: one OK/Back per presented layer; a key admitted
    // against a layer that has already changed is dropped, not retargeted.
    KeyResult handleGuardedKey(ui::RemoteKey key, ui::FrameTime now);
    std::string currentOverlaySignature() const;
    void publishPresentedOverlay();
    void applyKeyToPlayer(ui::RemoteKey key, ui::FrameTime now);
    // The start decision: the resume answer and the audio choice are separate
    // facts, so the viewer may answer them in either order and answering one
    // never discards the other. Puts the next owed answer on screen, or starts
    // playback once nothing is owed.
    bool handleDecisionKey(ui::RemoteKey key, ui::FrameTime now);
    void showStartDecision(ui::FrameTime now);
    // True while the probe's video stream is Dolby Vision profile 7 with an
    // enhancement layer. Such an attempt may not play on the unqualified route.
    bool hasDolbyVisionProfile7EnhancementLayer() const;
    // Publishes the refusal notice and keeps the attempt at the decision point
    // (nothing started) so the viewer can leave and choose another version.
    bool refuseUnverifiedDolbyVisionProfile7(ui::FrameTime now);
    // The audio chooser: the HUD's audio menu, opened before anything plays.
    void showAudioChooser(ui::FrameTime now);
    bool dvP7RawRouteAllowed_ = false;
    bool startRefused_ = false;
    bool dvP7RawRoute_ = false;
    // What the resume offer says about the audio answer, empty when none is owed.
    std::string audioDecisionLabel() const;
    void beginAttempt(const WindowState& window, ui::FrameTime now);
    // The probe finished: validate the resource identity, then offer the
    // remembered position or start the attempt at zero.
    void openDecision(ui::FrameTime now);
    // The viewer's answer (or the absence of an offer) becomes the request.
    void beginPlayback(std::int64_t startNs, int audioIndex, ui::FrameTime now);
    int chapterIndexForTarget(std::int64_t targetNs) const;
    // The rows of one chooser, built from the probe inventory plus the
    // session's own selection: empty when the file carries no such stream.
    ui::TrackMenuModel trackMenuModel(ui::TrackMenuModel::Kind kind) const;
    // Pushes the rows into the HUD every frame, so the active/pending marks
    // follow the session's selection; a refusal is reported, never applied.
    void syncTrackModels(ui::FrameTime now);
    // Publishes one notice for the current attempt, enforcing priority and
    // deduplicating an unchanged notice. Emits one UiPlaybackNotice event.
    void publishNotice(PlaybackNoticeKind kind, PlaybackNoticeReason reason,
                       std::string operationId, std::string text, ui::FrameTime now,
                       std::vector<std::string> recoveryActions = {});
    // Drops an expired notice on a frame boundary; no timer thread is involved.
    void expireNotice(ui::FrameTime now);
    void dismissNotice();
    void rebuildNoticeElement();
    void resetNoticeTracking();
    // The open overlay's name: "none", "chapters", "audio" or "subtitles".
    std::string hudMenuName() const;
    void cancelPending(const std::string& status);
    void finishAttempt();
    // Publishes what the probe proved for the attempt it is deciding. Only a
    // probe that answered publishes; the Detail route names the rest unknown.
    void publishProbeSummary();
    void refreshSnapshot();
    void resetPreferenceTracking();
    void evaluateTrackPreferences();
    void applyRestoredSubtitle(ui::FrameTime now);
    void applyRestoredSubtitleControls();
    void syncSubtitleOptionsModel();
    bool saveSubtitleControlsPreference(ui::FrameTime now);
    void attachSubtitleControls(media::TrackPreference& preference) const;
    void syncPendingAudioPreference(ui::FrameTime now);
    bool observedPlaying() const;
    void saveTrackPreference(media::TrackPreference preference);
    void notePreferenceRestored(bool audio, ui::FrameTime now);
    // Typed hold/terminal facts from the binding, and the HUD model with the
    // passive buffering flag carried from the typed hold state.
    player::TerminalReason currentTerminalReason() const;
    ui::PlayerHudModel currentHudModel() const;
    // Enter / leave the typed terminal recovery sheet. Retry keeps the exact
    // immutable request for the fresh attempt; Back and Versions take the
    // ordinary leave-playback paths.
    void enterRecovery(player::TerminalReason reason, ui::FrameTime now);
    void enterRetryMismatchRecovery(const std::string& detail, ui::FrameTime now);
    // Direct-play contract/identity failures stop with named reason and
    // Retry/Versions/Back; Retry reissues the exact pinned selector.
    bool directPlayFailure(std::string& reasonCode, std::string& detail) const;
    bool stateProjectionEnabled_ = true;
    void enterDirectPlayRecovery(const std::string& reasonCode, const std::string& detail,
                                 ui::FrameTime now);
    void applyRecoveryChoice(ui::RecoverySheet::Choice choice, ui::FrameTime now);
    void clearRecovery();
    // Strong end-of-episode Up Next overlay + 10 s auto-advance countdown.
    static constexpr std::int64_t kUpNextCountdownMs = 10'000;
    std::string nextEpisodeShortLabel() const;
    void resetUpNextState();
    void activateUpNext(ui::FrameTime now);
    void updateUpNextOverlay(ui::FrameTime now, bool paused);
    void rebuildUpNextElement();
    bool handleUpNextKey(ui::RemoteKey key, ui::FrameTime now);
    void advanceToNextEpisode(ui::FrameTime now);
    // Chapter-driven Skip Intro / Skip Recap floating pill.
    void updateSkipSegment(std::int64_t positionNs, std::int64_t durationNs);
    void rebuildSkipSegmentElement();
    bool handleSkipSegmentKey(ui::RemoteKey key, ui::FrameTime now);
    bool showSkipSegmentOverlay() const;

    std::unique_ptr<ShellRuntime> shell_;
    PlayerBinding player_;
    std::shared_ptr<const media::LibraryStore> library_;
    std::function<void(const media::TrackPreference&)> preferenceSink_;
    std::string profileScope_ = media::kLocalProfileScope;
    const ui::TextEngine* textEngine_ = nullptr;
    Phase phase_ = Phase::Idle;
    std::optional<media::DirectPlayBinding> pendingDirectPlay_;
    std::string pendingUri_;
    std::string pendingSourceId_;
    media::PlayIntent pendingIntent_ = media::PlayIntent::PlayDefault;
    std::optional<std::int64_t> pendingCheckpointNs_;
    std::uint64_t pendingPlayGeneration_ = 0;
    // Immutable exact Retry request captured when recovery was entered. A new
    // attempt may only start when its probe proves this same identity.
    struct RetryRequest {
        std::string uri;
        std::string sourceId;
        std::string identity;
        media::IdentityStrength identityStrength = media::IdentityStrength::Unknown;
        std::optional<media::DirectPlayBinding> directPlay;
        int audioIndex = -1;
        std::int64_t positionNs = 0;
    };
    std::optional<RetryRequest> retryRequest_;
    struct PresentedOverlay {
        std::uint64_t revision = 0;
        std::string signature;
    };
    PresentedOverlay presentedOverlay_;
    ui::FrameTime pendingAt_{};
    std::unique_ptr<ui::PlayerHud> hud_;
    std::unique_ptr<ui::ResumePrompt> resumePrompt_;
    ProbeFacts probe_;
    debugapi::ResumeState resume_;
    std::shared_ptr<const player::ChapterNavigation> chapters_;
    int requestedChapter_ = -1;
    std::optional<std::int64_t> positionNs_;
    // The start decision the viewer is answering: the resume position and the
    // audio stream, held apart so one answer never discards the other.
    std::optional<std::int64_t> decisionStartNs_;
    std::optional<int> decisionAudioIndex_;
    // A resume answer is still owed: the offer is the screen to return to after
    // an audio choice, and Back leaves the attempt rather than the chooser.
    bool resumeOfferPending_ = false;
    // One status line per refusal: the audio switch is a transaction the
    // session can refuse after admission, so its verdict is reported once.
    bool audioRefusalReported_ = false;
    // The audio transaction whose pending status was published (its request
    // identity), so "Switching audio…" is shown once and never for an old one.
    std::uint64_t audioStatusRevision_ = 0;
    // Audio switch facts tracked so restoration is only called "restored" when
    // the rollback was observed proven (Restoring -> Refused with a track).
    bool audioRestorePending_ = false;
    int audioRestorePreviousIndex_ = -1;
    std::uint64_t audioAnnouncedRevision_ = 0;
    // The subtitle selection (or -1 for off) waiting for observed confirmation.
    int subtitleNoticeTarget_ = -2;
    // Remembered-track restore for this attempt: what the saved preference
    // still owes the viewer, and the proof that it became active.
    bool audioChoiceOwed_ = false;
    std::string audioChoiceReason_;
    std::string audioChoiceReasonText_;
    bool audioPreferenceRestored_ = false;
    int restoredAudioIndex_ = -1;
    std::optional<int> restoredSubtitleTarget_;
    bool subtitleRestorePending_ = false;
    std::optional<player::SubtitleControls> restoredSubtitleControls_;
    player::SubtitleControls subtitleControls_;
    bool subtitleControlsRestorePending_ = false;
    bool subtitleControlsSavePending_ = false;
    bool audioPreferenceNoticeShown_ = false;
    bool subtitlePreferenceNoticeShown_ = false;
    // Captured when the start is admitted (TransportAccepted), committed only
    // after observed playback. The optional is empty when nothing is owed.
    struct PendingAudioPreference {
        bool valid = false;
        bool restored = false;
        int streamIndex = -1;
        media::TrackPreference preference;
    };
    PendingAudioPreference pendingAudioPreference_;
    PreferenceEvidence preferenceAudio_;
    PreferenceEvidence preferenceSubtitle_;
    // The application's own attempt sequence, one per beginAttempt(); a notice
    // carries it and a new attempt clears the old notice.
    std::uint64_t attempt_ = 0;
    std::optional<PlaybackNotice> notice_;
    std::int64_t noticeShownAtMs_ = 0;
    std::int64_t frameNowMs_ = 0;
    ui::Element noticeRoot_;
    ui::FramePainter painter_;
    ShellRuntime::SceneTransition overlayTransition_;
    AppSnapshot snapshot_;
    std::unique_ptr<ui::RecoverySheet> recoverySheet_;
    player::TerminalReason recoveryReason_ = player::TerminalReason::None;
    // The exact attempt/source a Retry must reopen, and the last verified
    // position it may resume from. Never a substitute edition.
    std::string recoveryUri_;
    std::string recoverySourceId_;
    std::string recoveryIdentity_;
    std::string recoveryDirectPlayItemId_;
    std::optional<std::int64_t> recoveryPositionNs_;
    int snapshotThrottleMs_ = 0;
    std::int64_t lastSnapshotMs_ = -1;
    std::uint64_t lastSnapshotOverlayRev_ = 0;
    Phase lastSnapshotPhase_ = Phase::Idle;
    std::string lastSnapshotShellRoute_;
    std::string lastSnapshotShellFocus_;
    // The last window the application saw, so Retry can begin on the next
    // command without waiting for another open request.
    WindowState lastWindow_;
    // Up Next state for the active episode attempt.
    bool upNextActive_ = false;
    bool upNextDismissed_ = false;
    bool upNextPrewarmed_ = false;
    bool upNextFocusDismiss_ = false;
    std::int64_t upNextRemainingMs_ = kUpNextCountdownMs;
    int upNextShownSeconds_ = 10;
    ui::FrameTime upNextLastTick_{};
    ui::Element upNextRoot_;
    std::optional<SkipSegment> activeSkipSegment_;
    std::vector<int> dismissedSkipChapters_;
    ui::Element skipSegmentRoot_;
    std::int64_t lastObservedPositionNs_ = 0;
    std::int64_t lastObservedDurationNs_ = 0;
};

} // namespace platform
