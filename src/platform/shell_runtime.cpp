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

ShellRuntime::ShellRuntime(ui::FrameTime now, std::string sourcesPath)
    : shell_(now), sourcesPath_(std::move(sourcesPath)) {
    if (!sourcesPath_.empty()) {
        sourcesModel_.emplace();
        std::string error;
        sourcesModel_->load(sourcesPath_, error); // missing file = empty list
        sourcesScreen_ = std::make_unique<ui::SourcesScreen>(*sourcesModel_, now);
        route_ = "sources";
    }
}

const ui::Element& ShellRuntime::root() const {
    return sourcesScreen_ ? sourcesScreen_->root() : shell_.root();
}

const std::string& ShellRuntime::focusedId() const {
    return sourcesScreen_ ? sourcesScreen_->focusedId() : shell_.focusedId();
}

bool ShellRuntime::addSource(const std::string& uri, std::string& error) {
    if (!sourcesModel_) {
        error = "sources route is not active";
        return false;
    }
    if (!sourcesModel_->add(uri, error)) return false;
    if (!sourcesPath_.empty()) sourcesModel_->save(sourcesPath_, error); // best effort
    if (sourcesScreen_) sourcesScreen_->refresh(std::chrono::steady_clock::now());
    return true;
}

bool ShellRuntime::removeSource(const std::string& uri) {
    if (!sourcesModel_ || !sourcesModel_->remove(uri)) return false;
    std::string ignored;
    if (!sourcesPath_.empty()) sourcesModel_->save(sourcesPath_, ignored);
    if (sourcesScreen_) sourcesScreen_->refresh(std::chrono::steady_clock::now());
    return true;
}

void ShellRuntime::setSourceStatus(const std::string& text) {
    if (sourcesScreen_) sourcesScreen_->setStatus(text);
}

std::vector<ui::PaintRect> ShellRuntime::paint(ui::FrameTime now, ui::Rgb clear) const {
    if (sourcesScreen_)
        return ui::buildScreenPaint(
            sourcesScreen_->root(), sourcesScreen_->focusedId(),
            [this, now](std::string_view id) { return sourcesScreen_->pose(id, now); }, clear);
    return ui::buildShellPaint(shell_, now, clear);
}

std::optional<media::MediaSource> ShellRuntime::takePendingOpen() {
    std::optional<media::MediaSource> out = pendingOpen_;
    pendingOpen_.reset();
    return out;
}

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
    for (ui::RemoteKey key : batch) {
        if (sourcesScreen_) {
            const auto action = sourcesScreen_->handleKey(key, now);
            if (action == ui::SourcesScreen::Action::Back) {
                sourcesScreen_.reset();
                route_ = "shell";
            } else if (action == ui::SourcesScreen::Action::OpenSelected) {
                if (const media::MediaSource* selected = sourcesModel_->selected())
                    pendingOpen_ = *selected;
            }
            continue;
        }
        shell_.handleKey(key, now);
    }
}

void ShellRuntime::setPlayerDiagnostics(PlayerDiagnostics diagnostics) {
    diagnostics_ = std::move(diagnostics);
}

void ShellRuntime::setPipelineStats(const player::PipelineStats& stats) { stats_ = stats; }

debugapi::State ShellRuntime::snapshot(std::uint64_t frames, std::uint64_t presentErrors) {
    debugapi::State s;
    s.route = route_;
    s.state = route_;
    s.focusedElement = focusedId();
    s.width = 1920;
    s.height = 1080;
    s.frames = frames;
    s.presentErrors = presentErrors;
    ui::visitPreorder(root(), [&](const ui::Element& e, const ui::Element* parent) {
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
