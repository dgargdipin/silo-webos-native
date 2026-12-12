#include "platform/shell_runtime.hpp"

#include <nlohmann/json.hpp>

#include "ui/layout.hpp"

namespace platform {
namespace {

const char* subtitlePathName(SubtitlePath path) {
    switch (path) {
        case SubtitlePath::EmbeddedText: return "embedded-text";
        case SubtitlePath::EmbeddedBitmap: return "embedded-bitmap";
        case SubtitlePath::Sidecar: return "sidecar";
        case SubtitlePath::None: break;
    }
    return nullptr;
}

} // namespace

std::string playerSnapshotJson(const player::PipelineStats& stats,
                               const PlayerDiagnostics& diagnostics) {
    using nlohmann::json;
    json player = json::object();
    try {
        player = json::parse(player::pipelineStatsJson(stats));
    } catch (const std::exception&) {
        player = json::object();
    }
    json inventory = json::array();
    for (const SubtitleEntry& e : diagnostics.subtitleInventory)
        inventory.push_back({{"streamIndex", e.streamIndex}, {"codec", e.codec}});
    player["subtitleInventory"] = std::move(inventory);
    const char* path = subtitlePathName(diagnostics.servedPath);
    player["servedPath"] = path ? json(path) : json(nullptr);
    player["cueCounts"] = {{"packets", diagnostics.packets},
                           {"decoded", diagnostics.decoded},
                           {"bitmapBuffered", diagnostics.bitmapBuffered}};
    player["cue"] = {{"visible", diagnostics.cueVisible},
                     {"x", diagnostics.cueRect.x},
                     {"y", diagnostics.cueRect.y},
                     {"w", diagnostics.cueRect.w},
                     {"h", diagnostics.cueRect.h},
                     {"ptsNs", diagnostics.cuePtsNs}};
    player["trackStates"] = {
        {"audioStreamIndex", diagnostics.audioStreamIndex ? json(*diagnostics.audioStreamIndex) : json(nullptr)},
        {"subtitleStreamIndex", diagnostics.subtitleStreamIndex ? json(*diagnostics.subtitleStreamIndex) : json(nullptr)}};
    return player.dump();
}

ShellRuntime::ShellRuntime(ui::FrameTime now) : shell_(now) {}

bool ShellRuntime::enqueue(ui::RemoteKey key) {
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (queued_.size() >= kMaxQueued) return false;
    queued_.push_back(key);
    return true;
}

void ShellRuntime::step(ui::FrameTime now) {
    std::deque<ui::RemoteKey> batch;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        batch.swap(queued_);
    }
    for (ui::RemoteKey key : batch) shell_.handleKey(key, now);
}

void ShellRuntime::setPlayerDiagnostics(PlayerDiagnostics diagnostics) {
    diagnostics_ = std::move(diagnostics);
}

void ShellRuntime::setPipelineStats(const player::PipelineStats& stats) { stats_ = stats; }

debugapi::State ShellRuntime::snapshot(std::uint64_t frames, std::uint64_t presentErrors) {
    debugapi::State s;
    s.route = "shell";
    s.state = "shell";
    s.focusedElement = shell_.focusedId();
    s.width = 1920;
    s.height = 1080;
    s.frames = frames;
    s.presentErrors = presentErrors;
    ui::visitPreorder(shell_.root(), [&](const ui::Element& e, const ui::Element* parent) {
        debugapi::Element out;
        out.type = std::string(ui::elementTypeName(e.type));
        out.id = e.id;
        out.text = e.text;
        out.x = e.rect.x;
        out.y = e.rect.y;
        out.w = e.rect.w;
        out.h = e.rect.h;
        out.visible = e.visible;
        if (parent) out.parentId = parent->id;
        s.elements.push_back(std::move(out));
    });
    s.player = playerSnapshotJson(stats_, diagnostics_);
    return s;
}

} // namespace platform
