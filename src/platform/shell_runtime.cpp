#include "platform/shell_runtime.hpp"

#include <nlohmann/json.hpp>

#include "media/redact.hpp"
#include "platform/diagnostics.hpp"
#include "ui/element.hpp"
#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace debugapi {

// The one /state projection of a ui tree. It lives with the runtime rather than
// with the HTTP server: every target that publishes /state links this runtime.
void appendElementTree(const ui::Element& root, std::vector<Element>& out) {
    ui::visitPreorder(root, [&out](const ui::Element& e, const ui::Element* parent) {
        Element element;
        element.type = std::string(ui::elementTypeName(e.type));
        element.id = e.id;
        // A pasted link is a capability, and an editor's element text carries it
        // verbatim. The diagnostic snapshot is a boundary to the outside world,
        // so it publishes the redacted spelling: the transport value stays in the
        // model, the signature never leaves the app.
        element.text = media::redactText(e.text);
        element.x = e.rect.x;
        element.y = e.rect.y;
        element.w = e.rect.w;
        element.h = e.rect.h;
        element.visible = e.visible;
        if (parent) element.parentId = parent->id;
        out.push_back(std::move(element));
    });
}

} // namespace debugapi

namespace platform {
namespace {

// Route vocabulary for the recorder: the runtime's route strings, once, so an
// event never carries a free-form route name.
RouteId routeIdOf(const std::string& route) {
    if (route == "shell") return RouteId::Shell;
    if (route == "sources") return RouteId::Sources;
    if (route == "add-source") return RouteId::AddSource;
    if (route == "hello") return RouteId::Hello;
    if (route == "spike") return RouteId::Spike;
    return RouteId::None;
}

// The recorder keeps a category, never a link: what kind of source this is.
SourceCategory sourceCategoryOf(media::SourceType type) {
    switch (type) {
        case media::SourceType::LocalFile: return SourceCategory::LocalFile;
        case media::SourceType::Http: return SourceCategory::Http;
        case media::SourceType::Ether: return SourceCategory::Ether;
        default: return SourceCategory::Unknown;
    }
}

std::int64_t steadyNsNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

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

ShellRuntime::ShellRuntime(ui::FrameTime now, std::string sourcesPath, bool enableSources)
    : shell_(now), sourcesPath_(std::move(sourcesPath)) {
    // The model and the Sources screen always exist: with no durable path they
    // are session-only (mutations report SessionOnly), never absent.
    if (enableSources || !sourcesPath_.empty()) {
        std::string error;
        sourcesModel_.load(sourcesPath_, error); // missing file = empty list
        route_ = "sources";
    }
    sourcesScreen_ = std::make_unique<ui::SourcesScreen>(sourcesModel_, now);
}

const ui::Element& ShellRuntime::root() const {
    if (addScreen_) return addScreen_->root();
    return route_ == "sources" ? sourcesScreen_->root() : shell_.root();
}

const std::string& ShellRuntime::focusedId() const {
    if (addScreen_) return addScreen_->focusedId();
    return route_ == "sources" ? sourcesScreen_->focusedId() : shell_.focusedId();
}

SourceResult ShellRuntime::addSource(const std::string& uri) {
    media::SourcesModel next = sourcesModel_;
    std::string error;
    if (!next.add(uri, error))
        return {SourceOutcome::Rejected, std::move(error)};
    // The viewer added this link to play it, so focus lands on the new row:
    // pressing Enter once must open it, not the add screen.
    return commitSource(std::move(next), "Added for this session only (no durable state directory)",
                        (int)next.sources().size() - 1);
}

SourceResult ShellRuntime::removeSource(const std::string& uri) {
    media::SourcesModel next = sourcesModel_;
    if (!next.remove(uri)) return {SourceOutcome::Rejected, "source is not registered"};
    return commitSource(std::move(next),
                        "Removed for this session only (no durable state directory)");
}

SourceResult ShellRuntime::commitSource(media::SourcesModel next,
                                       const char* sessionOnlyStatus, int focusRow) {
    const ui::FrameTime now = std::chrono::steady_clock::now();
    if (sourcesPath_.empty()) {
        sourcesModel_ = std::move(next);
        sourcesScreen_->refresh(now);
        if (focusRow >= 0) sourcesScreen_->focusRow(focusRow, now);
        sourcesScreen_->setStatus(sessionOnlyStatus);
        SILO_EVENT(EventCode::StateSourcesSessionOnly,
                   {.a = static_cast<std::int64_t>(sourcesModel_.sources().size())});
        return {SourceOutcome::SessionOnly, "session only: no durable state directory"};
    }
    std::string error;
    if (!next.save(sourcesPath_, error)) {
        SILO_EVENT(EventCode::StateSourcesRejected, {.level = Level::Warn});
        return {SourceOutcome::Rejected, std::move(error)};
    }
    sourcesModel_ = std::move(next); // the visible list moves only with the store
    sourcesScreen_->refresh(now);
    if (focusRow >= 0) sourcesScreen_->focusRow(focusRow, now);
    SILO_EVENT(EventCode::StateSourcesApplied,
               {.a = static_cast<std::int64_t>(sourcesModel_.sources().size())});
    return {SourceOutcome::Applied, {}};
}

SourceResult ShellRuntime::retrySources() {
    if (sourcesPath_.empty())
        return {SourceOutcome::Rejected, "session only: no stored sources to re-probe"};
    media::SourcesModel reloaded;
    std::string error;
    if (!reloaded.load(sourcesPath_, error)) {
        SILO_EVENT(EventCode::StateSourcesRejected, {.level = Level::Warn});
        return {SourceOutcome::Rejected, std::move(error)};
    }
    sourcesModel_ = std::move(reloaded); // loading re-probes every source
    sourcesScreen_->refresh(std::chrono::steady_clock::now());
    return {SourceOutcome::Applied, {}};
}

void ShellRuntime::settleRecovery() {
    const int index = sourcesScreen_->recoveryIndex();
    const auto& sources = sourcesModel_.sources();
    if (index < 0 || index >= (int)sources.size()) {
        sourcesScreen_->closeRecovery(std::chrono::steady_clock::now());
        return;
    }
    if (sources[index].available) {
        sourcesScreen_->closeRecovery(std::chrono::steady_clock::now());
        sourcesScreen_->setStatus("");
        return;
    }
    sourcesScreen_->setStatus("Still unavailable: retry again or remove it");
}

void ShellRuntime::setSourceStatus(const std::string& text) { sourcesScreen_->setStatus(text); }

const std::string& ShellRuntime::sourceStatus() const { return sourcesScreen_->status(); }

std::vector<ui::PaintRect> ShellRuntime::paint(ui::FrameTime now, ui::Rgb clear) const {
    if (addScreen_) {
        // The add screen owns its own focus visuals: paint the shared tree with
        // no focus pose (its TextEntry already marks the caret).
        return ui::buildScreenPaint(addScreen_->root(), addScreen_->focusedId(),
                                    [](std::string_view) { return ui::FocusPose{}; }, clear);
    }
    if (route_ == "sources")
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

ShellRuntime::RouteFrame ShellRuntime::paintFrame(ui::FrameTime now, ui::Rgb clear) {
    RouteFrame frame;
    // The clear comes first, exactly like the software paint list: a screen
    // route owns the whole canvas, a playback overlay never does.
    frame.rectangles.push_back(ui::PaintRect{{0, 0, ui::theme::kCanvasWidth,
                                              ui::theme::kCanvasHeight}, clear});
    ui::PaintContext context;
    context.focusedId = focusedId();
    context.engine = textEngine_;
    // The add screen owns its own focus visuals: it paints with no focus pose
    // (its TextEntry already marks the caret).
    const ui::PoseSource addPose = [](std::string_view) { return ui::FocusPose{}; };
    const ui::PoseSource sourcePose = [this, now](std::string_view id) {
        return sourcesScreen_->pose(id, now);
    };
    const ui::PoseSource shellPose = [this, now](std::string_view id) {
        return shell_.pose(id, now);
    };
    const ui::PoseSource& pose = addScreen_ ? addPose : route_ == "sources" ? sourcePose : shellPose;
    context.pose = &pose;
    painter_.beginFrame();
    painter_.append(root(), context);
    const ui::UiFrame painted = painter_.finish();
    frame.rectangles.insert(frame.rectangles.end(), painted.rectangles.begin(),
                            painted.rectangles.end());
    frame.glyphs.assign(painted.glyphs.begin(), painted.glyphs.end());
    frame.textOk = painter_.textOk();
    frame.textError = painter_.textError();
    return frame;
}
std::uint64_t ShellRuntime::submit(CommandOp op, ui::RemoteKey key, const std::string& uri,
                                  std::string& error) {
    constexpr std::size_t kMaxUriBytes = 2048;
    constexpr std::size_t kMaxCompletions = 256;
    if (uri.size() > kMaxUriBytes) {
        error = "source uri too long";
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .a = static_cast<std::int64_t>(op),
                    .b = static_cast<std::int64_t>(RejectReason::UriTooLong)});
        return 0;
    }
    std::lock_guard<std::mutex> lock(commandMutex_);
    // Back/LongPress (stop) keep reserved room above the ordinary cap; an
    // already-admitted command is never rewritten to make space.
    const bool reserved = op == CommandOp::Key && (key == ui::RemoteKey::Back ||
                                                   key == ui::RemoteKey::LongPress);
    if (commands_.size() >= (reserved ? kMaxQueued + kMaxQueuedBack : kMaxQueued)) {
        error = "command queue full";
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .a = static_cast<std::int64_t>(op),
                    .b = static_cast<std::int64_t>(RejectReason::QueueFull)});
        return 0;
    }
    Command cmd;
    cmd.id = nextCommandId_++;
    cmd.op = op;
    cmd.key = key;
    cmd.uri = uri;
    cmd.routeGeneration = routeGeneration_;
    cmd.admittedNs = steadyNsNow();
    commands_.push_back(std::move(cmd));
    // Bound the completion log without dropping an id the caller may still
    // poll: oldest entries expire first.
    while (completions_.size() > kMaxCompletions) completions_.pop_front();
    // route_ is frame-thread owned, so a submitting thread names the command and
    // its op; the applied event carries the route it ran on.
    SILO_EVENT(EventCode::CommandAdmitted,
               {.commandId = commands_.back().id,
                .a = static_cast<std::int64_t>(op),
                .b = static_cast<std::int64_t>(key)});
    return commands_.back().id;
}

ShellRuntime::CommandResult::State ShellRuntime::completion(std::uint64_t id, std::string& error,
                                                           std::uint64_t& routeGeneration,
                                                           bool* durable) const {
    std::lock_guard<std::mutex> lock(commandMutex_);
    routeGeneration = routeGeneration_;
    if (durable) *durable = true;
    for (const CommandResult& r : completions_) {
        if (r.id != id) continue;
        error = r.error;
        routeGeneration = r.routeGeneration;
        if (durable) *durable = r.durable;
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

ShellRuntime::CommandResult ShellRuntime::completion(std::uint64_t id) const {
    CommandResult result;
    result.id = id;
    result.state = completion(id, result.error, result.routeGeneration, &result.durable);
    return result;
}

void ShellRuntime::playerInputChanged() { ++routeGeneration_; }

void ShellRuntime::finishCommand(std::uint64_t id, CommandResult::State state, std::string error,
                                 std::uint64_t generation, bool durable) {
    { // the completion record is the pollable answer; the event is its trace
        std::lock_guard<std::mutex> lock(commandMutex_);
        constexpr std::size_t kMaxCompletions = 256;
        completions_.push_back(CommandResult{id, state, error, generation, durable});
        while (completions_.size() > kMaxCompletions) completions_.pop_front();
    }
    // The command's outcome, named by the code itself; the numbers are the
    // apply cost and (in b) whether the outcome is durable.
    const std::int64_t applyUs =
        applyStartNs_ != 0 ? (steadyNsNow() - applyStartNs_) / 1000 : 0;
    if (state == CommandResult::State::Rejected) {
        SILO_EVENT(EventCode::CommandRejected,
                   {.level = Level::Warn,
                    .routeAfter = routeIdOf(route_),
                    .commandId = id,
                    .a = applyUs});
        return;
    }
    if (state == CommandResult::State::Cancelled) {
        SILO_EVENT(EventCode::CommandCancelled,
                   {.routeAfter = routeIdOf(route_), .commandId = id, .a = applyUs});
        return;
    }
    SILO_EVENT(EventCode::CommandCompleted,
               {.routeAfter = routeIdOf(route_),
                .commandId = id,
                .a = applyQueueDelayUs_,
                .b = applyUs});
}

void ShellRuntime::finishSourceCommand(std::uint64_t id, const SourceResult& result) {
    switch (result.outcome) {
        case SourceOutcome::Applied:
            finishCommand(id, CommandResult::State::Applied, {}, routeGeneration_);
            return;
        case SourceOutcome::SessionOnly:
            // The model applied and nothing durable was written: durable=false
            // plus the reason carry that, never a bare "applied".
            finishCommand(id, CommandResult::State::Applied, result.reason, routeGeneration_,
                          false);
            return;
        case SourceOutcome::Rejected:
            // The refusal is named on the screen, not only in the completion.
            sourcesScreen_->setStatus(result.reason);
            finishCommand(id, CommandResult::State::Rejected, result.reason, routeGeneration_);
            return;
    }
}

void ShellRuntime::enterRoute(std::string route) {
    if (route_ == route) return;
    const RouteId previous = routeIdOf(route_);
    route_ = std::move(route);
    ++routeGeneration_; // queued work for the old screen must not run here
    SILO_EVENT(EventCode::UiRouteChanged,
               {.routeBefore = previous,
                .routeAfter = routeIdOf(route_),
                .a = static_cast<std::int64_t>(routeGeneration_.load())});
}

void ShellRuntime::applyCommand(const Command& cmd, ui::FrameTime now) {
    if (cmd.routeGeneration != routeGeneration_) {
        finishCommand(cmd.id, CommandResult::State::Cancelled, "route changed",
                      routeGeneration_);
        return;
    }
    switch (cmd.op) {
        case CommandOp::Key: {
            // The player comes first: while it owns the input, its keys are
            // applied through it instead of the screen underneath.
            if (playerInput_ && playerInput_(cmd.key, now)) {
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (addScreen_) {
                const ui::AddSourceScreen::Result r = addScreen_->handleKey(cmd.key, now);
                if (r.kind == ui::AddSourceScreen::Result::Kind::Submit) {
                    const SourceResult outcome = addSource(r.uri);
                    addScreen_.reset();
                    enterRoute("sources");
                    finishSourceCommand(cmd.id, outcome);
                    return;
                }
                if (r.kind == ui::AddSourceScreen::Result::Kind::Cancel) {
                    addScreen_.reset();
                    enterRoute("sources");
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (route_ == "sources") {
                switch (sourcesScreen_->handleKey(cmd.key, now)) {
                    case ui::SourcesScreen::Action::Back:
                        if (pendingOpen_) {
                            SILO_EVENT(EventCode::UiOpenCancelled,
                                       {.routeBefore = routeIdOf(route_), .commandId = cmd.id});
                        }
                        enterRoute("shell");
                        // Back invalidates any open the same batch produced: a
                        // pending attempt must never start after the user left.
                        pendingOpen_.reset();
                        break;
                    case ui::SourcesScreen::Action::AddSource:
                        addScreen_ = std::make_unique<ui::AddSourceScreen>();
                        enterRoute("add-source");
                        break;
                    case ui::SourcesScreen::Action::OpenSelected: {
                        // Open the focused row, never a stale model selection.
                        const int focused = sourcesScreen_->focusedIndex();
                        if (focused >= 0) sourcesModel_.select(focused);
                        if (const media::MediaSource* selected = sourcesModel_.selected()) {
                            pendingOpen_ = *selected;
                            // The source category names the path taken; the link
                            // itself is a capability and never enters the recorder.
                            SILO_EVENT(EventCode::UiOpenPending,
                                       {.routeBefore = routeIdOf(route_),
                                        .commandId = cmd.id,
                                        .a = static_cast<std::int64_t>(
                                            sourceCategoryOf(selected->type))});
                        }
                        break;
                    }
                    case ui::SourcesScreen::Action::Retry: {
                        const SourceResult outcome = retrySources();
                        if (outcome.outcome != SourceOutcome::Rejected) settleRecovery();
                        finishSourceCommand(cmd.id, outcome);
                        return;
                    }
                    case ui::SourcesScreen::Action::Remove: {
                        const int index = sourcesScreen_->recoveryIndex();
                        if (index < 0 || index >= (int)sourcesModel_.sources().size()) {
                            finishCommand(cmd.id, CommandResult::State::Rejected,
                                          "no recovery row", routeGeneration_);
                            return;
                        }
                        const SourceResult outcome =
                            removeSource(sourcesModel_.sources()[index].uri);
                        // The action set acted on a row that is now gone (or on
                        // one that is still there): close it either way.
                        sourcesScreen_->closeRecovery(now);
                        finishSourceCommand(cmd.id, outcome);
                        return;
                    }
                    case ui::SourcesScreen::Action::None:
                        break;
                }
            } else if (cmd.key == ui::RemoteKey::Back) {
                // The shell is a destination, not a trap: Back anywhere in the
                // app returns to the source list.
                enterRoute("sources");
            } else {
                shell_.handleKey(cmd.key, now);
            }
            finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
            return;
        }
        case CommandOp::AddSource:
        case CommandOp::RemoveSource: {
            const SourceResult outcome = cmd.op == CommandOp::AddSource ? addSource(cmd.uri)
                                                                       : removeSource(cmd.uri);
            finishSourceCommand(cmd.id, outcome);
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
        // Admission and application are separate facts: the delay between them
        // is what a "Back felt slow" report is actually about.
        applyStartNs_ = steadyNsNow();
        applyQueueDelayUs_ = (applyStartNs_ - cmd.admittedNs) / 1000;
        SILO_EVENT(EventCode::CommandApplyStarted,
                   {.commandId = cmd.id, .a = applyQueueDelayUs_});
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
    debugapi::appendElementTree(root(), s.elements);
    s.player = playerSnapshotJson(stats_, diagnostics_);
    if (textEngine_ != nullptr && textEngine_->ready()) {
        s.font = debugapi::FontState{"freetype", std::nullopt};
    } else {
        // The baked bitmap font is the fallback, and the reason is published
        // instead of a silent substitution.
        const std::string reason =
            textEngine_ == nullptr
                ? std::string("no text engine")
                : (textEngine_->error().empty() ? std::string("font not loaded")
                                                : textEngine_->error());
        s.font = debugapi::FontState{"bitmap", reason};
    }
    return s;
}

} // namespace platform
