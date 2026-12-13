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
    if (addScreen_) return addScreen_->root();
    return sourcesScreen_ ? sourcesScreen_->root() : shell_.root();
}

const std::string& ShellRuntime::focusedId() const {
    if (addScreen_) return addScreen_->focusedId();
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
    if (addScreen_) {
        // The add screen owns its own focus visuals: paint the shared tree with
        // no focus pose (its TextEntry already marks the caret).
        return ui::buildScreenPaint(addScreen_->root(), addScreen_->focusedId(),
                                    [](std::string_view) { return ui::FocusPose{}; }, clear);
    }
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

std::uint64_t ShellRuntime::submit(CommandOp op, ui::RemoteKey key, const std::string& uri,
                                  std::string& error) {
    constexpr std::size_t kMaxUriBytes = 2048;
    constexpr std::size_t kMaxCompletions = 256;
    if (uri.size() > kMaxUriBytes) {
        error = "source uri too long";
        return 0;
    }
    std::lock_guard<std::mutex> lock(commandMutex_);
    // Back/LongPress (stop) keep reserved room above the ordinary cap; an
    // already-admitted command is never rewritten to make space.
    const bool reserved = op == CommandOp::Key && (key == ui::RemoteKey::Back ||
                                                   key == ui::RemoteKey::LongPress);
    if (commands_.size() >= (reserved ? kMaxQueued + kMaxQueuedBack : kMaxQueued)) {
        error = "command queue full";
        return 0;
    }
    Command cmd;
    cmd.id = nextCommandId_++;
    cmd.op = op;
    cmd.key = key;
    cmd.uri = uri;
    cmd.routeGeneration = routeGeneration_;
    commands_.push_back(std::move(cmd));
    // Bound the completion log without dropping an id the caller may still
    // poll: oldest entries expire first.
    while (completions_.size() > kMaxCompletions) completions_.pop_front();
    return commands_.back().id;
}

ShellRuntime::CommandResult::State ShellRuntime::completion(std::uint64_t id, std::string& error,
                                                           std::uint64_t& routeGeneration) const {
    std::lock_guard<std::mutex> lock(commandMutex_);
    routeGeneration = routeGeneration_;
    for (const CommandResult& r : completions_) {
        if (r.id != id) continue;
        error = r.error;
        routeGeneration = r.routeGeneration;
        return r.state;
    }
    // Admitted but not finished yet: pending, never a claim of expiry.
    error.clear();
    if (id != 0 && id == applyingId_) return CommandResult::State::Pending;
    for (const Command& cmd : commands_)
        if (cmd.id == id) return CommandResult::State::Pending;
    error = "unknown or expired command";
    return CommandResult::State::Expired;
}

void ShellRuntime::finishCommand(std::uint64_t id, CommandResult::State state, std::string error,
                                 std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(commandMutex_);
    constexpr std::size_t kMaxCompletions = 256;
    completions_.push_back(CommandResult{id, state, std::move(error), generation});
    while (completions_.size() > kMaxCompletions) completions_.pop_front();
}

void ShellRuntime::applyCommand(const Command& cmd, ui::FrameTime now) {
    if (cmd.routeGeneration != routeGeneration_) {
        finishCommand(cmd.id, CommandResult::State::Cancelled, "route changed",
                      routeGeneration_);
        return;
    }
    switch (cmd.op) {
        case CommandOp::Key: {
            if (addScreen_) {
                const ui::AddSourceScreen::Result r = addScreen_->handleKey(cmd.key, now);
                if (r.kind == ui::AddSourceScreen::Result::Kind::Submit) {
                    std::string error;
                    const bool saved = addSource(r.uri, error);
                    addScreen_.reset();
                    if (sourcesScreen_) sourcesScreen_->refresh(now);
                    if (!saved && sourcesScreen_) sourcesScreen_->setStatus(error);
                    finishCommand(cmd.id, saved ? CommandResult::State::Applied
                                                : CommandResult::State::Rejected,
                                  saved ? std::string() : error, routeGeneration_);
                    return;
                }
                if (r.kind == ui::AddSourceScreen::Result::Kind::Cancel) {
                    addScreen_.reset();
                    if (sourcesScreen_) sourcesScreen_->refresh(now);
                    finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                    return;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (sourcesScreen_) {
                const auto action = sourcesScreen_->handleKey(cmd.key, now);
                if (action == ui::SourcesScreen::Action::Back) {
                    sourcesScreen_.reset();
                    route_ = "shell";
                    // Back invalidates any open the same batch produced: a
                    // pending attempt must never start after the user left.
                    pendingOpen_.reset();
                    ++routeGeneration_; // invalidates queued route work
                } else if (action == ui::SourcesScreen::Action::AddSource) {
                    addScreen_ = std::make_unique<ui::AddSourceScreen>();
                } else if (action == ui::SourcesScreen::Action::OpenSelected) {
                    // Open the focused row, never a stale model selection.
                    const int focused = sourcesScreen_->focusedIndex();
                    if (focused >= 0) sourcesModel_->select(focused);
                    if (const media::MediaSource* selected = sourcesModel_->selected())
                        pendingOpen_ = *selected;
                }
            } else {
                shell_.handleKey(cmd.key, now);
            }
            finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
            return;
        }
        case CommandOp::AddSource:
        case CommandOp::RemoveSource: {
            std::string error;
            const bool ok = cmd.op == CommandOp::AddSource ? addSource(cmd.uri, error)
                                                           : removeSource(cmd.uri);
            finishCommand(cmd.id, ok ? CommandResult::State::Applied
                                     : CommandResult::State::Rejected,
                          ok ? std::string() : error, routeGeneration_);
            return;
        }
    }
}

bool ShellRuntime::enqueue(ui::RemoteKey key) {
    std::string error;
    return submit(CommandOp::Key, key, {}, error) != 0;
}

void ShellRuntime::step(ui::FrameTime now) {
    // Bounded per-frame work. Each command leaves the queue under the mutex and
    // is applied without it (callbacks may call back into the runtime); work
    // submitted meanwhile lands behind the unapplied remainder, so FIFO holds.
    for (int applied = 0; applied < kMaxCommandsPerFrame; ++applied) {
        Command cmd;
        {
            std::lock_guard<std::mutex> lock(commandMutex_);
            if (commands_.empty()) return;
            cmd = std::move(commands_.front());
            commands_.pop_front();
            applyingId_ = cmd.id; // stays Pending until it finishes
        }
        applyCommand(cmd, now);
        std::lock_guard<std::mutex> lock(commandMutex_);
        applyingId_ = 0;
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
