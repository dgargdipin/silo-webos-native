#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "platform/debug_server.hpp"
#include "player/pipeline_adapter.hpp"
#include "ui/focus.hpp"
#include "media/sources_model.hpp"
#include "ui/add_source_screen.hpp"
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

// Frame-owned shell session. enqueue() is the only cross-thread entry
// (bounded FIFO); step() drains it on the frame thread. The Sources screen is
// the home route: the M2 demonstration shell is a component with a golden and
// is no longer part of navigation.
class ShellRuntime {
public:
    static constexpr std::size_t kMaxQueued = 64;
    // Reserved slots on top of kMaxQueued for Back/LongPress (stop): a saturated
    // source queue must never make navigation unreachable.
    static constexpr std::size_t kMaxQueuedBack = 8;
    // Bounded per-frame command application (FIFO, remainder next frame).
    static constexpr int kMaxCommandsPerFrame = 16;
    // Back on the home route has no screen behind it and the app does not close
    // itself, so it says so on the status line instead of pretending to move.
    static constexpr std::string_view kHomeHint = "Already at home";
    // sourcesPath: when set, the Sources screen is loaded from that JSON file
    // and every mutation must be durable before it is Applied; when empty the
    // list is session-only and says so. The Sources screen is the home route
    // either way, so the former enableSources flag is accepted and ignored.
    explicit ShellRuntime(ui::FrameTime now, std::string sourcesPath = "",
                          bool /*enableSources*/ = false);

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
    // Current route root/focus. The route ids are "sources" (the home route)
    // and "add-source" (the add screen, which is its own route).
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
    std::string route_ = "sources";
    std::string sourcesPath_;
    media::SourcesModel sourcesModel_;
    std::unique_ptr<ui::SourcesScreen> sourcesScreen_;
    // Add-source route, pushed from the Sources screen's fixed add row.
    std::unique_ptr<ui::AddSourceScreen> addScreen_;
    std::optional<media::MediaSource> pendingOpen_;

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
