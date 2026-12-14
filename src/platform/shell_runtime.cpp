#include "platform/shell_runtime.hpp"

#include <algorithm>
#include <cstdio>

#include <nlohmann/json.hpp>

#include "media/media_source.hpp"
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
    // "shell" is no longer a route: the M2 component is not navigable.
    if (route == "home") return RouteId::Home;
    if (route == "sources") return RouteId::Sources;
    if (route == "add-source") return RouteId::AddSource;
    if (route == "detail") return RouteId::Detail;
    if (route == "hello") return RouteId::Hello;
    if (route == "spike") return RouteId::Spike;
    return RouteId::None;
}

// A resume point as a remote-readable timestamp: "41:12", "1:02:33".
std::string timestampLabel(std::int64_t positionNs) {
    const std::int64_t seconds = positionNs > 0 ? positionNs / 1'000'000'000LL : 0;
    char text[16];
    if (seconds >= 3600)
        std::snprintf(text, sizeof text, "%lld:%02lld:%02lld",
                      static_cast<long long>(seconds / 3600),
                      static_cast<long long>((seconds % 3600) / 60),
                      static_cast<long long>(seconds % 60));
    else
        std::snprintf(text, sizeof text, "%lld:%02lld",
                      static_cast<long long>(seconds / 60),
                      static_cast<long long>(seconds % 60));
    return text;
}

// The saved model's exact identity for one version: its own version id when it
// carries one, otherwise the identity observed for its bytes, otherwise the
// delivery path it was saved as.
std::string versionIdentity(const media::MediaSource& source) {
    if (!source.versionId.empty()) return source.versionId;
    if (!source.resourceIdentity.empty()) return source.resourceIdentity;
    return source.uri;
}

// What distinguishes one saved version from another: the version id when the
// model has one, the redacted delivery path, and the source type.
std::string versionLabel(const media::MediaSource& source) {
    std::string label;
    if (!source.versionId.empty()) label = source.versionId + " - ";
    label += media::redactUri(source.uri);
    label += " (";
    label += media::SourceResolver::typeName(source.type);
    label += ")";
    return label;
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

ShellRuntime::ShellRuntime(ui::FrameTime now, std::string sourcesPath, bool /*enableSources*/)
    : sourcesPath_(std::move(sourcesPath)) {
    // The model and both screens always exist: with no durable path they are
    // session-only (mutations report SessionOnly), never absent. Home is the
    // landing route and the source list is reached from it.
    std::string error;
    sourcesModel_.load(sourcesPath_, error); // missing file = empty list
    homeScreen_ = std::make_unique<ui::HomeScreen>(homeModel(), now);
    sourcesScreen_ = std::make_unique<ui::SourcesScreen>(sourcesModel_, now);
}

const ui::Element& ShellRuntime::activeRoot() const {
    if (route_ == "add-source" && addScreen_) return addScreen_->root();
    if (route_ == "detail" && detailScreen_) return detailScreen_->root();
    if (route_ == "sources") return sourcesScreen_->root();
    return homeScreen_->root();
}

const std::string& ShellRuntime::activeFocusedId() const {
    if (route_ == "add-source" && addScreen_) return addScreen_->focusedId();
    if (route_ == "detail" && detailScreen_) return detailScreen_->focusedId();
    if (route_ == "sources") return sourcesScreen_->focusedId();
    return homeScreen_->focusedId();
}

const ui::Element& ShellRuntime::root() const { return activeRoot(); }

const std::string& ShellRuntime::focusedId() const { return activeFocusedId(); }

void ShellRuntime::setLibrary(std::shared_ptr<const media::LibraryStore> library) {
    if (library_ == library) return;
    const bool first = !library_;
    library_ = std::move(library);
    const ui::FrameTime now = std::chrono::steady_clock::now();
    // The first committed library is the app's landing state: rebuild Home so
    // Continue Watching leads. Later updates keep the card the viewer is on.
    if (first)
        homeScreen_ = std::make_unique<ui::HomeScreen>(homeModel(), now);
    else
        refreshHome(now);
    refreshDetail(now);
}

void ShellRuntime::setProbeSummary(ProbeSummary summary) {
    probeSummary_ = std::move(summary);
    refreshDetail(std::chrono::steady_clock::now());
}

ui::HomeModel ShellRuntime::homeModel() const {
    ui::HomeModel model;
    // Continue Watching: unfinished entries with an observed position, most
    // recent first (the library already orders by its last update). A watched
    // entry is retired from the rail, not merely drawn at 100%.
    if (library_) {
        for (const media::LibraryEntry& entry : library_->recent(kMaxContinueWatching)) {
            if (entry.watched || entry.positionNs <= 0) continue;
            ui::HomeCard card;
            card.id = entry.id;
            card.title = entry.title.empty() ? media::redactUri(entry.sourceUri) : entry.title;
            card.subtitle = timestampLabel(entry.positionNs);
            if (entry.durationNs > 0)
                card.progressFraction =
                    static_cast<float>(entry.positionNs) / static_cast<float>(entry.durationNs);
            model.continueWatching.push_back(std::move(card));
        }
    }
    // Recently Added: the saved sources, newest first. The store keeps insertion
    // order, so the last saved link is the newest one. Availability is the saved
    // model's own fact and is never upgraded here.
    for (auto it = sourcesModel_.sources().rbegin(); it != sourcesModel_.sources().rend(); ++it) {
        ui::HomeCard card;
        card.id = it->uri;
        card.title = media::redactUri(it->uri);
        if (!it->available) card.subtitle = "unavailable";
        model.recentlyAdded.push_back(std::move(card));
    }
    // No rail is built from rank: the saved model carries no ranking and the
    // catalogue is not connected, so a "Top 10" would be a made-up order.
    return model;
}

void ShellRuntime::refreshHome(ui::FrameTime now) {
    if (!homeScreen_) return;
    homeScreen_->refresh(homeModel(), now);
}

std::optional<ShellRuntime::DetailBuild> ShellRuntime::buildDetail(
    const std::string& itemId) const {
    DetailBuild out;
    const media::LibraryEntry* entry = library_ ? library_->find(itemId) : nullptr;
    const media::MediaSource* saved = nullptr;
    if (entry) {
        out.model.itemId = entry->id;
        out.model.title =
            entry->title.empty() ? media::redactUri(entry->sourceUri) : entry->title;
        if (entry->positionNs > 0 && entry->durationNs > 0)
            out.model.progressFraction = static_cast<float>(entry->positionNs) /
                                         static_cast<float>(entry->durationNs);
        if (!entry->watched && entry->positionNs > 0)
            out.model.resumeLabel = "Resume from " + timestampLabel(entry->positionNs);
    } else {
        for (const media::MediaSource& source : sourcesModel_.sources())
            if (source.uri == itemId) saved = &source;
        if (!saved) return std::nullopt; // neither store knows this item
        out.model.itemId = saved->uri;
        out.model.title = media::redactUri(saved->uri);
        // A saved source may already have progress recorded for its bytes.
        if (library_) {
            const std::string path = media::redactUri(saved->uri);
            for (const media::LibraryEntry& e : library_->entries()) {
                if (e.sourceUri != path && e.sourceUri != saved->uri) continue;
                if (e.positionNs <= 0 || e.watched) break;
                if (e.durationNs > 0)
                    out.model.progressFraction =
                        static_cast<float>(e.positionNs) / static_cast<float>(e.durationNs);
                out.model.resumeLabel = "Resume from " + timestampLabel(e.positionNs);
                break;
            }
        }
    }

    // The versions are exactly the saved sources for this item. Nothing about
    // one is invented: an unavailable source keeps its row and its reason.
    const auto addVersion = [&out](const media::MediaSource& source) {
        ui::DetailVersion version;
        version.row.id = versionIdentity(source);
        version.row.label = versionLabel(source);
        version.row.available = source.available;
        if (!source.available) version.row.reason = "source is unavailable";
        version.sourceUri = source.uri;
        if (version.row.available && out.model.preferredVersionId.empty())
            out.model.preferredVersionId = version.row.id;
        out.model.versions.push_back(std::move(version));
        out.sources.push_back(source);
    };
    if (entry) {
        for (const media::MediaSource& source : sourcesModel_.sources()) {
            if (source.uri == entry->sourceUri ||
                media::redactUri(source.uri) == entry->sourceUri) {
                addVersion(source);
            }
        }
    } else {
        addVersion(*saved);
    }

    // The probe's summary is shown only for the delivery path it actually
    // opened; other versions of the item have proved nothing yet.
    if (probeSummary_.reported) {
        for (std::size_t i = 0; i < out.model.versions.size(); ++i) {
            if (out.sources[i].uri != probeSummary_.uri) continue;
            ui::DetailProbe probe;
            probe.videoCodec = probeSummary_.videoCodec;
            probe.width = probeSummary_.width;
            probe.height = probeSummary_.height;
            probe.audioTracks = probeSummary_.audioTracks;
            probe.subtitleTracks = probeSummary_.subtitleTracks;
            probe.chaptersKnown = probeSummary_.chaptersKnown;
            probe.chapterCount = probeSummary_.chapterCount;
            out.model.probe = std::move(probe);
            break;
        }
    }
    return out;
}

bool ShellRuntime::openDetail(const std::string& itemId, ui::FrameTime now) {
    std::optional<DetailBuild> built = buildDetail(itemId);
    if (!built) return false;
    detailItemId_ = built->model.itemId;
    detailVersions_ = built->model.versions;
    detailSources_ = std::move(built->sources);
    detailScreen_ = std::make_unique<ui::DetailScreen>(built->model, now);
    enterRoute("detail");
    return true;
}

void ShellRuntime::refreshDetail(ui::FrameTime now) {
    if (!detailScreen_ || detailItemId_.empty()) return;
    std::optional<DetailBuild> built = buildDetail(detailItemId_);
    if (!built) return; // the item vanished from both stores: keep what is shown
    detailVersions_ = built->model.versions;
    detailSources_ = std::move(built->sources);
    detailScreen_->refresh(std::move(built->model), now);
}

bool ShellRuntime::playVersion(const std::string& versionId) {
    for (std::size_t i = 0; i < detailVersions_.size() && i < detailSources_.size(); ++i) {
        if (detailVersions_[i].row.id != versionId) continue;
        if (!detailVersions_[i].row.available) return false;
        pendingOpen_ = detailSources_[i];
        SILO_EVENT(EventCode::UiOpenPending,
                   {.routeBefore = routeIdOf(route_),
                    .a = static_cast<std::int64_t>(sourceCategoryOf(detailSources_[i].type))});
        return true;
    }
    return false;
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
        refreshHome(now);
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
    refreshHome(now);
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
    refreshHome(std::chrono::steady_clock::now());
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

void ShellRuntime::setSourceStatus(const std::string& text) {
    sourcesScreen_->setStatus(text);
    if (detailScreen_) detailScreen_->setStatus(text);
}

const std::string& ShellRuntime::sourceStatus() const { return sourcesScreen_->status(); }

// The focus pose of the route that owns the screen. The add screen paints its
// own focus visuals (its TextEntry already marks the caret), so it has none.
ui::PoseSource ShellRuntime::poseFor(ui::FrameTime now) const {
    if (route_ == "home")
        return [this, now](std::string_view id) { return homeScreen_->pose(id, now); };
    if (route_ == "detail")
        return [this, now](std::string_view id) { return detailScreen_->pose(id, now); };
    if (route_ == "add-source") return [](std::string_view) { return ui::FocusPose{}; };
    return [this, now](std::string_view id) { return sourcesScreen_->pose(id, now); };
}

std::vector<ui::PaintRect> ShellRuntime::paint(ui::FrameTime now, ui::Rgb clear) const {
    return ui::buildScreenPaint(activeRoot(), activeFocusedId(), poseFor(now), clear);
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
    const ui::PoseSource pose = poseFor(now);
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
                    enterRoute(addReturnRoute_);
                    finishSourceCommand(cmd.id, outcome);
                    return;
                }
                if (r.kind == ui::AddSourceScreen::Result::Kind::Cancel) {
                    addScreen_.reset();
                    enterRoute(addReturnRoute_);
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (route_ == "detail" && detailScreen_) {
                const ui::DetailScreen::Result r = detailScreen_->handleKey(cmd.key, now);
                switch (r.kind) {
                    case ui::DetailScreen::Result::Kind::Play:
                        // The row names the exact version: play that one or
                        // report the refusal, never a substitute.
                        if (!playVersion(r.versionId)) {
                            if (pendingOpen_) {
                                SILO_EVENT(EventCode::UiOpenCancelled,
                                           {.routeBefore = routeIdOf(route_),
                                            .commandId = cmd.id});
                            }
                            pendingOpen_.reset();
                            detailScreen_->setStatus("That version cannot play");
                        }
                        break;
                    case ui::DetailScreen::Result::Kind::Back:
                        pendingOpen_.reset();
                        enterRoute("home");
                        break;
                    case ui::DetailScreen::Result::Kind::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            if (route_ == "home" && homeScreen_) {
                const ui::HomeScreen::Result r = homeScreen_->handleKey(cmd.key, now);
                switch (r.kind) {
                    case ui::HomeScreen::Result::Kind::Open:
                        if (!openDetail(r.id, now))
                            sourcesScreen_->setStatus("That title is no longer saved");
                        break;
                    case ui::HomeScreen::Result::Kind::AddSource:
                        addReturnRoute_ = "home";
                        addScreen_ = std::make_unique<ui::AddSourceScreen>();
                        enterRoute("add-source");
                        break;
                    case ui::HomeScreen::Result::Kind::Sources:
                        enterRoute("sources");
                        break;
                    case ui::HomeScreen::Result::Kind::Back:
                        // Home is the landing route: there is nothing behind
                        // it, so Back leaves the viewer where they are.
                        break;
                    case ui::HomeScreen::Result::Kind::None:
                        break;
                }
                finishCommand(cmd.id, CommandResult::State::Applied, {}, routeGeneration_);
                return;
            }
            switch (sourcesScreen_->handleKey(cmd.key, now)) {
                case ui::SourcesScreen::Action::Back:
                    // Back returns to Home, which is the route that opened the
                    // list. A pending open must never start after Back.
                    if (pendingOpen_) {
                        SILO_EVENT(EventCode::UiOpenCancelled,
                                   {.routeBefore = routeIdOf(route_), .commandId = cmd.id});
                    }
                    pendingOpen_.reset();
                    enterRoute("home");
                    break;
                case ui::SourcesScreen::Action::AddSource:
                    addReturnRoute_ = "sources";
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
    // The rails actually drawn on Home, in screen order; no other route has
    // rails, so it publishes none rather than a stale list.
    if (route_ == "home" && homeScreen_) s.rails = homeScreen_->visibleRailIds();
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
