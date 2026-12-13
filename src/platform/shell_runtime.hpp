#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "platform/debug_server.hpp"
#include "player/pipeline_adapter.hpp"
#include "ui/focus.hpp"
#include "media/sources_model.hpp"
#include "ui/shell.hpp"
#include "ui/add_source_screen.hpp"
#include "ui/sources_screen.hpp"
#include "ui/shell_paint.hpp"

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

// Frame-owned shell session. enqueue() is the only cross-thread entry
// (bounded FIFO); step() drains it on the frame thread.
class ShellRuntime {
public:
    static constexpr std::size_t kMaxQueued = 64;
    // Reserved slots on top of kMaxQueued for Back/LongPress (stop): a saturated
    // source queue must never make navigation unreachable.
    static constexpr std::size_t kMaxQueuedBack = 8;
    // Bounded per-frame command application (FIFO, remainder next frame).
    static constexpr int kMaxCommandsPerFrame = 16;
    // sourcesPath: when set, the Sources screen is the initial route (its
    // model is loaded from that JSON file); otherwise the M2 shell runs.
    explicit ShellRuntime(ui::FrameTime now, std::string sourcesPath = "");

    // Cross-thread command submission (HTTP workers, physical remote). Every
    // externally initiated mutation goes through this one bounded FIFO and is
    // applied on the frame thread; the caller gets an id to poll, never a
    // claim that the work happened.
    enum class CommandOp { Key, AddSource, RemoveSource };
    struct CommandResult {
        enum class State { Idle, Pending, Applied, Rejected, Cancelled, Expired };
        std::uint64_t id = 0;
        State state = State::Idle;
        std::string error;
        std::uint64_t routeGeneration = 0;
    };
    // Returns 0 with a reason when the queue is full or the payload is
    // invalid; otherwise the command id.
    std::uint64_t submit(CommandOp op, ui::RemoteKey key, const std::string& uri,
                         std::string& error);
    // Pending until the frame thread applies it; then Applied, Rejected or
    // Cancelled (route changed). Ids outside the queue and the bounded
    // completion retention report Expired.
    CommandResult::State completion(std::uint64_t id, std::string& error,
                                    std::uint64_t& routeGeneration) const;
    bool enqueue(ui::RemoteKey key);
    void step(ui::FrameTime now);
    const ui::Shell& shell() const { return shell_; }
    // Current route root/focus (shell fixture or Sources screen).
    const ui::Element& root() const;
    const std::string& focusedId() const;
    const std::string& route() const { return route_; }
    // Ordered paint list for the active route (shell fixture or Sources).
    std::vector<ui::PaintRect> paint(ui::FrameTime now, ui::Rgb clear) const;
    // Source management for the debug API / tests: validates through
    // SourcesModel, persists on success, and refreshes the screen.
    bool addSource(const std::string& uri, std::string& error);
    bool removeSource(const std::string& uri);
    // Playback failures/status surface on the screen's own status line.
    void setSourceStatus(const std::string& text);
    // An OpenSelected request from the Sources screen, consumed once by the
    // playback owner (main creates the PlayerSession; the runtime owns UI).
    std::optional<media::MediaSource> takePendingOpen();
    void setPlayerDiagnostics(PlayerDiagnostics diagnostics);
    void setPipelineStats(const player::PipelineStats& stats);
    debugapi::State snapshot(std::uint64_t frames, std::uint64_t presentErrors);

private:
    ui::Shell shell_;
    std::string route_ = "shell";
    std::string sourcesPath_;
    std::optional<media::SourcesModel> sourcesModel_;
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
    };
    void applyCommand(const Command& cmd, ui::FrameTime now);
    void finishCommand(std::uint64_t id, CommandResult::State state, std::string error,
                       std::uint64_t generation);
    // Single admission FIFO: guarded by commandMutex_, drained front-first by
    // step() so commands submitted mid-frame stay behind unapplied ones.
    mutable std::mutex commandMutex_;
    std::deque<Command> commands_;
    std::deque<CommandResult> completions_; // bounded, newest last
    std::uint64_t nextCommandId_ = 1;
    std::uint64_t applyingId_ = 0; // admitted, being applied right now
    // Read by submitting threads, bumped by the frame thread on route change.
    std::atomic<std::uint64_t> routeGeneration_{1};
    PlayerDiagnostics diagnostics_;
    player::PipelineStats stats_;
};

} // namespace platform
