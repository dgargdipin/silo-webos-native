#pragma once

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
    // sourcesPath: when set, the Sources screen is the initial route (its
    // model is loaded from that JSON file); otherwise the M2 shell runs.
    explicit ShellRuntime(ui::FrameTime now, std::string sourcesPath = "");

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
    std::optional<media::MediaSource> pendingOpen_;
    mutable std::mutex queueMutex_;
    std::deque<ui::RemoteKey> queued_;
    PlayerDiagnostics diagnostics_;
    player::PipelineStats stats_;
};

} // namespace platform
