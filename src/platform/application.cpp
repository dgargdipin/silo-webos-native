#include "platform/application.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <utility>

#include "media/redact.hpp"
#include "platform/diagnostics.hpp"
#include "ui/text_engine.hpp"

namespace platform {
namespace {

const char* const kOpening = "Opening ";

// One refusal line: what was refused plus the session's own reason, so the
// viewer is told why the track that keeps playing is the previous one.
std::string choiceRefused(const char* what, const std::string& reason) {
    return reason.empty() ? std::string(what) + " refused"
                          : std::string(what) + " refused: " + reason;
}

} // namespace

bool Application::shouldOfferResume(media::IdentityStrength identityStrength, bool watched,
                                    std::int64_t positionNs) {
    // A watched item has no resume point, and an identity nothing was observed
    // for is never resumed against. A weak identity is offered as an explicitly
    // uncertain question; it is never presented as verified.
    return identityStrength != media::IdentityStrength::Unknown && !watched &&
           positionNs >= kResumeOfferMinNs;
}

bool Application::shouldRetireProgress(std::int64_t positionNs, std::int64_t durationNs,
                                       bool naturalEnd) {
    if (naturalEnd) return true; // the only retirement an unknown duration has
    if (durationNs <= 0) return false;
    // 95% of a known duration. Both operands stay far below the int64 range a
    // 1080p runtime can reach (a 100-minute film is 6e12 ns).
    return positionNs * 100 >= durationNs * kResumeRetirePercent;
}

std::string Application::audioRefusalText(
    std::string_view error, const std::vector<player::AudioCandidate>& audio) {
    if (audio.empty()) return std::string(error);
    for (const player::AudioCandidate& candidate : audio)
        if (candidate.supported) return std::string(error);
    // Every track the file carries was refused by the route: the viewer is told
    // which audio this TV cannot decode, not merely that nothing played.
    std::vector<std::string> names;
    for (const player::AudioCandidate& candidate : audio) {
        if (candidate.codec.empty()) continue;
        std::string name = candidate.codec;
        for (char& c : name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (std::find(names.begin(), names.end(), name) != names.end()) continue;
        names.push_back(std::move(name));
    }
    if (names.empty()) return std::string(error);
    std::string codecs;
    for (const std::string& name : names) {
        if (!codecs.empty()) codecs += "/";
        codecs += name;
    }
    return codecs + " audio is not supported by this TV and no other track exists";
}

Application::Application(std::unique_ptr<ShellRuntime> shell, PlayerBinding player)
    : shell_(std::move(shell)), player_(std::move(player)) {
    shell_->setPlayerInput(
        [this](ui::RemoteKey key, ui::FrameTime now) { return handleKey(key, now); });
    refreshSnapshot();
}

CommandAck Application::submit(const AppCommand& cmd) {
    CommandAck ack;
    ShellRuntime::CommandOp op = ShellRuntime::CommandOp::Key;
    switch (cmd.kind) {
        case AppCommand::Kind::Key: op = ShellRuntime::CommandOp::Key; break;
        case AppCommand::Kind::AddSource: op = ShellRuntime::CommandOp::AddSource; break;
        case AppCommand::Kind::RemoveSource: op = ShellRuntime::CommandOp::RemoveSource; break;
        case AppCommand::Kind::OpenSource: op = ShellRuntime::CommandOp::OpenSource; break;
    }
    ack.id = shell_->submit(op, cmd.key, cmd.uri, ack.error);
    ack.accepted = ack.id != 0;
    return ack;
}

bool Application::enqueue(ui::RemoteKey key) { return shell_->enqueue(key); }

CommandResult Application::completion(std::uint64_t id) const { return shell_->completion(id); }

void Application::setTextEngine(const ui::TextEngine* engine) {
    textEngine_ = engine;
    shell_->setTextEngine(engine);
}

void Application::setLibrary(std::shared_ptr<const media::LibraryStore> library) {
    shell_->setLibrary(std::move(library));
    refreshSnapshot(); // the browser changed, not the playback attempt
}

void Application::publishProbeSummary() {
    ProbeSummary summary;
    summary.reported = true;
    summary.uri = pendingUri_;
    for (const player::StreamInfo& stream : probe_.streams) {
        switch (stream.kind) {
            case player::StreamKind::Video:
                if (!summary.videoCodec.empty()) break; // the first video track
                summary.videoCodec = stream.codecName;
                summary.width = stream.width;
                summary.height = stream.height;
                break;
            case player::StreamKind::Audio:
                ++summary.audioTracks;
                break;
            case player::StreamKind::Subtitle:
                ++summary.subtitleTracks;
                break;
            default:
                break;
        }
    }
    summary.chaptersKnown = probe_.chapters != nullptr;
    summary.chapterCount = probe_.chapters ? probe_.chapters->count() : 0;
    shell_->setProbeSummary(std::move(summary));
}

ShellRuntime::RouteFrame Application::paintFrame(ui::FrameTime now, ui::Rgb clear) {
    return shell_->paintFrame(now, clear);
}

ShellRuntime::RouteFrame Application::overlayFrame(ui::FrameTime now) {
    ShellRuntime::RouteFrame frame;
    if (resumePrompt_) {
        // The offer covers the plane: it is decided before anything plays.
        painter_.beginFrame();
        ui::PaintContext context;
        context.engine = textEngine_;
        context.focusedId = resumePrompt_->focusedId();
        const ui::PoseSource pose = [this, now](std::string_view id) {
            return resumePrompt_->pose(id, now);
        };
        context.pose = &pose;
        painter_.append(resumePrompt_->root(), context);
    } else if (hud_) {
        painter_.beginFrame();
        ui::PaintContext context;
        context.engine = textEngine_;
        context.focusedId = hud_->focusedId();
        const ui::PoseSource pose = [this, now](std::string_view id) {
            return hud_->pose(id, now);
        };
        context.pose = &pose;
        // appendTo() emits nothing at all while the chrome is hidden.
        hud_->appendTo(painter_, context);
        // The chapter list is its own overlay with its own focus.
        if (const ui::ChapterMenu* menu = hud_->chapterMenu()) {
            context.focusedId = menu->focusedId();
            const ui::PoseSource menuPose = [menu, now](std::string_view id) {
                return menu->pose(id, now);
            };
            context.pose = &menuPose;
            painter_.append(menu->root(), context);
        }
    } else {
        return frame;
    }
    const ui::UiFrame painted = painter_.finish();
    frame.rectangles.assign(painted.rectangles.begin(), painted.rectangles.end());
    frame.glyphs.assign(painted.glyphs.begin(), painted.glyphs.end());
    frame.textOk = painter_.textOk();
    frame.textError = painter_.textError();
    return frame;
}

bool Application::handleKey(ui::RemoteKey key, ui::FrameTime now) {
    const bool back = key == ui::RemoteKey::Back || key == ui::RemoteKey::LongPress;
    switch (phase_) {
        case Phase::Idle:
            return false; // the list underneath owns this key
        case Phase::AwaitingWindow:
            // Back cancels an open that is still waiting for its plane; every
            // other key keeps navigating the visible list.
            if (!back) return false;
            cancelPending("Cancelled");
            return true;
        case Phase::Probing:
            // The attempt owns the plane before it plays: Back abandons it and
            // nothing may reach the list underneath.
            if (back) cancelPending("Cancelled");
            else applyKeyToPlayer(key, now);
            return true;
        case Phase::Deciding:
            return handleDecisionKey(key, now);
        case Phase::Playing:
            applyKeyToPlayer(key, now);
            return true;
    }
    return false;
}

void Application::applyKeyToPlayer(ui::RemoteKey key, ui::FrameTime now) {
    if (!hud_) return;
    const ui::PlayerHudModel model = player_.hudModel();
    const ui::PlayerHud::Result result = hud_->handleKey(key, now);
    std::string error;
    switch (result.kind) {
        case ui::PlayerHud::Result::Kind::TogglePause: {
            const bool paused = model.paused;
            const bool ok = paused ? player_.resume(error) : player_.pause(error);
            if (!ok) {
                shell_->setSourceStatus(paused ? "Resume refused" : "Pause refused");
            } else {
                shell_->setSourceStatus(paused ? "Playing" : "Paused");
            }
            return;
        }
        case ui::PlayerHud::Result::Kind::SeekTo: {
            // The chapter menu seeks by chapter: the index is what the session
            // records as requested, the target is only the jump it lands on.
            const int index = chapterIndexForTarget(result.positionNs);
            const bool ok = index >= 0 ? player_.seekChapter(index, error)
                                       : player_.seekTo(result.positionNs, error);
            if (!ok) shell_->setSourceStatus("Seek refused");
            return;
        }
        case ui::PlayerHud::Result::Kind::SeekRelative: {
            const std::optional<std::int64_t> position = model.positionNs;
            if (position && !player_.seekTo(*position + result.positionNs, error))
                shell_->setSourceStatus("Seek refused");
            return;
        }
        case ui::PlayerHud::Result::Kind::NextChapter:
        case ui::PlayerHud::Result::Kind::PrevChapter: {
            if (!chapters_) return;
            const std::int64_t position = model.positionNs.value_or(0);
            const int index = result.kind == ui::PlayerHud::Result::Kind::NextChapter
                                  ? chapters_->nextIndex(position)
                                  : chapters_->prevIndex(position);
            if (index < 0) return; // the ends never wrap
            requestedChapter_ = index;
            if (!player_.seekChapter(index, error)) shell_->setSourceStatus("Chapter seek refused");
            return;
        }
        case ui::PlayerHud::Result::Kind::OpenChapterMenu:
            // The HUD owns the list; overlayFrame() paints it.
            return;
        case ui::PlayerHud::Result::Kind::OpenTrackMenu:
            // The menu is a mode of the chrome: the HUD owns its rows, focus
            // and dismissal, so the caller has nothing to apply here.
            return;
        case ui::PlayerHud::Result::Kind::AudioTrack:
            // The session owns the switch: it qualifies the track and keeps the
            // one that was playing when it refuses. A refusal is named, never
            // turned into a silent substitute.
            if (!player_.selectAudio || !player_.selectAudio(result.streamIndex, error))
                shell_->setSourceStatus(choiceRefused("Audio", error));
            return;
        case ui::PlayerHud::Result::Kind::SubtitleTrack:
            if (!player_.selectSubtitle || !player_.selectSubtitle(result.streamIndex, error))
                shell_->setSourceStatus(choiceRefused("Subtitles", error));
            return;
        case ui::PlayerHud::Result::Kind::SubtitlesOff:
            if (!player_.disableSubtitles || !player_.disableSubtitles(error))
                shell_->setSourceStatus(choiceRefused("Subtitles", error));
            return;
        case ui::PlayerHud::Result::Kind::SubtitleSettings:
            // The settings the caller may own are not part of this chrome.
            return;
        case ui::PlayerHud::Result::Kind::Back:
            // The HUD was hidden, so Back leaves playback. The attempt's teardown
            // runs on its own thread: Back returns now and the frame loop keeps
            // rendering while the media close and the unload finish.
            player_.stop("Stopped", error);
            finishAttempt();
            shell_->setSourceStatus(player_.stopping && player_.stopping() ? kStoppingStatus
                                                                          : "Stopped");
            return;
        case ui::PlayerHud::Result::Kind::None:
            return;
    }
}

void Application::beginAttempt(const WindowState& window, ui::FrameTime now) {
    std::string error;
    const PlayerBinding::OpenState state = player_.open(pendingUri_, window.windowId, error);
    hud_.reset();
    resumePrompt_.reset();
    probe_ = ProbeFacts{};
    decisionStartNs_.reset();
    decisionAudioIndex_.reset();
    resumeOfferPending_ = false;
    // A new attempt has proved nothing yet: the previous attempt's summary
    // must not describe it while the probe is still running.
    shell_->setProbeSummary(ProbeSummary{});
    chapters_.reset();
    requestedChapter_ = -1;
    resume_ = debugapi::ResumeState{};
    if (state == PlayerBinding::OpenState::Failed) {
        SILO_EVENT(EventCode::SessionOpenFailed,
                   {.level = Level::Warn, .evidence = Evidence::Observed});
        pendingUri_.clear();
        phase_ = Phase::Idle;
        shell_->setSourceStatus("Cannot play: " + error);
        return;
    }
    // The player owns the input from here: work admitted for the list is
    // cancelled instead of running against the player's screen.
    shell_->playerInputChanged();
    if (state == PlayerBinding::OpenState::Opened) {
        phase_ = Phase::Playing;
        hud_ = std::make_unique<ui::PlayerHud>(player_.hudModel(), now);
        return;
    }
    phase_ = state == PlayerBinding::OpenState::AwaitingStartDecision ? Phase::Deciding
                                                                     : Phase::Probing;
    if (phase_ == Phase::Deciding) {
        openDecision(now);
        return;
    }
    // Probing: the attempt owns the plane before it plays, so its chrome is up
    // while the inventory is still being read.
    hud_ = std::make_unique<ui::PlayerHud>(player_.hudModel(), now);
}

void Application::openDecision(ui::FrameTime now) {
    hud_.reset(); // the decision replaces playback chrome with the offer
    probe_ = player_.probe ? player_.probe() : ProbeFacts{};
    publishProbeSummary();
    const ResumeFacts stored =
        player_.resumeFacts ? player_.resumeFacts(pendingUri_) : ResumeFacts{};
    resume_ = debugapi::ResumeState{};
    decisionStartNs_.reset();
    decisionAudioIndex_.reset();
    resumeOfferPending_ = false;
    // A remembered position is only meaningful for the resource this attempt
    // observed: an empty probe identity means nothing was identified (a source
    // that proved no identity), so no stored checkpoint is read or re-keyed
    // through it, and a different proved identity is not the stored resource.
    // The strengths must agree too: a record written under weak evidence is not
    // the same claim as a verified digest, even when the locator matches.
    const bool identityKnown = !stored.identity.empty() && !probe_.resourceIdentity.empty() &&
                               probe_.resourceIdentity == stored.identity &&
                               stored.identityStrength == probe_.identityStrength &&
                               probe_.identityStrength != media::IdentityStrength::Unknown;
    resume_.identityStrength = media::identityStrengthName(
        identityKnown ? probe_.identityStrength : media::IdentityStrength::Unknown);
    resume_.identityKnown = identityKnown;
    resume_.watched = stored.watched;
    phase_ = Phase::Deciding;
    if (shouldOfferResume(identityKnown ? probe_.identityStrength
                                        : media::IdentityStrength::Unknown,
                          stored.watched, stored.positionNs)) {
        resume_.offeredPositionNs = stored.positionNs;
        resume_.decision = "pending";
        resumeOfferPending_ = true;
        showStartDecision(now);
        return;
    }
    // No offer: the start position is zero, and only an owed audio choice can
    // still hold the decision point open.
    showStartDecision(now);
}

std::string Application::audioDecisionLabel() const {
    if (!probe_.audioChoiceRequired) return {};
    if (decisionAudioIndex_) {
        for (const ui::TrackRow& row : trackMenuModel(ui::TrackMenuModel::Kind::Audio).rows) {
            if (row.streamIndex != *decisionAudioIndex_) continue;
            if (row.title.empty()) return "Audio: " + row.detail;
            return row.detail.empty() ? "Audio: " + row.title
                                      : "Audio: " + row.title + " - " + row.detail;
        }
    }
    return "Choose audio track...";
}

void Application::showAudioChooser(ui::FrameTime now) {
    resumePrompt_.reset();
    if (!hud_) {
        hud_ = std::make_unique<ui::PlayerHud>(player_.hudModel(), now);
        hud_->setChapters(probe_.chapters);
    }
    hud_->setTrackModel(trackMenuModel(ui::TrackMenuModel::Kind::Audio));
    // The probe said a supported alternate exists, so the menu always opens on
    // a choosable row.
    hud_->openTrackMenu(ui::TrackMenuModel::Kind::Audio);
}

void Application::showStartDecision(ui::FrameTime now) {
    if (resumeOfferPending_) {
        hud_.reset();
        resumePrompt_ =
            std::make_unique<ui::ResumePrompt>(resume_.offeredPositionNs.value_or(0),
                                               probe_.identityStrength, now,
                                               audioDecisionLabel());
        return;
    }
    if (probe_.audioChoiceRequired && !decisionAudioIndex_) {
        showAudioChooser(now);
        return;
    }
    beginPlayback(decisionStartNs_.value_or(0), decisionAudioIndex_.value_or(-1), now);
}

bool Application::handleDecisionKey(ui::RemoteKey key, ui::FrameTime now) {
    if (resumePrompt_) {
        // Every key belongs to the offer while it is on screen: the remembered
        // position is only ever applied by the answer below.
        switch (resumePrompt_->handleKey(key, now)) {
            case ui::ResumePrompt::Choice::Resume:
                resume_.decision = "resume";
                decisionStartNs_ = resumePrompt_->positionNs();
                resumeOfferPending_ = false;
                showStartDecision(now);
                return true;
            case ui::ResumePrompt::Choice::StartOver:
                resume_.decision = "startOver";
                decisionStartNs_ = 0;
                resumeOfferPending_ = false;
                showStartDecision(now);
                return true;
            case ui::ResumePrompt::Choice::ChooseAudio:
                // The audio answer is taken first; the resume answer is still
                // owed, so the offer comes back with the chosen track named.
                showAudioChooser(now);
                return true;
            case ui::ResumePrompt::Choice::Cancel:
                resume_.decision = "cancel";
                cancelPending("Cancelled");
                return true;
            case ui::ResumePrompt::Choice::None:
                return true;
        }
        return true;
    }
    if (!hud_) return true;
    const ui::PlayerHud::Result result = hud_->handleKey(key, now);
    if (result.kind == ui::PlayerHud::Result::Kind::AudioTrack) {
        decisionAudioIndex_ = result.streamIndex;
        showStartDecision(now);
        return true;
    }
    if (!hud_->trackMenu()) {
        // The chooser closed without a choice (Back): the resume question, when
        // it is still owed, is the screen to return to; otherwise nothing else
        // may start, so the open is cancelled.
        if (resumeOfferPending_)
            showStartDecision(now);
        else
            cancelPending("Cancelled");
        return true;
    }
    return true;
}

void Application::beginPlayback(std::int64_t startNs, int audioIndex, ui::FrameTime now) {
    std::string error;
    resumePrompt_.reset();
    if (player_.start && !player_.start(startNs, audioIndex, error)) {
        // The session keeps the resource open when it refuses a chosen track:
        // the chooser stays up with the refusal named, and no other track is
        // started in its place.
        if (probe_.audioChoiceRequired && player_.awaitingStart && player_.awaitingStart()) {
            shell_->setSourceStatus(choiceRefused("Audio", error));
            decisionAudioIndex_.reset();
            showStartDecision(now);
            return;
        }
        shell_->setSourceStatus("Cannot start: " + error);
        cancelPending("Cannot play: " + error);
        return;
    }
    phase_ = Phase::Playing;
    chapters_ = probe_.chapters;
    requestedChapter_ = -1;
    positionNs_.reset();
    hud_ = std::make_unique<ui::PlayerHud>(player_.hudModel(), now);
    // The chapter list is one shared immutable snapshot: a per-frame update
    // never copies it.
    hud_->setChapters(chapters_);
}
int Application::chapterIndexForTarget(std::int64_t targetNs) const {
    if (!chapters_) return -1;
    for (int i = 0; i < chapters_->count(); ++i)
        if (chapters_->jumpTarget(i) == targetNs) return i;
    return -1;
}

ui::TrackMenuModel Application::trackMenuModel(ui::TrackMenuModel::Kind kind) const {
    const bool subtitles = kind == ui::TrackMenuModel::Kind::Subtitle;
    const player::StreamKind wanted =
        subtitles ? player::StreamKind::Subtitle : player::StreamKind::Audio;
    ui::TrackMenuModel model;
    model.kind = kind;
    for (const player::StreamInfo& stream : probe_.streams) {
        if (stream.kind != wanted) continue;
        ui::TrackRow row;
        row.streamIndex = stream.index;
        // The container's own name for the track, otherwise the language code
        // it stored: a display name the file did not carry is never invented.
        row.title = stream.title.empty() ? stream.language : stream.title;
        // The container's default flag is a row label, not a layout claim: the
        // viewer needs to know which track the file means by default before
        // choosing one by hand.
        if (stream.defaultTrack) row.title += " (default)";
        row.forced = stream.forced;
        row.hearingImpaired = stream.hearingImpaired;
        row.commentary = stream.commentary || stream.role == player::StreamRole::Commentary;
        if (stream.role == player::StreamRole::AudioDescription)
            row.title += " (audio description)";
        if (subtitles) {
            // Whether this build can decode a subtitle codec is the session's
            // verdict: it refuses with its own reason, so no row claims one.
            row.detail = stream.codecName;
        } else {
            const player::AudioRouteResult route = player::buildNativeAudioRoute(stream);
            // The probe has no layout name, only a channel count: the detail
            // line says "6 channels" instead of claiming a layout.
            const std::string& codec =
                route.route.wireCodec.empty() ? stream.codecName : route.route.wireCodec;
            row.detail = ui::audioTrackDetail(codec, {}, stream.channels);
            row.supported = route.supported;
            row.refusalReason = route.reason;
        }
        model.rows.push_back(std::move(row));
    }
    const auto rowOf = [&model](int streamIndex) {
        for (int i = 0; i < static_cast<int>(model.rows.size()); ++i)
            if (model.rows[i].streamIndex == streamIndex) return i;
        return -1;
    };
    if (subtitles) {
        const player::SelectionResult selection =
            player_.subtitleSelection ? player_.subtitleSelection() : player::SelectionResult{};
        if (selection.appliedKnown) model.activeIndex = rowOf(selection.applied);
        // A selection the session admitted but has not applied yet.
        if (selection.appliedKnown && selection.requested >= 0 &&
            selection.requested != selection.applied)
            model.pendingIndex = rowOf(selection.requested);
    } else {
        const player::AudioSelectionResult selection =
            player_.audioSelection ? player_.audioSelection() : player::AudioSelectionResult{};
        model.activeIndex = rowOf(selection.activeIndex);
        if (selection.state == player::AudioSelectionState::Pending)
            model.pendingIndex = rowOf(selection.requestedIndex);
    }
    return model;
}

void Application::syncTrackModels() {
    if (!hud_) return;
    hud_->setTrackModel(trackMenuModel(ui::TrackMenuModel::Kind::Audio));
    hud_->setTrackModel(trackMenuModel(ui::TrackMenuModel::Kind::Subtitle));
    if (!player_.audioSelection) return;
    const player::AudioSelectionResult audio = player_.audioSelection();
    // The switch reloads the pipeline: the viewer is told the audio is changing
    // instead of being left with silence and no explanation, and told once per
    // transaction (its request identity, never the state alone).
    if (audio.state == player::AudioSelectionState::Pending) {
        if (audioStatusRevision_ != audio.revision) {
            audioStatusRevision_ = audio.revision;
            shell_->setSourceStatus("Switching audio…");
        }
        return;
    }
    if (audioStatusRevision_ != 0 && audioStatusRevision_ == audio.revision) {
        audioStatusRevision_ = 0;
        if (audio.state == player::AudioSelectionState::Applied)
            shell_->setSourceStatus("Audio switched");
    }
    // The audio switch is a transaction: one refused after admission keeps the
    // track that was playing, and the viewer hears why exactly once.
    if (audio.state != player::AudioSelectionState::Refused) {
        audioRefusalReported_ = false;
        return;
    }
    if (audioRefusalReported_) return;
    audioRefusalReported_ = true;
    shell_->setSourceStatus(choiceRefused("Audio", audio.reason));
}

std::string Application::hudMenuName() const {
    if (!hud_) return "none";
    if (const ui::TrackMenu* tracks = hud_->trackMenu())
        return tracks->model().kind == ui::TrackMenuModel::Kind::Audio ? "audio" : "subtitles";
    if (hud_->chapterMenu()) return "chapters";
    return "none";
}

void Application::cancelPending(const std::string& status) {
    bool stopping = false;
    if (phase_ == Phase::Probing || phase_ == Phase::Playing || phase_ == Phase::Deciding) {
        std::string error;
        // A late probing result must not keep the plane. The teardown runs on
        // the attempt's own thread, so this returns without waiting for it.
        player_.stop(status, error);
        stopping = player_.stopping && player_.stopping();
        shell_->playerInputChanged();
    }
    pendingUri_.clear();
    hud_.reset();
    resumePrompt_.reset();
    chapters_.reset();
    requestedChapter_ = -1;
    decisionStartNs_.reset();
    decisionAudioIndex_.reset();
    resumeOfferPending_ = false;
    // The decision belonged to the attempt that was cancelled: no attempt, no
    // resume fact.
    resume_ = debugapi::ResumeState{};
    phase_ = Phase::Idle;
    shell_->setSourceStatus(stopping ? kStoppingStatus : status);
}

void Application::finishAttempt() {
    hud_.reset();
    resumePrompt_.reset();
    chapters_.reset();
    requestedChapter_ = -1;
    decisionStartNs_.reset();
    decisionAudioIndex_.reset();
    resumeOfferPending_ = false;
    // The attempt's resume facts describe a decision about it, never the list
    // underneath: a finished attempt publishes none.
    resume_ = debugapi::ResumeState{};
    phase_ = Phase::Idle;
    pendingUri_.clear();
    shell_->playerInputChanged();
}

bool Application::openSavedSource(const std::string& uri) {
    if (!player_.open || !shell_) return false;
    return shell_->openSavedSource(uri);
}

void Application::step(ui::FrameTime now, const WindowState& window) {
    // One bounded batch for both input sources, applied on this thread.
    shell_->step(now);
    switch (phase_) {
        case Phase::Idle: {
            if (!player_.open) break; // no playback route (headless shell)
            const auto open = shell_->takePendingOpen();
            if (!open) break;
            pendingUri_ = open->uri;
            pendingAt_ = now;
            phase_ = Phase::AwaitingWindow;
            // A signed link's path can carry credentials: status text is
            // diagnostics, so it only ever shows the redacted form.
            shell_->setSourceStatus(kOpening + media::redactUri(pendingUri_));
            [[fallthrough]]; // the plane may already be exported this frame
        }
        case Phase::AwaitingWindow: {
            // The list stays navigable while the plane is missing: a newer open
            // request replaces the waiting one instead of starting a second
            // attempt after this one (a stale request would reopen on return).
            if (const auto open = shell_->takePendingOpen()) {
                pendingUri_ = open->uri;
                pendingAt_ = now;
                shell_->setSourceStatus(kOpening + media::redactUri(pendingUri_));
            }
            if (!window.ready || window.windowId.empty()) {
                const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - pendingAt_);
                if (waited.count() < kWindowReadyTimeoutMs) break; // Back stays serviceable
                shell_->setSourceStatus("Cannot play: no video plane");
                // The window never appeared: a measured wait, not a message.
                SILO_EVENT(EventCode::UiOpenTimedOut,
                           {.level = Level::Warn,
                            .evidence = Evidence::Observed,
                            .a = kWindowReadyTimeoutMs});
                pendingUri_.clear();
                phase_ = Phase::Idle;
                break;
            }
            beginAttempt(window, now);
            break;
        }
        case Phase::Probing: {
            std::string error;
            const PlayerBinding::OpenState state = player_.poll(error);
            if (state == PlayerBinding::OpenState::Probing) break;
            if (state == PlayerBinding::OpenState::Failed) {
                SILO_EVENT(EventCode::SessionOpenFailed,
                           {.level = Level::Warn, .evidence = Evidence::Observed});
                shell_->setSourceStatus("Cannot play: " + error);
                finishAttempt();
                break;
            }
            if (state == PlayerBinding::OpenState::AwaitingStartDecision) {
                openDecision(now);
                break;
            }
            phase_ = Phase::Playing;
            hud_ = std::make_unique<ui::PlayerHud>(player_.hudModel(), now);
            break;
        }
        case Phase::Deciding:
            // Nothing advances until the viewer answers the offer.
            break;
        case Phase::Playing: {
            // An attempt can end on its own (natural end, failure): the
            // retained evidence must stay answerable after the plane is gone.
            if (!player_.active()) finishAttempt();
            break;
        }
    }
    // The HUD follows the observed attempt every frame; a key is the only
    // activity, so this is what auto-hides idle chrome. The chapter list rides
    // setChapters() once, so this per-frame update never copies it.
    if (hud_ && (phase_ == Phase::Playing || phase_ == Phase::Probing)) {
        const ui::PlayerHudModel model = player_.hudModel();
        positionNs_ = model.positionNs;
        ui::HudPlaybackState state;
        state.title = model.title;
        state.positionNs = model.positionNs;
        state.durationNs = model.durationNs;
        state.paused = model.paused;
        state.chapterName = model.chapterName;
        hud_->updatePlayback(state, now);
        // The choosers follow the session's own selection facts every frame.
        syncTrackModels();
    }
    refreshSnapshot();
}

void Application::refreshSnapshot() {
    snapshot_.state = shell_->snapshot(0, 0);
    if (player_.evidence) {
        const std::string evidence = player_.evidence();
        // Retained on purpose: a terminal record must still answer after the
        // attempt is gone, so the last non-empty evidence is never cleared.
        if (!evidence.empty()) snapshot_.state.player = evidence;
    }
    // Resume facts belong to the attempt that is being decided, never to the
    // list underneath; both are cleared when no attempt exists.
    snapshot_.state.resume = resume_;
    snapshot_.state.ui.hudVisible = hud_ && hud_->visible();
    snapshot_.state.ui.hudMenu = hudMenuName();
    if (chapters_ && !chapters_->empty()) {
        debugapi::ChapterState chapter;
        chapter.count = chapters_->count();
        if (positionNs_) chapter.currentIndex = chapters_->currentIndex(*positionNs_);
        if (requestedChapter_ >= 0) chapter.requestedIndex = requestedChapter_;
        snapshot_.state.ui.chapter = chapter;
    }
    snapshot_.playerOwnsSurface =
        phase_ == Phase::Probing || phase_ == Phase::Deciding || phase_ == Phase::Playing;
    if (!snapshot_.playerOwnsSurface) return;
    // The player owns the surface, so the elements of the screen underneath are
    // not what a device script can see or reach: publish the overlay's own tree.
    snapshot_.state.elements.clear();
    if (resumePrompt_) {
        debugapi::appendElementTree(resumePrompt_->root(), snapshot_.state.elements);
    } else if (hud_) {
        debugapi::appendElementTree(hud_->root(), snapshot_.state.elements);
        if (const ui::ChapterMenu* menu = hud_->chapterMenu())
            debugapi::appendElementTree(menu->root(), snapshot_.state.elements);
        if (const ui::TrackMenu* menu = hud_->trackMenu())
            debugapi::appendElementTree(menu->root(), snapshot_.state.elements);
    }
    snapshot_.state.route = "player";
    // "resume" is the resume question, "audio" the start decision's chooser:
    // both are decisions in which nothing plays yet.
    snapshot_.state.state = phase_ != Phase::Deciding ? "player"
                            : resumePrompt_          ? "resume"
                                                     : "audio";
    if (resumePrompt_) {
        snapshot_.state.focusedElement = resumePrompt_->focusedId();
    } else {
        snapshot_.state.focusedElement = hud_ && hud_->visible() ? hud_->focusedId() : std::string();
    }
}

} // namespace platform
