#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "platform/debug_server.hpp"
#include "player/pipeline_adapter.hpp"
#include "ui/focus.hpp"
#include "media/library_store.hpp"
#include "media/sources_model.hpp"
#include "ui/add_source_screen.hpp"
#include "ui/detail_screen.hpp"
#include "ui/home_screen.hpp"
#include "ui/sources_screen.hpp"
#include "ui/shell_paint.hpp"
#include "ui/text_engine.hpp"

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

// Result of a source mutation, classified by what was actually stored.
// Applied: written durably before the visible model changed. SessionOnly: the
// runtime has no durable path, the model changed in memory only, and the status
// line says so. Rejected: refused or the write failed, and the visible model is
// unchanged.
enum class SourceOutcome { Applied, SessionOnly, Rejected };
struct SourceResult {
    SourceOutcome outcome = SourceOutcome::Rejected;
    std::string reason; // refusal/failure reason, or why nothing was stored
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
    // `sourcesPath`: when set, the source list is loaded from that JSON file
    // and every mutation must be durable before it is Applied; when empty the
    // list is session-only and says so. Home is the landing route either way.
    explicit ShellRuntime(ui::FrameTime now, std::string sourcesPath = "",
                          bool /*enableSources*/ = false);

    // The committed library snapshot Home's Continue Watching and the Detail
    // resume facts read. Owned by the caller (the state worker's committed
    // value); a change rebuilds the two screens that read it.
    void setLibrary(std::shared_ptr<const media::LibraryStore> library);
    // What the last probe reported. Published by the playback owner once its
    // probe answers; the Detail route shows it only for the version whose
    // delivery path was probed.
    void setProbeSummary(ProbeSummary summary);

    // Cross-thread command submission (HTTP workers, physical remote). Every
    // externally initiated mutation goes through this one bounded FIFO and is
    // applied on the frame thread; the caller gets an id to poll, never a
    // claim that the work happened.
    enum class CommandOp { Key, AddSource, RemoveSource };
    struct CommandResult {
        enum class State {
            Idle,
            Pending,
            Applied,
            // Applied in memory only: the runtime has no durable path. The
            // completion of such a mutation is published as Applied with
            // durable=false plus the reason; naming it "session-only" on the
            // wire is the /commands vocabulary in the platform lane
            // (debug_server + main), which maps durable=false to this state.
            SessionOnly,
            Rejected,
            Cancelled,
            Expired,
        };
        std::uint64_t id = 0;
        State state = State::Idle;
        std::string error;
        std::uint64_t routeGeneration = 0;
        // False only when the mutation applied in memory and nothing durable
        // was written. Rejected and Cancelled commands changed nothing.
        bool durable = true;
    };
    // Returns 0 with a reason when the queue is full or the payload is
    // invalid; otherwise the command id.
    std::uint64_t submit(CommandOp op, ui::RemoteKey key, const std::string& uri,
                         std::string& error);
    // Pending until the frame thread applies it; then Applied, Rejected or
    // Cancelled (route changed). Ids outside the queue and the bounded
    // completion retention report Expired. durable (optional) reports whether
    // the outcome is backed by durable storage.
    CommandResult::State completion(std::uint64_t id, std::string& error,
                                    std::uint64_t& routeGeneration,
                                    bool* durable = nullptr) const;
    // The same result as one value, for a frame-owned caller that only polls.
    CommandResult completion(std::uint64_t id) const;
    bool enqueue(ui::RemoteKey key);
    // Frame-owned player input. While set, every admitted key is offered here
    // after the route-generation check: true means the player consumed it (its
    // keys are commands like any other, applied on the frame thread in FIFO
    // order), false means the screen below owns it.
    void setPlayerInput(std::function<bool(ui::RemoteKey, ui::FrameTime)> handler) {
        playerInput_ = std::move(handler);
    }
    // The player taking or releasing the surface invalidates work admitted for
    // the previous input owner, exactly like a route change.
    void playerInputChanged();
    void step(ui::FrameTime now);
    // Current route root/focus. The route ids are "home" (the landing route),
    // "sources" (the managed list), "add-source" and "detail".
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
    RouteFrame paintFrame(ui::FrameTime now, ui::Rgb clear);
    // The production text face. A null or unloaded engine keeps the baked
    // bitmap font, and /state publishes which one painted and why.
    void setTextEngine(const ui::TextEngine* engine) { textEngine_ = engine; }
    // Source management for the debug API / tests: validates through
    // SourcesModel and only then changes the visible list, so a mutation is
    // never reported Applied when its write failed.
    SourceResult addSource(const std::string& uri);
    SourceResult removeSource(const std::string& uri);
    // Recovery retry: re-probes the stored sources (availability comes from the
    // filesystem), leaving the visible list untouched when the store cannot be
    // re-read.
    SourceResult retrySources();
    // Playback failures/status surface on the screen's own status line.
    void setSourceStatus(const std::string& text);
    const std::string& sourceStatus() const;
    // An OpenSelected request from the Sources screen, consumed once by the
    // playback owner (main creates the PlayerSession; the runtime owns UI).
    std::optional<media::MediaSource> takePendingOpen();
    void setPlayerDiagnostics(PlayerDiagnostics diagnostics);
    void setPipelineStats(const player::PipelineStats& stats);
    debugapi::State snapshot(std::uint64_t frames, std::uint64_t presentErrors);

private:
    std::string route_ = "home";
    std::string sourcesPath_;
    media::SourcesModel sourcesModel_;
    std::shared_ptr<const media::LibraryStore> library_;
    // The landing screen and the managed list both stay alive while another
    // route is on top, which is what keeps their focus where the viewer left it.
    std::unique_ptr<ui::HomeScreen> homeScreen_;
    std::unique_ptr<ui::SourcesScreen> sourcesScreen_;
    // Add-source route, pushed from Home or the Sources list's fixed add row.
    std::unique_ptr<ui::AddSourceScreen> addScreen_;
    std::string addReturnRoute_ = "home";
    // Detail route: the item it describes and the exact sources its version
    // rows name, so a selection starts the version the viewer saw.
    std::unique_ptr<ui::DetailScreen> detailScreen_;
    std::string detailItemId_;
    std::vector<ui::DetailVersion> detailVersions_;
    std::vector<media::MediaSource> detailSources_;
    ProbeSummary probeSummary_;
    std::optional<media::MediaSource> pendingOpen_;

    // One Detail model plus the exact saved source of every version row, in
    // the same order, so a selection starts the version the viewer saw.
    struct DetailBuild {
        ui::DetailModel model;
        std::vector<media::MediaSource> sources;
    };
    std::optional<DetailBuild> buildDetail(const std::string& itemId) const;
    ui::PoseSource poseFor(ui::FrameTime now) const;

    ui::HomeModel homeModel() const;
    void refreshHome(ui::FrameTime now);
    // Detail for a library identity or a saved source URI; false when neither
    // the library nor the saved list knows that item.
    bool openDetail(const std::string& itemId, ui::FrameTime now);
    void refreshDetail(ui::FrameTime now);
    // Starts the exact version the Detail row names; false when it cannot play.
    bool playVersion(const std::string& versionId);
    const ui::Element& activeRoot() const;
    const std::string& activeFocusedId() const;

    struct Command {
        std::uint64_t id = 0;
        CommandOp op = CommandOp::Key;
        ui::RemoteKey key = ui::RemoteKey::Enter;
        std::string uri;
        std::uint64_t routeGeneration = 0;
        // When the command was admitted: the delay to application is a measured
        // fact, not a guess.
        std::int64_t admittedNs = 0;
    };
    // Frame-thread clock of the command being applied (0 = none), so finish
    // reports the apply duration it actually took, and the delay the command
    // spent in the FIFO before it started.
    std::int64_t applyStartNs_ = 0;
    std::int64_t applyQueueDelayUs_ = 0;
    void applyCommand(const Command& cmd, ui::FrameTime now);
    // Visible route change: publishes the new id and invalidates work admitted
    // for the previous screen.
    void enterRoute(std::string route);
    // Commits `next` only when it is durable; the visible model never diverges
    // from what was stored. Session-only runtimes commit in memory and say so
    // on the status line.
    SourceResult commitSource(media::SourcesModel next, const char* sessionOnlyStatus,
                             int focusRow = -1);
    // After a retry: close the recovery actions when the row is usable again,
    // otherwise keep them (with the reason) reachable.
    void settleRecovery();
    void finishSourceCommand(std::uint64_t id, const SourceResult& result);
    void finishCommand(std::uint64_t id, CommandResult::State state, std::string error,
                       std::uint64_t generation, bool durable = true);
    // Single admission FIFO: guarded by commandMutex_, drained front-first by
    // step() so commands submitted mid-frame stay behind unapplied ones.
    mutable std::mutex commandMutex_;
    std::deque<Command> commands_;
    std::deque<CommandResult> completions_; // bounded, newest last
    std::uint64_t nextCommandId_ = 1;
    std::uint64_t applyingId_ = 0; // admitted, being applied right now
    // Read by submitting threads, bumped by the frame thread on route change.
    std::atomic<std::uint64_t> routeGeneration_{1};
    std::function<bool(ui::RemoteKey, ui::FrameTime)> playerInput_;
    PlayerDiagnostics diagnostics_;
    player::PipelineStats stats_;
    const ui::TextEngine* textEngine_ = nullptr;
    // Retained frame buffers: a warm frame allocates nothing.
    ui::FramePainter painter_;
};

} // namespace platform
