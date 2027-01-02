#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ether/catalog.hpp"
#include "ether/artwork.hpp"
#include "ether/auth_flow.hpp"
#include "media/play_intent.hpp"
#include "platform/debug_server.hpp"
#include "player/pipeline_adapter.hpp"
#include "ui/focus.hpp"
#include "media/library_store.hpp"
#include "media/sources_model.hpp"
#include "media/state_worker.hpp"
#include "ui/add_source_screen.hpp"
#include "ui/detail_screen.hpp"
#include "ui/detail_version_menu.hpp"
#include "ui/exit_confirm.hpp"
#include "ui/home_context_menu.hpp"
#include "ui/ether_settings_screen.hpp"
#include "ui/home_screen.hpp"
#include "ui/search_screen.hpp"
#include "ui/sources_screen.hpp"
#include "ui/shell_paint.hpp"
#include "ui/text_engine.hpp"
#include "ui/top_bar.hpp"

namespace platform {

struct SubtitleEntry {
    int streamIndex = 0;
    std::string codec;
};
enum class SubtitlePath { None, EmbeddedText, EmbeddedBitmap, Sidecar };

// What the player actually did with subtitles/tracks (filled by the media
// path; empty in the idle shell).
struct PlayerDiagnostics {
    std::vector<SubtitleEntry> subtitleInventory;
    SubtitlePath servedPath = SubtitlePath::None;
    std::uint64_t packets = 0, decoded = 0, bitmapBuffered = 0;
    bool cueVisible = false;
    ui::Rect cueRect;
    std::int64_t cuePtsNs = -1;
    std::optional<int> audioStreamIndex, subtitleStreamIndex;
};

// player JSON for /state: pipeline counters + subtitle/track diagnostics.
std::string playerSnapshotJson(const player::PipelineStats& stats,
                               const PlayerDiagnostics& diagnostics);

// Result of a source mutation, classified by what the store actually did. The
// store owns it (media::SourceOutcome): Rejected changed nothing, SessionOnly
// is in memory only, Applied is durable, and DurabilityUncertain means the
// rename may already be on disk and the store was re-read to adopt its state.
using SourceOutcome = media::SourceOutcome;

// What the player did with one admitted key. Consumed is not "applied": an
// action it refused, or one that had no effect, reports that with the reason so
// the command result never certifies a key press that did nothing.
struct KeyResult {
    enum class Kind { NotConsumed, Applied, Refused };
    Kind kind = Kind::NotConsumed;
    std::string reason;
    // A bool binding means "consumed is applied"; an owner that can tell a
    // refusal apart returns the explicit form.
    KeyResult(bool consumed) : kind(consumed ? Kind::Applied : Kind::NotConsumed) {}
    static KeyResult applied() { return KeyResult(true); }
    static KeyResult refused(std::string reason) {
        KeyResult result(false);
        result.kind = Kind::Refused;
        result.reason = std::move(reason);
        return result;
    }
};

// What the last probe reported about the version it opened. `reported` is
// false until an attempt's probe answered; a fact it could not report stays at
// its zero/empty value and the Detail screen names it "unknown" instead of
// inventing it from the URI.
struct ProbeSummary {
    bool reported = false;
    std::string uri; // the delivery path this summary belongs to
    std::string videoCodec;
    int width = 0;
    int height = 0;
    int audioTracks = 0;
    int subtitleTracks = 0;
    bool chaptersKnown = false;
    int chapterCount = 0;
};

// Visible outcome of the asynchronous Ether settings save (M4).
enum class EtherSettingsSaveState {
    Idle,
    Saving,
    Saved,
    Failed,
    SessionOnly,
    DurabilityUncertain,
};
struct EtherSettingsSaveStatus {
    EtherSettingsSaveState state = EtherSettingsSaveState::Idle;
    std::string error;
};

// Frame-owned shell session. enqueue() is the only cross-thread entry
// (bounded FIFO); step() drains it on the frame thread. The Home route is the
// landing screen; the Sources screen (where links are managed) is reached from
// it and is no longer the route the app opens on.
class ShellRuntime {
public:
    static constexpr std::size_t kMaxQueued = 64;
    // Reserved slots on top of kMaxQueued for Back/LongPress (stop): a saturated
    // source queue must never make navigation unreachable.
    static constexpr std::size_t kMaxQueuedBack = 8;
    // Bounded per-frame command application (FIFO, remainder next frame).
    static constexpr int kMaxCommandsPerFrame = 16;
    // Continue Watching is bounded like the source list: the rail scrolls, the
    // model does not grow with the library.
    static constexpr std::size_t kMaxContinueWatching = 20;
    // `sourcesPath`: when set, the source list is loaded from that JSON file for
    // the first paint. Mutations are never written from here: they are admitted
    // to the state store (setSourceStore) and only its committed answer changes
    // the visible list. With no store bound the list is session-only and says
    // so. Home is the landing route either way.
    explicit ShellRuntime(ui::FrameTime now, std::string sourcesPath = "",
                          bool /*enableSources*/ = false);
    // The one worker-owned source store. Every mutation is admitted to it and
    // the visible list, the status line and the command result follow its
    // committed answer on a later step; the frame thread never writes. The
    // worker must outlive the runtime. Unset means session-only.
    void setSourceStore(media::StateWorker* store);

    // The committed library snapshot Home's Continue Watching and the Detail
    // resume facts read. Owned by the caller (the state worker's committed
    // value); a change rebuilds the two screens that read it.
    void setLibrary(std::shared_ptr<const media::LibraryStore> library);
    // Reconciles the private durable pinned selectors loaded from the
    // versioned sidecar. Scope keys prevent cross-profile inheritance; the
    // selector is never displayed or logged.
    void setDirectPlayPins(std::vector<media::DirectPlayPin> pins);
    // Persists one proven exact-pinned selector through the state worker.
    void setDirectPlayPinSink(std::function<void(const media::DirectPlayPin&)> sink);
    // Live grant renewal result sink (frame thread). Called with either the
    // rotated binding or a typed failure reason; never carries URL/handle/token.
    void setEtherRenewalResultSink(
        std::function<void(std::uint64_t attempt, std::uint64_t oldGeneration,
                           const media::DirectPlayBinding* renewed,
                           const std::string& reasonCode, const std::string& detail)>
            sink);
    // The Ether connection (main constructs it from persisted settings). The
    // runtime hands the session to its catalogue worker; every request runs
    // off the frame thread and a configured session starts one Home request.
    void setEtherSession(ether::EtherSession session);
    void setEtherHomeCachePath(std::string path) {
        if (catalogue_) catalogue_->setHomeCachePath(std::move(path));
    }
    void setAutoLiveVersions(bool enabled) { autoLiveVersions_ = enabled; }
    void setArtworkCacheDirectory(std::string dir);
    // Persists the owner's settings (and keeps profile scope current) without
    // the runtime touching the filesystem itself.
    void setEtherSettingsSink(std::function<void(const ether::EtherSettings&)> sink);
    // Binds the off-frame atomic settings writer used by the Settings route.
    // An empty path means session-only persistence (the change applies in
    // memory and the durability warning is visible).
    void setEtherSettingsPersistence(std::string path);
    // Durable appearance sidecar path (empty = session-only). Applied through
    // the small versioned display store; never touches library/preferences.
    void setDisplaySettingsPersistence(std::string path) {
        displaySettingsPath_ = std::move(path);
    }
    EtherSettingsSaveStatus etherSettingsSaveStatus() const;
    // Stable profile scope for the catalogue/track records: local-only while
    // Ether is unconfigured, otherwise {server, account, profile}.
    std::string etherProfileScope() const;
    // What the last probe reported. Published by the playback owner once its
    // probe answers; the Detail route shows it only for the version whose
    // delivery path was probed.
    void setProbeSummary(ProbeSummary summary);

    // Cross-thread command submission (HTTP workers, physical remote). Every
    // externally initiated mutation goes through this one bounded FIFO and is
    // applied on the frame thread; the caller gets an id to poll, never a
    // claim that the work happened.
    enum class CommandOp { Key, AddSource, RemoveSource, OpenSource };
    struct CommandResult {
        enum class State {
            Idle,
            Pending,
            Applied,
            // Applied in memory only: nothing durable was written, and the
            // reason says why.
            SessionOnly,
            Rejected,
            // The store's rename may have landed while its barrier failed: the
            // visible list is the state the store was re-read to hold, and no
            // further source mutation is admitted until it is reconciled.
            DurabilityUncertain,
            // A key the player consumed but that applied nothing (a refused
            // seek, a control that had no effect). Not an applied command.
            NoEffect,
            Cancelled,
            Expired,
        };
        std::uint64_t id = 0;
        State state = State::Idle;
        std::string error;
        std::uint64_t routeGeneration = 0;
    };
    // Returns 0 with a reason when the queue is full or the payload is
    // invalid; otherwise the command id.
    std::uint64_t submit(CommandOp op, ui::RemoteKey key, const std::string& uri,
                         std::string& error);
    // Pending until the frame thread applies it; then Applied, SessionOnly,
    // DurabilityUncertain, NoEffect, Rejected or Cancelled (route changed). Ids
    // outside the queue and the bounded completion retention report Expired.
    CommandResult::State completion(std::uint64_t id, std::string& error,
                                    std::uint64_t& routeGeneration) const;
    // The same result as one value, for a frame-owned caller that only polls.
    CommandResult completion(std::uint64_t id) const;
    bool enqueue(ui::RemoteKey key);
    // Frame-owned player input. While set, every admitted key is offered here
    // after the route-generation check: NotConsumed means the screen below owns
    // it, Applied means its command is applied, and Refused means the player
    // consumed the key but the action did not take effect (the reason is the
    // command's result, never a silent Applied).
    void setPlayerInput(std::function<KeyResult(ui::RemoteKey, ui::FrameTime)> handler) {
        playerInput_ = std::move(handler);
    }
    // The player taking or releasing the surface invalidates work admitted for
    // the previous input owner, exactly like a route change.
    void playerInputChanged();
    void step(ui::FrameTime now);
    // Current route root/focus. The route ids are "home" (the landing route),
    // "sources" (the managed list), "add-source", "detail" and "search".
    const ui::Element& root() const;
    const std::string& focusedId() const;
    const std::string& route() const { return route_; }
    // Ordered paint list for the active route.
    std::vector<ui::PaintRect> paint(ui::FrameTime now, ui::Rgb clear) const;
    // One frame the production renderer draws: the same route paint plus the
    // glyph quads a textured painter samples from the atlas. The full-canvas
    // clear is the first rectangle, so a playback overlay (which never clears)
    // is built by the overlay painter instead.
    struct RouteFrame {
        std::vector<ui::PaintRect> rectangles;
        std::vector<ui::GlyphQuad> glyphs;
        bool textOk = true;
        std::string textError;
    };
    // Retain only the last settled draw list. No GPU readback or extra framebuffer.
    struct SceneTransition {
        RouteFrame previous;
        std::string scene;
        ui::FrameTime start{};
        bool active = false;
        void apply(RouteFrame& frame, std::string_view next, ui::FrameTime now,
                   bool overlay, bool changed = true);
    };
    RouteFrame paintFrame(ui::FrameTime now, ui::Rgb clear);
    // The production text face. A null or unloaded engine keeps the baked
    // bitmap font, and /state publishes which one painted and why.
    void setTextEngine(const ui::TextEngine* engine) { textEngine_ = engine; }
    // One queued playback request: the exact source, the viewer's explicit
    // intent from Detail/retry, its typed exact-edition checkpoint, and the
    // monotonic play-intent generation that admitted it. A superseded intent
    // can never be consumed or opened.
    struct PendingPlay {
        media::MediaSource source;
        media::PlayIntent intent = media::PlayIntent::PlayDefault;
        std::optional<std::int64_t> checkpointNs;
        std::uint64_t generation = 0;
    };
    // An OpenSelected request from the Sources screen, consumed once by the
    // playback owner (main creates the PlayerSession; the runtime owns UI).
    std::optional<media::MediaSource> takePendingOpen();
    // Typed form consumed by Application: carries the explicit intent and the
    // exact-edition position through async resolution to the player command.
    std::optional<PendingPlay> takePendingPlay();
    // True while `generation` is still the latest admitted play intent.
    bool isPlayIntentCurrent(std::uint64_t generation) const {
        return generation != 0 && generation == playIntentGeneration_;
    }
    std::uint64_t playIntentGeneration() const { return playIntentGeneration_; }
    // Opens a saved source by its exact URI, the same admission a selected row
    // uses. False when no saved source matches (nothing is opened on a guess).
    bool openSavedSource(const std::string& uri);
    // Opens the Search route from the current route (Home or Detail). Back
    // returns to that origin, never a hard-coded Home.
    bool openSearch();
    // Returns from the player to the versions of one exact source: keeps an
    // already-open Detail for it (with the version row focused), otherwise
    // opens Detail for that saved/library source. Never starts a version.
    bool openVersionsForSource(const std::string& sourceId, const std::string& uri,
                               ui::FrameTime now);
    bool openDetailForItem(const std::string& itemId, ui::FrameTime now) {
        return openDetail(itemId, now);
    }
    // True when openVersionsForSource can show a version list for this exact
    // source. A direct-source attempt with no saved/library entry returns
    // false so recovery offers an honest Back instead of a fake Versions action.
    bool hasVersionsForSource(const std::string& sourceId, const std::string& uri) const;
    // Exact Retry after a direct-play failure: fresh authorization for the
    // pinned edition/representation/validator, never another edition or URL.
    bool retryEtherDirectPlay(const std::string& itemId, const std::string& fileId);
    // Exact Retry bound to the prior verified binding (scope/item/edition/
    // representation/length/etag) and the last verified position. Never falls
    // back to the latest offer or an Auto rerun.
    bool retryEtherDirectPlayBinding(const media::DirectPlayBinding& prior,
                                     std::int64_t verifiedPositionNs);
    // Application's player takes/releases the surface: invalidates unresolved
    // play intents and any staged open so a late grant cannot fire afterwards.
    void setPlayerSurfaceOwned(bool owned);
    // Single-flight live renewal of an active direct-play binding keyed by
    // (attempt, oldGrantGeneration). The catalogue worker performs the request;
    // the result reaches the sink on a later frame.
    bool requestEtherGrantRenewal(const media::DirectPlayBinding& binding,
                                  std::uint64_t attempt, std::uint64_t oldGeneration);
    // Committed UTF-8 text from a platform keyboard (LG IME). Only the Search
    // route accepts it; valid text is inserted intact and invalid or oversized
    // text is refused with a visible error and nothing changes.
    bool commitSearchText(std::string_view text, std::string& error);
    // Platform keyboard (LG IME) BackSpace / Search-submit / Voice-panel hooks.
    bool eraseSearchBackward();
    void submitSearchFromIme();
    void onImePanelHidden();
    void setNativeImeAvailable(bool available);
    std::string searchQuery() const;
    std::string activeImeText() const;
    void setSearchStatus(const std::string& text);
    void setVoiceInputHandler(std::function<void()> handler);
    // Home Exit flow: Back on the landing route opens the native confirmation.
    // `exitConfirmationPending` is true while the prompt is up; Cancel clears it
    // and leaves the route/focus untouched. `exitConfirmed` becomes true only
    // when the viewer chooses Exit; main routes both into PlatformClose.
    // `exitRequested` remains true for either state (a Back requested the
    // platform exit flow), so existing diagnostics remain meaningful.
    bool exitConfirmationPending() const { return exitConfirm_ != nullptr; }
    bool exitConfirmed() const { return exitConfirmed_; }
    bool exitRequested() const { return exitConfirm_ != nullptr || exitConfirmed_; }
    // Off-frame Ether watched scrobble (POST /api/v2/watched/{id}).
    void reportEtherWatched(const std::string& contentId);
    void reportEtherProgress(const std::string& contentId, double positionSeconds,
                             double durationSeconds, bool played, bool refresh = false);
    // Next-episode discovery, 85% same-pack pre-warm, and instant handoff.
    void notifyPlaybackStarted(const std::string& itemId);
    std::optional<ether::TitleCard> nextEpisodeForPlayback() const { return nextEpisode_; }
    std::vector<ether::SkipMarker> markersForPlayback() const;
    void prewarmNextEpisode();
    bool startNextEpisode(ui::FrameTime now);
    // Series id resolution for per-series audio/subtitle preference sync and fallback.
    std::string etherSeriesIdForItem(const std::string& itemId) const;
    std::string etherDisplayTitleForItem(const std::string& itemId) const;
    void reportEtherAudioPref(const std::string& seriesId, const std::string& language);
    void reportEtherSubtitlePref(const std::string& seriesId, const std::string& language,
                                 bool explicitOff);
    // Close coordinator wiring: stop accepting commands, cancel in-flight
    // network catalogue work, and report/join the catalogue worker.
    void stopAcceptingCommands();
    void requestNetworkStop();
    bool shutdownSettled() const;
    bool joinShutdownIfStopped();
    // Playback failures/status surface on the screens' own status line.
    void setSourceStatus(const std::string& text);
    const std::string& sourceStatus() const;
    void setPlayerDiagnostics(PlayerDiagnostics diagnostics);
    void setPipelineStats(const player::PipelineStats& stats);
    debugapi::State snapshot(std::uint64_t frames, std::uint64_t presentErrors,
                             bool includePlayer = true, bool includeElements = true);

private:
    std::string route_ = "home";
    std::unique_ptr<ui::ExitConfirm> exitConfirm_;
    std::unique_ptr<ui::HomeContextMenu> homeContextMenu_;
    std::unique_ptr<ui::DetailVersionMenu> detailVersionMenu_;
    bool etherDirectResumeFromHome_ = false;
    bool exitConfirmed_ = false;
    std::atomic<bool> closing_{false};
    std::string sourcesPath_;
    std::string displaySettingsPath_;
    media::SourcesModel sourcesModel_;
    std::string homeStatus_;
    std::shared_ptr<const media::LibraryStore> library_;
    // The landing screen and the managed list both stay alive while another
    // route is on top, which is what keeps their focus where the viewer left it.
    std::unique_ptr<ui::HomeScreen> homeScreen_;
    std::unique_ptr<ui::SourcesScreen> sourcesScreen_;
    // Add-source route, pushed from Home or the Sources list's fixed add row.
    std::unique_ptr<ui::AddSourceScreen> addScreen_;
    std::string addReturnRoute_ = "home";
    // Search route: its edit model, index and recent searches stay alive so
    // Back from a result's Detail restores the query, result focus and window.
    std::unique_ptr<ui::SearchScreen> searchScreen_;
    std::string searchReturnRoute_ = "home";
    // Detail route: the item it describes and the exact sources its version
    // rows name, so a selection starts the version the viewer saw.
    std::unique_ptr<ui::DetailScreen> detailScreen_;
    std::string detailItemId_;
    std::string detailReturnRoute_ = "home";
    std::vector<ui::DetailVersion> detailVersions_;
    std::vector<media::MediaSource> detailSources_;
    // Ether catalogue state owned off the frame thread; the screens read only
    // the immutable snapshots published by step().
    std::unique_ptr<ether::CatalogueService> catalogue_;
    ether::Artwork artwork_;
    ether::Transport artworkTransport_;
    ether::EtherSettings etherSettings_;
    std::function<void(const ether::EtherSettings&)> etherSettingsSink_;
    std::unique_ptr<ether::SettingsWriter> settingsWriter_;
    bool settingsPersistenceConfigured_ = false;
    std::uint64_t activeSettingsSaveId_ = 0;
    bool settingsSavePending_ = false;
    ether::EtherSettings pendingEtherSettings_;
    EtherSettingsSaveState settingsSaveState_ = EtherSettingsSaveState::Idle;
    std::string settingsSaveError_;
    std::unique_ptr<ui::EtherSettingsScreen> etherSettingsScreen_;
    std::string etherSettingsReturnRoute_ = "home";
    bool etherSettingsReturnViaBar_ = true;
    std::string etherSettingsBarFocusId_ = std::string(ui::kTopBarEtherId);
    // Off-frame auth worker for QR device pairing, password login, and logout.
    std::unique_ptr<ether::AuthFlowService> authFlow_;
    std::uint64_t activeAuthStartId_ = 0;
    std::uint64_t activeAuthPollId_ = 0;
    std::uint64_t activeAuthPasswordId_ = 0;
    ether::DeviceAuthSession activeDeviceAuth_;
    bool deviceAuthActive_ = false;
    ui::FrameTime deviceAuthExpiresAt_{};
    ui::FrameTime deviceAuthNextPollAt_{};
    int deviceAuthLastShownSec_ = -1;
    void applyAuthFlowUpdates(ui::FrameTime now);
    void startEtherDeviceAuth(const ether::EtherSettings& settings, ui::FrameTime now);
    void resetEtherDeviceAuth();
    std::uint64_t lastCatalogueRevision_ = 0;
    bool homeDirty_ = false;
    bool searchDirty_ = false;
    // Root-only Skyline top bar state (P0-1). Focus lives either in the bar or
    // in the root's content; the screen retains its content bookmark.
    bool topBarFocused_ = false;
    std::string topBarFocusId_ = std::string(ui::kTopBarHomeId);
    bool homeBookmarkTopBar_ = false;
    std::string homeBookmarkTopBarId_ = std::string(ui::kTopBarHomeId);
    std::string addReturnFocusId_;
    bool searchReturnViaBar_ = false;
    std::string searchReturnBarFocusId_;
    mutable ui::Element chromeRoot_;
    mutable bool chromeValid_ = false;
    // Fast-path cache for ShellRuntime::paintFrame: skips FreeType shaping,
    // kerning, and word-wrap when the route tree, focus pose, artwork revision,
    // and clear color are unchanged between frames.
    RouteFrame cachedPaintFrame_;
    std::uint64_t cachedPaintHash_ = 0;
    std::uint32_t cachedPaintAge_ = 0;
    bool hasCachedPaintFrame_ = false;
    // The catalogue Detail currently on screen and its fetch state.
    std::string etherDetailContentId_;
    ether::CatalogueState etherDetailState_ = ether::CatalogueState::Unconfigured;
    std::string etherDetailReasonCode_ = "unconfigured";
    std::string etherDetailReason_;
    std::uint64_t etherDetailRequestId_ = 0;
    // TV series drill-down state on the Detail route:
    //   level 0: series seasons (!etherSeriesSeason_)
    //   level 1: season episodes (etherSeriesSeason_.has_value())
    //   level 2: episode detail (!etherReturnSeriesId_.empty())
    mutable std::string etherSeasonsRequestedId_;
    std::optional<int> etherSeriesSeason_;
    std::string etherSeriesSeasonTitle_;
    mutable std::pair<std::string, int> etherEpisodesRequestedKey_{{}, -1};
    std::string etherReturnSeriesId_;
    std::string etherFocusEpisodeId_;
    std::string activeCollectionId_;
    std::string activeCollectionTitle_;
    std::string etherCollectionsError_;
    std::string etherLibrariesError_;
    std::string etherLiveVersionsLoadingId_;
    bool autoLiveVersions_ = false;
    std::unordered_set<std::string> etherAutoLiveAttempted_;
    void maybeAutoLoadLiveVersions(const std::string& itemId);
    std::optional<int> etherReturnSeriesSeason_;
    std::string etherReturnSeriesSeasonTitle_;
    mutable std::map<std::string, ether::SeriesChild> etherEpisodeMeta_;
    mutable std::map<std::string, std::string> etherEpisodeSeriesId_;
    // Live Ether catalog search state (GET /api/v2/catalog?q=...&limit=24).
    std::string etherSearchQuery_;
    std::uint64_t etherSearchRequestId_ = 0;
    std::vector<ether::SeriesChild> etherSearchResults_;
    void syncEtherSearch();
    // Ether direct-play grant resolution state (off-frame via CatalogueService).
    struct PendingEtherGrant {
        std::uint64_t requestId = 0;
        std::string itemId;
        std::string fileId;
        std::string versionRowId;
        std::string selection; // auto | explicit
        std::string title;
        std::string versionLabel;
        bool exactPinned = false;
        std::uint64_t attempt = 0;
        std::uint64_t oldGrantGeneration = 0;
        // Monotonic play-intent generation this grant resolves for; a result
        // from a superseded generation is discarded and never staged/published.
        std::uint64_t generation = 0;
        media::PlayIntent intent = media::PlayIntent::PlayDefault;
        std::optional<std::int64_t> checkpointNs;
    };
    std::optional<PendingEtherGrant> pendingEtherGrant_;
    std::string activePlaybackItemId_;
    std::uint64_t nextEpisodeRequestId_ = 0;
    std::optional<ether::TitleCard> nextEpisode_;
    std::uint64_t nextPrewarmRequestId_ = 0;
    std::string nextPrewarmItemId_;
    std::optional<media::DirectPlayBinding> prewarmedNextBinding_;
    std::string prewarmedNextItemId_;
    struct PendingEtherRenewal {
        std::uint64_t requestId = 0;
        std::uint64_t attempt = 0;
        std::uint64_t oldGeneration = 0;
        media::DirectPlayBinding base;
        std::string title;
        std::string versionLabel;
    };
    std::map<std::uint64_t, PendingEtherRenewal> pendingEtherRenewals_;
    std::string etherGrantStatus_;
    std::string etherGrantReasonCode_;
    // Last resolved pin per stable scope+item, used for exact Retry/Resume.
    // Private transport capabilities stay in memory only; never serialized.
    std::map<std::string, media::DirectPlayBinding> etherPins_;
    // Private durable pinned selectors reconciled from the committed sidecar.
    // Keyed by stable identity (scope|item|edition|representation); lookups
    // always filter the current scope key.
    std::map<std::string, media::DirectPlayPin> durablePins_;
    std::function<void(const media::DirectPlayPin&)> directPlayPinSink_;
    std::function<void(std::uint64_t, std::uint64_t, const media::DirectPlayBinding*,
                       const std::string&, const std::string&)>
        etherRenewalResultSink_;
    std::vector<std::string> detailEtherFileIds_;
    const media::DirectPlayPin* lookupPin(const std::string& scopeKey,
                                          const std::string& itemId) const;
    bool requestEtherGrant(const std::string& itemId, const std::string& fileId,
                           const std::string& versionRowId,
                           media::PlayIntent intent = media::PlayIntent::PlayDefault,
                           std::optional<std::int64_t> checkpointNs = std::nullopt);
    bool requestEtherAutoGrant(const std::string& itemId, const std::string& versionRowId,
                               media::PlayIntent intent = media::PlayIntent::PlayDefault,
                               std::optional<std::int64_t> checkpointNs = std::nullopt);
    bool requestEtherExactBinding(const media::DirectPlayBinding& prior,
                                  std::int64_t verifiedPositionNs);
    void publishDirectPlayPin(const media::DirectPlayBinding& binding,
                              const std::string& title, const std::string& versionLabel);
    void cancelPendingEtherRenewals();
    void cancelPendingEtherGrant();
    void handleEtherGrantResult(const ether::CatalogueResult& result, ui::FrameTime now,
                                bool& changed);
    void openEtherSettings();
    void applyEtherSettings(const ether::EtherSettings& submitted);
    void applyEtherSettingsNow(const ether::EtherSettings& next);
    void applyEtherSettingsSaveUpdates(ui::FrameTime now);
    std::string etherSettingsSaveText() const;
    void cancelEtherDetailRequest();
    void clearEtherDetailTracking();
    void applyCatalogueUpdates(ui::FrameTime now);
    void refreshCatalogueViews(ui::FrameTime now);
    std::string catalogueStatusText() const;
    bool isCatalogueItem(const std::string& itemId) const;
    bool isKnownSeriesItem(const std::string& itemId) const;
    bool isRootRoute() const {
        return route_ == "home" || route_ == "libraries" || route_ == "collections" ||
               route_ == "sources";
    }
    bool isShelfRootRoute() const {
        return route_ == "home" || route_ == "libraries" || route_ == "collections";
    }
    ui::HomeModel librariesModel() const;
    ui::HomeModel collectionsModel() const;
    void refreshActiveShelf(ui::FrameTime now);
    std::string selectedTabId() const;
    ui::TopBarState topBarState() const;
    void ensureChrome() const;
    void invalidateChrome() const { chromeValid_ = false; }
    bool handleRootChromeKey(ui::RemoteKey key, ui::FrameTime now);
    void focusTopBar();
    void backToHomeBookmark();
    ProbeSummary probeSummary_;
    std::optional<PendingPlay> pendingPlay_;
    std::uint64_t playIntentGeneration_ = 0;
    bool playerSurfaceOwned_ = false;
    std::uint64_t homeInteractionSignature_ = 0;
    std::uint64_t detailInteractionSignature_ = 0;
    std::uint64_t sourcesInteractionSignature_ = 0;
    void invalidatePlayIntent();
    void stagePendingPlay(const media::MediaSource& source, media::PlayIntent intent,
                          std::optional<std::int64_t> checkpointNs);
    struct DetailBuild;
    std::optional<media::DirectPlaySelector> etherSelectorForItem(const std::string& itemId) const;
    std::string etherEntryTitle(const media::LibraryEntry& entry) const;
    const media::DirectPlayPin* findPinForSelector(const media::DirectPlaySelector& selector) const;
    std::optional<std::int64_t> resolveEtherResumeNs(const std::string& scopeKey,
                                                     const std::string& itemId) const;
    bool buildEtherDetail(const std::string& itemId, const media::DirectPlaySelector& selector,
                          const media::LibraryEntry* entry, DetailBuild& out) const;

    // One Detail model plus the exact saved source of every version row, in
    // the same order, so a selection starts the version the viewer saw.
    struct DetailBuild {
        ui::DetailModel model;
        std::vector<media::MediaSource> sources;
        std::vector<std::string> etherFileIds;
    };
    std::optional<DetailBuild> buildDetail(const std::string& itemId) const;
    ui::PoseSource poseFor(ui::FrameTime now) const;

    ui::HomeModel homeModel() const;
    void refreshHome(ui::FrameTime now);
    void prefetchHomeArtwork();
    std::vector<ui::SearchItem> searchItems() const;
    void refreshSearch();
    bool openSearchResult(const std::string& key, ui::FrameTime now);
    // Detail for a library identity or a saved source URI; false when neither
    // the library nor the saved list knows that item.
    bool openDetail(const std::string& itemId, ui::FrameTime now);
    void refreshDetail(ui::FrameTime now);
    // Starts the exact version the Detail row names with the explicit viewer
    // intent; false when it cannot play.
    bool playVersion(const std::string& versionId,
                     media::PlayIntent intent = media::PlayIntent::PlayDefault,
                     std::optional<std::int64_t> checkpointNs = std::nullopt);
    const ui::Element& activeRoot() const;
    const std::string& activeFocusedId() const;

    struct Command {
        std::uint64_t id = 0;
        CommandOp op = CommandOp::Key;
        ui::RemoteKey key = ui::RemoteKey::Enter;
        std::string uri;
        std::uint64_t routeGeneration = 0;
        // Presented interaction captured at admission: activation is applied
        // only against the same visible, enabled target and layer revision.
        std::uint64_t interactionRevision = 0;
        std::string interactionOwner;
        std::string interactionTarget;
        bool interactionUsable = false;
        // When the command was admitted: the delay to application is a measured
        // fact, not a guess.
        std::int64_t admittedNs = 0;
    };
    struct PresentedInteraction {
        std::uint64_t revision = 0;
        std::string owner;
        std::string target;
        bool usable = false;
    };
    PresentedInteraction presentedInteraction_;
    std::string presentedTargetId() const;
    PresentedInteraction currentPresentedInteraction() const;
    void publishPresentedInteraction(bool topologyChanged = false);
    bool interactionStillPresented(const Command& cmd) const;
    std::uint64_t lastActivationRevision_ = 0;
    std::string lastActivationOwner_;
    std::string lastActivationTarget_;
    int lastActivationKey_ = -1;
    // Frame-thread clock of the command being applied (0 = none), so finish
    // reports the apply duration it actually took, and the delay the command
    // spent in the FIFO before it started.
    std::int64_t applyStartNs_ = 0;
    std::int64_t applyQueueDelayUs_ = 0;
    void applyCommand(const Command& cmd, ui::FrameTime now);
    // Visible route change: publishes the new id and invalidates work admitted
    // for the previous screen.
    void enterRoute(std::string route);
    // The store a source mutation waits on: which command its committed answer
    // finishes, stable focus/target ids, and any follow-up it owes.
    struct PendingSource {
        enum class After { None, SettleRecovery, SettleRemoval };
        std::uint64_t commandId = 0;
        // Stable source id to focus after an add (never an old row index).
        std::string focusSourceId;
        After after = After::None;
        // Stable target of a recovery Retry/Remove confirmation.
        std::string targetSourceId;
        // An add submitted from the Add-source form: the form and its draft
        // stay until the durable result lands, and a refusal keeps it open.
        bool fromAddForm = false;
        std::string addReturnRoute;
    };
    // Command currently owning the add-source form, 0 when none is pending.
    std::uint64_t activeAddCommandId_ = 0;
    // Admits one source mutation to the store (or, with no store bound, applies
    // it in memory as session-only). Frame thread; never writes.
    void admitSource(CommandOp op, std::string uri, PendingSource pending);
    // Admits a re-read of the stored list (recovery retry) for one stable row.
    void admitReload(std::uint64_t commandId, std::string targetSourceId);
    // The store's answers for mutations admitted here: the visible list, the
    // status line and the command result change only here.
    void adoptSourceCommits(ui::FrameTime now);
    // Commits `commit` as this runtime's visible state and finishes its command.
    void adoptSourceCommit(const media::SourceCommit& commit, const PendingSource& pending,
                           ui::FrameTime now);
    // Outstanding-source bookkeeping, under commandMutex_ because a poller on
    // another thread reads it.
    void markAwaitingStore(std::uint64_t commandId);
    void clearAwaitingStore(std::uint64_t commandId);
    // After a retry: close the recovery actions when the stable target is
    // usable again, close/refuse when it disappeared, otherwise keep them (with
    // the reason) reachable.
    void settleRecovery(const std::string& targetSourceId, ui::FrameTime now);
    void finishCommand(std::uint64_t id, CommandResult::State state, std::string error,
                       std::uint64_t generation);
    // Single admission FIFO: guarded by commandMutex_, drained front-first by
    // step() so commands submitted mid-frame stay behind unapplied ones.
    mutable std::mutex commandMutex_;
    std::deque<Command> commands_;
    std::deque<CommandResult> completions_; // bounded, newest last
    std::uint64_t nextCommandId_ = 1;
    std::uint64_t applyingId_ = 0; // admitted, being applied right now
    // Commands a source mutation is still outstanding for: admitted, but the
    // store has not answered, so they are pending rather than expired.
    std::deque<std::uint64_t> awaitingStore_;
    std::unordered_map<std::uint64_t, PendingSource> pendingSources_;
    media::StateWorker* sourceStore_ = nullptr;
    // The last committed source answer /state publishes, so a session-only or
    // uncertain mutation can never be read there as stored.
    SourceOutcome lastSourceOutcome_ = SourceOutcome::Rejected;
    std::string lastSourceError_;
    bool reportedSourceOutcome_ = false;
    // Read by submitting threads, bumped by the frame thread on route change.
    std::atomic<std::uint64_t> routeGeneration_{1};
    std::function<KeyResult(ui::RemoteKey, ui::FrameTime)> playerInput_;
    std::function<void()> voiceInputHandler_;
    bool nativeImeAvailable_ = false;
    bool imePanelRequested_ = false;
    PlayerDiagnostics diagnostics_;
    player::PipelineStats stats_;
    const ui::TextEngine* textEngine_ = nullptr;
    SceneTransition routeTransition_;
    // Retained frame buffers: a warm frame allocates nothing.
    ui::FramePainter painter_;
};

} // namespace platform
