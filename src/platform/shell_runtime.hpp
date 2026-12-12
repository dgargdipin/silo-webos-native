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
#include "ui/shell.hpp"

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
    explicit ShellRuntime(ui::FrameTime now);

    bool enqueue(ui::RemoteKey key);
    void step(ui::FrameTime now);
    const ui::Shell& shell() const { return shell_; }
    void setPlayerDiagnostics(PlayerDiagnostics diagnostics);
    void setPipelineStats(const player::PipelineStats& stats);
    debugapi::State snapshot(std::uint64_t frames, std::uint64_t presentErrors);

private:
    ui::Shell shell_;
    mutable std::mutex queueMutex_;
    std::deque<ui::RemoteKey> queued_;
    PlayerDiagnostics diagnostics_;
    player::PipelineStats stats_;
};

} // namespace platform
